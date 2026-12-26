#include "duckdb/common/no_destructor.hpp"
#include "duckdb/execution/top_n_bucket.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "../engine/fixed_request.hpp"
#include "order_cost.hpp"
#include "duckdb/common/sorting/sort_key.hpp"
#include "duckdb/common/types/row/tuple_data_layout.hpp"
#include "../metadata/source_statistics.hpp"
#include "../base/source_properties.hpp"
#include "duckdb/optimizer/cbo/operators/physical_access.hpp"
#include "duckdb/optimizer/cbo/operators/physical_blocking.hpp"
#include "duckdb/optimizer/cbo/operators/native_family.hpp"
#include "duckdb/common/sorting/sort.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/execution/top_key_plan.hpp"

namespace duckdb {
namespace cbo {

void VisibleOrder::Derive(const RequestCostInputs &inputs, const NativeOperatorSnapshot &snapshot,
                          const vector<BoundOrderByNode> &orders, DerivedProperties &properties) {
	auto &work = inputs.work;
	const auto &bindings = snapshot.GetOutputBindings();
	// A repeated output exposes the first slot in canonical group coordinates.
	while (mapped < bindings.size()) {
		work.Step();
		auto slot = inputs.outputs.GetTarget(mapped);
		auto entry = positions.emplace(bindings[mapped], slot);
		if (!entry.second) {
			entry.first->second = MinValue(entry.first->second, slot);
		}
		mapped++;
	}
	order.scope = PropertyScope::GLOBAL;
	while (!complete && order.keys.size() < orders.size()) {
		work.Step();
		const auto &key = orders[order.keys.size()];
		if (key.expression->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			complete = true;
			break;
		}
		const auto &column = key.expression->Cast<BoundColumnRefExpression>();
		auto found = positions.find(column.Binding());
		if (column.Depth() || found == positions.end()) {
			complete = true;
			break;
		}
		const auto &type = column.GetReturnType();
		order.keys.push_back({found->second, key.type, key.null_order,
		                      type.id() == LogicalTypeId::VARCHAR ? StringType::GetCollation(type) : ""});
	}
	properties.order = order;
}

idx_t SortCostProgress::EncodingWork() const {
	// Fixed keys pass through a temporary BLOB before packing into sort rows.
	if (inline_capacity || variable_key || encoded_bytes <= string_t::INLINE_LENGTH) {
		return 0;
	}
	// Write and gather the external words once per input row.
	return 2 * ExactNumericCast<idx_t>(std::ceil(encoded_bytes / sizeof(uint64_t)));
}

namespace {
void EstimateEncodedKeys(const vector<BoundOrderByNode> &keys, NativeCandidateWork &work, SortCostProgress &cursor) {
	while (cursor.next_key < keys.size()) {
		const auto &type = keys[cursor.next_key].expression->GetReturnType();
		const auto width = cursor.key_width.Run(type, cursor.variable_key, [&]() { work.Step(); });
		// CreateSortKey prefixes each value with a validity byte.
		cursor.encoded_bytes = NativeCandidateAdd(cursor.encoded_bytes, NativeCandidateAdd(1, width));
		cursor.next_key++;
	}
}

void PrepareSortCost(ClientContext &context, const vector<BoundOrderByNode> &orders,
                     const vector<PropertyColumn> &columns, NativeCandidateWork &work, SortCostProgress &cursor) {
	D_ASSERT(!orders.empty());
	if (!cursor.key_bytes) {
		while (cursor.types.size() < columns.size()) {
			work.Step();
			cursor.types.push_back(columns[cursor.types.size()].type);
		}
		if (!cursor.resolver) {
			cursor.resolver = make_uniq<ColumnBindingResolver>(std::move(cursor.bindings), cursor.types);
		}
		while (cursor.orders.size() < orders.size()) {
			work.Step();
			cursor.orders.push_back(orders[cursor.orders.size()].Copy());
			cursor.resolver->VisitExpression(&cursor.orders.back().expression);
		}
		duckdb::Sort sort(context, cursor.orders, cursor.types, std::move(cursor.projections));
		cursor.key_bytes = double(sort.GetKeyLayout().GetRowWidth());
		cursor.payload_bytes = double(sort.GetPayloadLayout().GetRowWidth());
		cursor.variable_state = !sort.GetKeyLayout().AllConstant() || !sort.GetPayloadLayout().AllConstant();
		if (!sort.GetKeyLayout().AllConstant()) {
			cursor.inline_capacity = SortKeyUtils::GetInlineCapacity(sort.GetKeyLayout().GetSortKeyType());
		}
		work.budget.CheckInterrupt();
	}
	if (cursor.inline_capacity || cursor.key_bytes > string_t::INLINE_LENGTH) {
		EstimateEncodedKeys(orders, work, cursor);
	}
	cursor.ready = true;
	cursor.resolver.reset();
	cursor.orders.clear();
	cursor.types.clear();
}
void ApplySortCost(ClientContext &context, const SortCostProgress &cursor, CostInput &cost) {
	cost.can_spill = BufferManager::GetBufferManager(context).HasTemporaryDirectory();
	cost.sort_key_bytes = cursor.key_bytes;
	// Heap-backed keys copy the entire encoding outside the packed comparison row.
	const auto heap =
	    cursor.inline_capacity && cursor.encoded_bytes > cursor.inline_capacity ? cursor.encoded_bytes : 0;
	cost.sort_payload_bytes = NativeCandidateAdd(cursor.payload_bytes, heap);
	cost.variable_state = cursor.variable_state;
}

idx_t TopKeyWorkers(idx_t native_threads, const SearchEnvironment &environment) {
	return MaxValue<idx_t>(1, MinValue(native_threads, MinValue(environment.resources.max_threads,
	                                                            environment.topology.workers_per_host)));
}

struct TopKeySourceProgress {
	vector<pair<reference<const CostContext>, idx_t>> pending;
	idx_t nodes = 0;
	idx_t sources = 0;
};

idx_t TopKeyStateCapacity(idx_t native_threads, const CostContext &owner, NativeCandidateWork &work,
                          TopKeySourceProgress &cursor) {
	if (owner.children.size() != 1 || !owner.children[0]) {
		throw InternalException("Stale or incomplete selected TopKey input");
	}
	if (!cursor.nodes && cursor.pending.empty()) {
		cursor.pending.emplace_back(*owner.children[0], 0);
	}
	while (!cursor.pending.empty()) {
		auto &entry = cursor.pending.back();
		auto &plan = entry.first.get();
		if (!entry.second) {
			work.Step();
			if (++cursor.nodes > 100000 || cursor.pending.size() > 1000) {
				throw InvalidInputException("Native TopKey source traversal limit exceeded");
			}
			if (plan.children.empty()) {
				cursor.sources++;
			}
		}
		if (entry.second == plan.children.size()) {
			cursor.pending.pop_back();
			continue;
		}
		auto &child = plan.children[entry.second++];
		if (!child) {
			throw InternalException("Selected TopKey input source is missing");
		}
		cursor.pending.emplace_back(*child, 0);
	}
	const auto workers = TopKeyWorkers(native_threads, owner.key->environment);
	const auto maximum = std::numeric_limits<idx_t>::max();
	return cursor.sources > maximum / workers ? maximum : cursor.sources * workers;
}

class TopKeyTask final : public CostPreparationTask {
public:
	explicit TopKeyTask(shared_ptr<const NativeTopKeyMemory> memory) : memory(std::move(memory)) {
	}
	bool Apply(const SelectedCostInputs &inputs, CostInput &cost) override {
		auto capacity = TopKeyStateCapacity(inputs.sources.native_threads, inputs.owner, inputs.work, progress);
		cost.top_key_memory_bytes = memory->PeakBytes(capacity);
		return true;
	}

private:
	TopKeySourceProgress progress;
	shared_ptr<const NativeTopKeyMemory> memory;
};
class BucketTopNModel final : public LocalCostModel {
public:
	LocalCost Estimate(const LocalCostInput &input) const override {
		if (input.operation != CostOperation::TOP_N || input.inputs.size() != 1 || input.allocated_groups < 1) {
			throw InvalidInputException("Invalid CBO bucket TopN input");
		}
		const auto rows = input.inputs[0].local_rows;
		// Charge both boundary groups and all interior rows. Skew can concentrate the page in one large group.
		const auto selected = MinValue(rows, input.output.local_rows + 2 * rows / input.allocated_groups);
		const auto words = std::ceil(input.sort_key_bytes / sizeof(uint64_t));
		// Use the geometric mean of uniform and worst-case bucket occupancy for the sort estimate.
		const auto sort_rows = std::sqrt(rows * selected);
		LocalCost quote;
		quote.cpu_work =
		    input.expression_work + 3 * rows + sort_rows * words * (2 + std::log2(MaxValue(2.0, sort_rows)));
		quote.startup_cpu = quote.cpu_work;
		quote.write_bytes = input.input_bytes + sort_rows * words * sizeof(uint64_t);
		quote.read_bytes = input.input_bytes + quote.write_bytes;
		// Keep space for the entire spillable input and a sort spanning every bucket.
		quote.state_bytes = rows * (input.inputs[0].width_bytes + words * sizeof(uint64_t));
		return quote;
	}
};

bool PriceBucketTopN(const RequestCostInputs &inputs, const LogicalTopN &top, CostInput &cost) {
	if (inputs.sources.native_threads != 1 || inputs.environment.topology.hosts != 1 ||
	    inputs.environment.topology.workers_per_host != 1 || inputs.sources.verify_parallelism ||
	    !inputs.sources.statistics_enabled) {
		return false;
	}
	const auto &snapshot = inputs.memo.GetOperatorSnapshot(inputs.expression);
	const auto &bindings = snapshot.GetChildOutputBindings().at(0);
	if (bindings.size() != top.orders.size() || cost.inputs.at(0).has_unknown_rows) {
		return false;
	}
	const auto key = top.orders[0].expression->Cast<BoundColumnRefExpression>().Binding();
	const auto columns = inputs.statistics.GetGroupColumns(inputs.memo.GetChildGroups(inputs.expression).at(0));
	idx_t index = 0;
	while (index < bindings.size() && bindings[index] != key) {
		index++;
	}
	if (columns.GetColumnCount() != bindings.size() || index == bindings.size()) {
		return false;
	}
	const auto &column = columns.GetColumn(index);
	if (column.type != top.orders.front().expression->GetReturnType() || !TopNBucket::Supports(column.type) ||
	    !column.statistics || !NumericStats::HasMinMax(*column.statistics)) {
		return false;
	}
	auto rank = [&](const Value &value) {
		return column.type == LogicalType::TINYINT ? TopNBucket::Rank(value.GetValue<int8_t>())
		                                           : TopNBucket::Rank(value.GetValue<int32_t>());
	};
	const auto low = rank(NumericStats::Min(*column.statistics));
	const auto high = rank(NumericStats::Max(*column.statistics));
	if (high <= low) {
		return false;
	}
	const auto domain = idx_t(high - low) + 1;
	cost.allocated_groups =
	    double(column.distinct_count.IsValid() ? MinValue(domain, column.distinct_count.GetIndex()) : domain);
	const bool wide = column.type == LogicalType::INTEGER;
	cost.fixed_memory_bytes += ((wide ? TopNBucket::INTEGER_COUNT : TopNBucket::TINY_COUNT) + 1) * sizeof(idx_t);
	if (wide) {
		// Extract the integer prefix during both counting and replay.
		cost.extra_cpu_work += 2 * cost.inputs[0].local_rows;
	}
	return cost.allocated_groups > 2;
}
class OrderRequest final : public RequestCostTask {
public:
	explicit OrderRequest(idx_t nodes) : nodes(nodes) {
	}
	shared_ptr<const CostProgram> Bind() const override;
	bool Derive(const RequestCostInputs &inputs, const MemoSlotMapping &, DerivedProperties &properties) override {
		const auto &snapshot = inputs.memo.GetOperatorSnapshot(inputs.expression);
		const auto &op = snapshot.GetOperator();
		if (op.type == LogicalTopN::TYPE) {
			order_prefix.Derive(inputs, snapshot, op.Cast<LogicalTopN>().orders, properties);
		} else if (!op.Cast<LogicalOrder>().orders.empty()) {
			order_prefix.Derive(inputs, snapshot, op.Cast<LogicalOrder>().orders, properties);
		}
		return true;
	}
	bool RequireInputs(const RequestCostInputs &inputs, vector<RequiredProperties> &requests) override {
		auto &work = inputs.work;
		const auto &snapshot = inputs.memo.GetOperatorSnapshot(inputs.expression);
		const auto &op = snapshot.GetOperator();
		if (op.type != LogicalOrder::TYPE || op.Cast<LogicalOrder>().orders.empty()) {
			return true;
		}
		auto &order = op.Cast<LogicalOrder>();
		const auto &raw_bindings = snapshot.GetChildOutputBindings()[0];
		auto &cost = progress;
		if (!cost.ready && !cost.resolver) {
			while (cost.bindings.size() < raw_bindings.size()) {
				work.Step();
				cost.bindings.push_back(raw_bindings[cost.bindings.size()]);
			}
			while (cost.projections.size() < order.projection_map.size()) {
				work.Step();
				cost.projections.push_back(order.projection_map[cost.projections.size()]);
			}
		}
		PrepareSortCost(inputs.context, order.orders, requests.at(0).columns, work, cost);

		return true;
	}
	bool Quote(const RequestCostInputs &inputs, CostInput &cost, shared_ptr<const FamilyParameters> &) override {
		const auto &op = inputs.memo.GetOperatorSnapshot(inputs.expression).GetOperator();
		if (op.type == LogicalTopN::TYPE) {
			const auto &keys = op.Cast<LogicalTopN>().orders;
			EstimateEncodedKeys(keys, inputs.work, progress);
			cost.sort_key_bytes = progress.encoded_bytes;
			cost.variable_state |= progress.variable_key;
			if (inputs.definition.TryCast<PhysicalBucketTopN>()) {
				return PriceBucketTopN(inputs, op.Cast<LogicalTopN>(), cost);
			}
		} else if (progress.ready) {
			ApplySortCost(inputs.context, progress, cost);
		}
		return true;
	}

private:
	const idx_t nodes;
	VisibleOrder order_prefix;
	SortCostProgress progress;
};
class TopKeyRequest final : public RequestCostTask {
public:
	explicit TopKeyRequest(idx_t nodes) : nodes(nodes) {
	}
	bool Quote(const RequestCostInputs &inputs, CostInput &cost, shared_ptr<const FamilyParameters> &) override {
		const auto &filter =
		    inputs.memo.GetOperatorSnapshot(inputs.expression).GetOperator().Cast<LogicalTopKeyFilter>();
		auto &work = inputs.work;
		while (builder.KeyCount() < filter.orders.size()) {
			work.Step();
			builder.AddKey(filter.orders[builder.KeyCount()].expression->GetReturnType());
		}
		top_key = make_shared_ptr<const NativeTopKeyMemory>(builder.Describe(
		    filter.limit, TopKeyWorkers(inputs.sources.native_threads, inputs.environment), [&]() { work.Step(); }));
		auto &memory = *top_key;
		cost.sort_key_bytes = memory.key_bytes;
		cost.fixed_memory_bytes = memory.initial_bytes;
		cost.top_key_memory_bytes = memory.peak_bytes;
		cost.variable_state = memory.variable_width;

		return true;
	}
	shared_ptr<const CostProgram> Bind() const override;

private:
	const idx_t nodes;
	NativeTopKeyMemoryBuilder builder;
	shared_ptr<const NativeTopKeyMemory> top_key;
};
class OrderProgram final : public CostProgram {
public:
	OrderProgram(idx_t nodes, bool filter, shared_ptr<const NativeTopKeyMemory> memory = nullptr)
	    : nodes(nodes), filter(filter), memory(std::move(memory)) {
	}
	double ExpressionWork(const CostInput &cost) const override {
		return MinValue(std::numeric_limits<double>::max(), double(nodes) * cost.inputs.at(0).local_rows);
	}
	unique_ptr<RequestCostTask> StartRequest() const override {
		if (filter) {
			return make_uniq<TopKeyRequest>(nodes);
		}
		return make_uniq<OrderRequest>(nodes);
	}
	unique_ptr<CostPreparationTask> Start() const override {
		if (memory) {
			return make_uniq<TopKeyTask>(memory);
		}
		return nullptr;
	}

private:
	const idx_t nodes;
	const bool filter;
	shared_ptr<const NativeTopKeyMemory> memory;
};
shared_ptr<const CostProgram> OrderRequest::Bind() const {
	auto work = progress.ready ? progress.EncodingWork() : 0;
	if (!work) {
		return nullptr;
	}
	return make_shared_ptr<const OrderProgram>(nodes + work, false);
}

shared_ptr<const CostProgram> TopKeyRequest::Bind() const {
	return make_shared_ptr<const OrderProgram>(nodes, true, top_key);
}
} // namespace
const LocalCostModel &BucketTopNCost() {
	static const NoDestructor<BucketTopNModel> model;
	return *model;
}
shared_ptr<const CostProgram> OrderingCost(CostOperation operation, const NativeScalarProperties &scalar) {
	return make_shared_ptr<const OrderProgram>(scalar.node_count, operation == CostOperation::TOP_KEY_FILTER);
}

bool OrderEnforcement::Prepare(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics,
                               GroupId group, const RequiredProperties &required, const SearchEnvironment &environment,
                               NativeCandidateWork &work) {
	if (!candidate) {
		auto &enforced_keys = *keys;
		while (enforced_keys.size() < required.order.keys.size()) {
			auto &key = required.order.keys[enforced_keys.size()];
			if (!expression) {
				work.Step();
				if (key.slot >= columns.size()) {
					return false;
				}
				auto comparison_type = columns[key.slot].type;
				if (!key.collation.empty()) {
					if (comparison_type.id() != LogicalTypeId::VARCHAR) {
						return false;
					}
					comparison_type = LogicalType::VARCHAR_COLLATION(key.collation);
				}
				expression = make_uniq<BoundColumnRefExpression>(
				    columns[key.slot].type, ColumnBinding(TableIndex(0), ProjectionIndex(key.slot)));
				ExpressionBinder::PushCollation(context, expression, comparison_type);
				pending.emplace_back(*expression);
			}
			while (!pending.empty()) {
				work.Step();
				auto &current = pending.back().get();
				pending.pop_back();
				if (current.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
					collation_functions++;
				}
				ExpressionIterator::EnumerateChildren(current,
				                                      [&](const Expression &child) { pending.emplace_back(child); });
			}
			enforced_keys.emplace_back(key.direction, key.null_order, std::move(expression));
		}
		auto properties = SingleHostProperties(columns);
		auto definition = make_shared_ptr<cbo::PhysicalOrderEnforcer>(NativeFamily(NativePhysicalImplementation::ORDER),
		                                                              required.order);
		definition->DeriveLocalProperties(properties);
		cbo::SetNativeSourceProperties(properties, {OrderPreservationType::FIXED_ORDER, true},
		                               Settings::Get<PreserveInsertionOrderSetting>(context));
		if (!properties.Satisfies(required, environment.topology)) {
			return false;
		}
		candidate.emplace();
		auto &result = *candidate;
		result.physical_operator = NativeFamily(NativePhysicalImplementation::ORDER);
		result.expression = memo.GetRepresentativeExpressionId(group);
		result.children = {group};
		result.enforcer = true;
		result.op = definition;
		RequiredProperties child;
		definition->RequireInput(0, required, child);
		child.columns = columns;
		result.inputs = make_shared_ptr<FixedInputs>(vector<RequiredProperties> {std::move(child)});
		result.properties = make_shared_ptr<FixedProperties>(std::move(properties));
		auto estimate = statistics.GetExpressionEstimate(result.expression);
		result.op->ConfigureCost(result.cost);
		result.cost.output =
		    CostRelation {double(estimate.estimated_rows), double(estimate.estimated_rows), estimate.width_bytes,
		                  estimate.has_unknown_rows, estimate.has_variable_width};
		result.cost.extra_cpu_work =
		    MinValue(std::numeric_limits<double>::max(), collation_functions * result.cost.output.global_rows);
		result.cost.inputs = {result.cost.output};

		estimated_rows = estimate.estimated_rows;
	}
	auto &result = *candidate;
	if (!cost.ready) {
		if (!cost.resolver) {
			while (cost.bindings.size() < columns.size()) {
				work.Step();
				cost.bindings.emplace_back(TableIndex(0), ProjectionIndex(cost.bindings.size()));
			}
		}
		PrepareSortCost(context, *keys, columns, work, cost);
		ApplySortCost(context, cost, result.cost);
		result.cost.extra_cpu_work =
		    NativeCandidateAdd(result.cost.extra_cpu_work, cost.EncodingWork() * result.cost.output.local_rows);
		result.cost.topology = environment.topology;
	}

	return true;
}
} // namespace cbo
} // namespace duckdb
