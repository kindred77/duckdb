#include "duckdb/optimizer/cbo/physical_candidate.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/common/types/row/tuple_data_layout.hpp"
#include "duckdb/common/sorting/sort.hpp"
#include "duckdb/execution/column_binding_resolver.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"

#include <limits>
#include <atomic>
#include <cmath>

#include "duckdb/planner/operator/logical_set_operation.hpp"

namespace duckdb {
namespace {
struct NativeCandidateBudgetExhausted {};
idx_t NextNativeProviderVersion() {
	static std::atomic<idx_t> next {1};
	return next.fetch_add(1);
}
struct NativeCandidateWork {
	SearchBudget &budget;
	bool mandatory;
	void Step() {
		if (mandatory) {
			budget.RecordMandatoryWork();
		} else if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			throw NativeCandidateBudgetExhausted();
		}
	}
};

double NativeCandidateAdd(double left, double right) {
	return MinValue(std::numeric_limits<double>::max(), left + right);
}

DerivedProperties NativeCandidateProperties(vector<PropertyColumn> columns) {
	DerivedProperties result;
	result.columns = std::move(columns);
	result.distribution.type = DistributionType::SINGLE;
	result.distribution.scope = PartitionScope::HOST;
	result.distribution.placements = {0};
	return result;
}

vector<NativePhysicalImplementation> NativeImplementations(LogicalOperatorType type) {
	switch (type) {
	case LogicalOperatorType::LOGICAL_GET:
		return {NativePhysicalImplementation::TABLE_SCAN};
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		return {NativePhysicalImplementation::DUMMY_SCAN};
	case LogicalOperatorType::LOGICAL_FILTER:
		return {NativePhysicalImplementation::FILTER};
	case LogicalOperatorType::LOGICAL_PROJECTION:
		return {NativePhysicalImplementation::PROJECTION};
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		return {NativePhysicalImplementation::HASH_JOIN, NativePhysicalImplementation::NESTED_LOOP_JOIN};
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		return {NativePhysicalImplementation::HASH_AGGREGATE, NativePhysicalImplementation::UNGROUPED_AGGREGATE,
		        NativePhysicalImplementation::PERFECT_HASH_AGGREGATE,
		        NativePhysicalImplementation::PARTITIONED_AGGREGATE};
	case LogicalOperatorType::LOGICAL_ORDER_BY:
		return {NativePhysicalImplementation::ORDER};
	case LogicalOperatorType::LOGICAL_TOP_N:
		return {NativePhysicalImplementation::TOP_N};
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		return {NativePhysicalImplementation::CROSS_PRODUCT};
	case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
		return {NativePhysicalImplementation::EMPTY_RESULT};
	case LogicalOperatorType::LOGICAL_UNNEST:
		return {NativePhysicalImplementation::UNNEST};
	case LogicalOperatorType::LOGICAL_UNION:
		return {NativePhysicalImplementation::UNION_ALL, NativePhysicalImplementation::UNION_DISTINCT};
	case LogicalOperatorType::LOGICAL_EXCEPT:
		return {NativePhysicalImplementation::EXCEPT_ALL, NativePhysicalImplementation::EXCEPT_DISTINCT};
	case LogicalOperatorType::LOGICAL_INTERSECT:
		return {NativePhysicalImplementation::INTERSECT_ALL, NativePhysicalImplementation::INTERSECT_DISTINCT};
	case LogicalOperatorType::LOGICAL_LIMIT:
		return {NativePhysicalImplementation::STREAMING_LIMIT};
	default:
		return {};
	}
}
} // namespace

struct NativePhysicalCandidateProvider::State {
	ClientContext &context;
	const Memo &memo;
	NativeStatisticsProvider &statistics;
	vector<unique_ptr<const NativePhysicalCandidateRecipe>> recipes;
	unordered_map<hash_t, vector<ImplementationId>> recipe_index;
	mutable idx_t observed_memo_version;
	mutable idx_t provider_version;
	string default_collation;
	idx_t perfect_hash_threshold;

	State(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics)
	    : context(context), memo(memo), statistics(statistics), observed_memo_version(memo.GetVersion()),
	      provider_version(NextNativeProviderVersion()),
	      default_collation(Settings::Get<DefaultCollationSetting>(context)),
	      perfect_hash_threshold(Settings::Get<PerfectHtThresholdSetting>(context)) {
	}

	idx_t GetVersion() const {
		if (Settings::Get<DefaultCollationSetting>(context) != default_collation) {
			throw InternalException("Native physical candidate collation changed during planning");
		}
		if (Settings::Get<PerfectHtThresholdSetting>(context) != perfect_hash_threshold) {
			throw InternalException("Native physical candidate perfect hash threshold changed during planning");
		}
		if (observed_memo_version != memo.GetVersion()) {
			observed_memo_version = memo.GetVersion();
			provider_version = NextNativeProviderVersion();
		}
		return provider_version;
	}

	vector<idx_t> Slots(GroupId from, GroupId to, NativeCandidateWork &work) const {
		return memo.GetGroupSlotMapping(from, to, [&]() { work.Step(); });
	}

	vector<PropertyColumn> Columns(GroupId group, NativeCandidateWork &work) const {
		auto expression = memo.GetRepresentativeExpressionId(group);
		const auto &types = memo.GetOperatorSnapshot(expression).GetOperator().types;
		auto slots = Slots(memo.GetExpressionGroup(expression), group, work);
		vector<PropertyColumn> result(types.size());
		for (idx_t i = 0; i < types.size(); i++) {
			work.Step();
			result[slots[i]] = {slots[i], types[i]};
		}
		return result;
	}

	ImplementationId Register(GroupExpressionId expression, NativePhysicalImplementation implementation,
	                          const OrderSpec &order, idx_t estimated_cardinality, NativeCandidateWork &work,
	                          vector<BoundOrderByNode> enforced_keys = {},
	                          vector<shared_ptr<const BaseStatistics>> group_statistics = {}) {
		auto hash = CombineHash(Hash(expression.index), Hash(memo.GetVersion()));
		hash = CombineHash(hash, Hash(static_cast<uint8_t>(implementation)));
		for (auto &key : order.keys) {
			work.Step();
			hash = CombineHash(hash, Hash(key.slot));
			hash = CombineHash(hash, Hash(static_cast<uint8_t>(key.direction)));
			hash = CombineHash(hash, Hash(static_cast<uint8_t>(key.null_order)));
			hash = CombineHash(hash, Hash(key.collation.c_str(), key.collation.size()));
		}
		hash = CombineHash(hash, Hash(static_cast<uint8_t>(order.keys.empty() ? PropertyScope::LOCAL : order.scope)));
		auto found = recipe_index.find(hash);
		if (found != recipe_index.end()) {
			for (auto id : found->second) {
				work.Step();
				auto &recipe = *recipes[id.index];
				if (recipe.expression == expression && recipe.implementation == implementation &&
				    recipe.memo_version == memo.GetVersion() && recipe.enforced_order == order) {
					return id;
				}
			}
		}
		work.Step();
		if (recipes.size() >= 100000) {
			throw InvalidInputException("Native physical recipe limit exceeded");
		}
		auto id = ImplementationId(recipes.size());
		recipes.push_back(make_uniq<NativePhysicalCandidateRecipe>(
		    NativePhysicalCandidateRecipe {expression, implementation, order, memo.GetVersion(), estimated_cardinality,
		                                   std::move(enforced_keys), std::move(group_statistics)}));
		recipe_index[hash].push_back(id);
		return id;
	}

	bool InspectExpressions(const LogicalOperator &op, NativeCandidateWork &work, idx_t &count,
	                        bool &can_push_order) const {
		bool supported = true;
		vector<pair<reference<const Expression>, idx_t>> pending;
		LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *root) {
			work.Step();
			can_push_order = can_push_order && !(*root)->IsVolatile() && !(*root)->CanThrow();
			pending.emplace_back(**root, 0);
		});
		while (!pending.empty()) {
			work.Step();
			auto entry = pending.back();
			pending.pop_back();
			if (entry.second >= 1000 || ++count > 100000) {
				throw InvalidInputException("Native physical candidate expression limit exceeded");
			}
			auto &expression = entry.first.get();
			if ((expression.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
			     expression.Cast<BoundColumnRefExpression>().Depth()) ||
			    expression.GetExpressionClass() == ExpressionClass::BOUND_REF ||
			    expression.GetExpressionClass() == ExpressionClass::BOUND_SUBQUERY) {
				supported = false;
			}
			ExpressionIterator::EnumerateChildren(
			    expression, [&](const Expression &child) { pending.emplace_back(child, entry.second + 1); });
		}
		return supported;
	}

	optional_idx InputSlot(const column_binding_map_t<idx_t> &inputs, const Expression &key,
	                       NativeCandidateWork &work) const {
		work.Step();
		if (key.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
		    key.Cast<BoundColumnRefExpression>().Depth()) {
			return optional_idx();
		}
		auto entry = inputs.find(key.Cast<BoundColumnRefExpression>().Binding());
		if (entry == inputs.end()) {
			throw InternalException("Native physical order key lost its input binding");
		}
		return entry->second;
	}

	void PrepareSortCost(const vector<BoundOrderByNode> &orders, const vector<PropertyColumn> &columns,
	                     vector<ColumnBinding> bindings, vector<idx_t> projections, NativeCandidateWork &work,
	                     CostInput &cost) {
		if (orders.empty()) {
			cost.operation = CostOperation::PASS_THROUGH;
			return;
		}
		vector<LogicalType> types;
		for (auto &column : columns) {
			work.Step();
			types.push_back(column.type);
		}
		ColumnBindingResolver resolver(std::move(bindings), types);
		vector<BoundOrderByNode> resolved_orders;
		for (auto &order : orders) {
			work.Step();
			resolved_orders.push_back(order.Copy());
			resolver.VisitExpression(&resolved_orders.back().expression);
		}
		duckdb::Sort sort(context, resolved_orders, types, std::move(projections));
		cost.sort_key_bytes = double(sort.GetKeyLayout().GetRowWidth());
		cost.sort_payload_bytes = double(sort.GetPayloadLayout().GetRowWidth());
		cost.variable_state = !sort.GetKeyLayout().AllConstant() || !sort.GetPayloadLayout().AllConstant();
		work.budget.CheckInterrupt();
	}

	bool PreparePerfectHashAggregate(const NativeOperatorSnapshot &snapshot, GroupId child, NativeCandidateWork &work,
	                                 CostInput &cost, vector<shared_ptr<const BaseStatistics>> &group_statistics) {
		auto copied = snapshot.CopyOperatorWithoutChildren();
		auto &aggregate = copied->Cast<LogicalAggregate>();
		aggregate.group_stats.resize(aggregate.groups.size());
		auto child_view = statistics.GetGroupStatistics(child);
		const auto &bindings = snapshot.GetChildOutputBindings()[0];
		for (idx_t group_idx = 0; group_idx < aggregate.groups.size(); group_idx++) {
			work.Step();
			auto &key = *aggregate.groups[group_idx];
			if (key.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				continue;
			}
			auto binding = key.Cast<BoundColumnRefExpression>().Binding();
			for (idx_t slot = 0; slot < bindings.size(); slot++) {
				work.Step();
				if (bindings[slot] == binding && child_view.columns[slot].statistics &&
				    child_view.columns[slot].type == key.GetReturnType()) {
					aggregate.group_stats[group_idx] =
					    make_uniq<BaseStatistics>(child_view.columns[slot].statistics->Copy());
					break;
				}
			}
		}
		for (auto &item : aggregate.expressions) {
			work.Step();
			auto &bound = item->Cast<BoundAggregateExpression>();
			if (bound.GetOrderBys()) {
				FunctionBinder::BindSortedAggregate(context, bound, aggregate.groups, aggregate.grouping_sets);
			}
		}
		vector<idx_t> bits;
		if (!PhysicalPlanGenerator::CanUsePerfectHashAggregate(context, aggregate, bits)) {
			return false;
		}
		idx_t total_bits = 0;
		for (auto value : bits) {
			work.Step();
			total_bits += value;
		}
		if (total_bits >= 63) {
			return false;
		}
		cost.allocated_groups = double(uint64_t(1) << total_bits);
		vector<AggregateObject> aggregates;
		for (auto &item : aggregate.expressions) {
			work.Step();
			auto &bound = item->Cast<BoundAggregateExpression>();
			if (!bound.Function().HasStateSizeCallback()) {
				return false;
			}
			aggregates.emplace_back(bound);
		}
		TupleDataLayout layout;
		layout.Initialize(std::move(aggregates));
		cost.group_state_bytes = double(layout.GetRowWidth() + sizeof(bool));
		for (auto &stats : aggregate.group_stats) {
			work.Step();
			group_statistics.push_back(make_shared_ptr<BaseStatistics>(stats->Copy()));
		}
		work.budget.CheckInterrupt();
		return true;
	}

	optional<SearchCandidate> Build(GroupExpressionId expression, NativePhysicalImplementation implementation,
	                                const RequiredProperties &required, const SearchEnvironment &environment,
	                                NativeCandidateWork &work) {
		work.Step();
		const auto version = memo.GetVersion();
		const auto &snapshot = memo.GetOperatorSnapshot(expression);
		const auto &op = snapshot.GetOperator();
		const auto &children = memo.GetChildGroups(expression);
		idx_t expression_count = 0;
		bool can_push_order = true;
		if (!InspectExpressions(op, work, expression_count, can_push_order) ||
		    !NativePhysicalPlanBuilder::IsSupported(op, implementation, children.size())) {
			return nullopt;
		}
		vector<shared_ptr<const BaseStatistics>> group_statistics;
		SearchCandidate result;
		result.expression = expression;
		result.children = children;
		auto canonical = memo.ResolveGroup(memo.GetExpressionGroup(expression));
		auto output_slots = Slots(memo.GetExpressionGroup(expression), canonical, work);
		auto properties = NativeCandidateProperties(Columns(canonical, work));
		vector<RequiredProperties> child_requests;
		for (auto child : children) {
			work.Step();
			RequiredProperties request;
			request.columns = Columns(memo.ResolveGroup(child), work);
			child_requests.push_back(std::move(request));
		}
		vector<optional_idx> output_to_input(properties.columns.size());
		vector<optional_idx> input_to_output(child_requests.size() == 1 ? child_requests[0].columns.size() : 0);
		column_binding_map_t<idx_t> input_slots;
		const bool transparent = implementation == NativePhysicalImplementation::PROJECTION ||
		                         implementation == NativePhysicalImplementation::FILTER ||
		                         implementation == NativePhysicalImplementation::STREAMING_LIMIT;
		const bool partition_transparent = implementation == NativePhysicalImplementation::PROJECTION ||
		                                   implementation == NativePhysicalImplementation::FILTER;
		const bool partitioned = implementation == NativePhysicalImplementation::PARTITIONED_AGGREGATE;
		if (!required.single_value_partitions.empty() && !partition_transparent) {
			if (implementation != NativePhysicalImplementation::TABLE_SCAN) {
				return nullopt;
			}
			const auto &get = op.Cast<LogicalGet>();
			if (!get.function.get_partition_data) {
				return nullopt;
			}
			vector<idx_t> positions;
			for (auto slot : required.single_value_partitions) {
				work.Step();
				auto found = std::find(output_slots.begin(), output_slots.end(), slot);
				if (found == output_slots.end()) {
					return nullopt;
				}
				positions.push_back(idx_t(found - output_slots.begin()));
			}
			if (!PhysicalPlanGenerator::HasSingleValuePartitions(context, get, positions)) {
				return nullopt;
			}
			work.budget.CheckInterrupt();
			properties.single_value_partitions = required.single_value_partitions;
		}
		const bool ordered = implementation == NativePhysicalImplementation::ORDER ||
		                     implementation == NativePhysicalImplementation::TOP_N;
		if ((transparent || ordered || partitioned) && children.size() == 1) {
			const auto &outputs = snapshot.GetOutputBindings();
			const auto &inputs = snapshot.GetChildOutputBindings()[0];
			auto child_slots = Slots(children[0], memo.ResolveGroup(children[0]), work);
			for (idx_t i = 0; i < inputs.size(); i++) {
				work.Step();
				input_slots.emplace(inputs[i], child_slots[i]);
			}
			for (idx_t i = 0; i < outputs.size(); i++) {
				work.Step();
				if (implementation == NativePhysicalImplementation::PROJECTION) {
					output_to_input[output_slots[i]] = InputSlot(input_slots, *op.expressions[i], work);
				} else {
					auto input = input_slots.find(outputs[i]);
					if (input != input_slots.end()) {
						output_to_input[output_slots[i]] = input->second;
					}
				}
			}
			for (idx_t i = 0; i < output_to_input.size(); i++) {
				work.Step();
				if (output_to_input[i].IsValid() && !input_to_output[output_to_input[i].GetIndex()].IsValid()) {
					input_to_output[output_to_input[i].GetIndex()] = i;
				}
			}
		}
		vector<idx_t> partition_input;
		if (partition_transparent) {
			for (auto slot : required.single_value_partitions) {
				work.Step();
				if (slot >= output_to_input.size() || !output_to_input[slot].IsValid()) {
					return nullopt;
				}
				partition_input.push_back(output_to_input[slot].GetIndex());
			}
			child_requests[0].single_value_partitions = partition_input;
		}
		if (partitioned) {
			auto copy = snapshot.CopyOperatorWithoutChildren();
			auto &aggregate = copy->Cast<LogicalAggregate>();
			for (auto &item : aggregate.expressions) {
				work.Step();
				auto &bound = item->Cast<BoundAggregateExpression>();
				if (bound.GetOrderBys()) {
					FunctionBinder::BindSortedAggregate(context, bound, aggregate.groups, aggregate.grouping_sets);
				}
			}
			if (!PhysicalPlanGenerator::CanUsePartitionedAggregate(aggregate)) {
				return nullopt;
			}
			for (auto &key : aggregate.groups) {
				auto slot = InputSlot(input_slots, *key, work);
				if (!slot.IsValid()) {
					return nullopt;
				}
				child_requests[0].single_value_partitions.push_back(slot.GetIndex());
			}
		}
		if (ordered) {
			properties.order.scope = PropertyScope::GLOBAL;
			const auto &orders = implementation == NativePhysicalImplementation::ORDER ? op.Cast<LogicalOrder>().orders
			                                                                           : op.Cast<LogicalTopN>().orders;
			for (auto &key : orders) {
				work.Step();
				auto slot = InputSlot(input_slots, *key.expression, work);
				optional_idx output;
				if (slot.IsValid() && slot.GetIndex() < input_to_output.size()) {
					output = input_to_output[slot.GetIndex()];
				}
				if (!output.IsValid()) {
					break;
				}
				const auto &type = key.expression->GetReturnType();
				properties.order.keys.push_back(
				    {output.GetIndex(), key.type, key.null_order,
				     type.id() == LogicalTypeId::VARCHAR ? StringType::GetCollation(type) : ""});
			}
		}
		auto partition_source = memo.GetPartitionedOrderSource(expression);
		if (partition_source.IsValid()) {
			const auto &source_snapshot = memo.GetOperatorSnapshot(partition_source);
			const auto &source_order = source_snapshot.GetOperator().Cast<LogicalOrder>();
			const auto &source_outputs = source_snapshot.GetOutputBindings();
			properties.order.scope = PropertyScope::GLOBAL;
			for (auto &key : source_order.orders) {
				work.Step();
				if (key.expression->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
					break;
				}
				auto binding = key.expression->Cast<BoundColumnRefExpression>().Binding();
				auto found = std::find(source_outputs.begin(), source_outputs.end(), binding);
				if (found == source_outputs.end()) {
					break;
				}
				const auto &type = key.expression->GetReturnType();
				properties.order.keys.push_back(
				    {output_slots[idx_t(found - source_outputs.begin())], key.type, key.null_order,
				     type.id() == LogicalTypeId::VARCHAR ? StringType::GetCollation(type) : ""});
			}
		}
		result.child_request = [child_requests, output_to_input, transparent,
		                        can_push_order](idx_t index, const RequiredProperties &required,
		                                        const vector<reference<const DerivedProperties>> &) {
			if (index >= child_requests.size()) {
				throw InternalException("Invalid native physical child request");
			}
			auto request = child_requests[index];
			if (transparent && can_push_order && index == 0) {
				request.order.scope = required.order.scope;
				for (auto key : required.order.keys) {
					if (key.slot >= output_to_input.size() || !output_to_input[key.slot].IsValid()) {
						request.order = OrderSpec();
						break;
					}
					key.slot = output_to_input[key.slot].GetIndex();
					request.order.keys.push_back(std::move(key));
				}
			}
			return ChildOptimizationRequest(std::move(request));
		};
		result.derive = [properties, input_to_output, transparent, partition_input,
		                 partition_output = required.single_value_partitions](
		                    const RequiredProperties &, const vector<reference<const DerivedProperties>> &selected) {
			auto derived = properties;
			if (!partition_input.empty() && !selected.empty() &&
			    selected[0].get().single_value_partitions == partition_input) {
				derived.single_value_partitions = partition_output;
			}
			if (transparent && !selected.empty()) {
				derived.order.scope = selected[0].get().order.scope;
				for (auto key : selected[0].get().order.keys) {
					optional_idx output;
					if (key.slot < input_to_output.size()) {
						output = input_to_output[key.slot];
					}
					if (!output.IsValid()) {
						break;
					}
					key.slot = output.GetIndex();
					derived.order.keys.push_back(std::move(key));
				}
			}
			return derived;
		};
		auto view = statistics.GetExpressionStatistics(expression);
		result.cost.output = CostRelation::FromStatistics(view, double(view.GetEstimatedRows()));
		result.cost.topology = environment.topology;
		for (auto child : children) {
			work.Step();
			auto child_view = statistics.GetGroupStatistics(child);
			result.cost.inputs.push_back(
			    CostRelation::FromStatistics(child_view, double(child_view.GetEstimatedRows())));
		}
		result.cost.extra_cpu_work =
		    MinValue(std::numeric_limits<double>::max(),
		             double(expression_count) * (result.cost.inputs.empty() ? result.cost.output.local_rows
		                                                                    : result.cost.inputs[0].local_rows));
		switch (implementation) {
		case NativePhysicalImplementation::UNION_ALL:
		case NativePhysicalImplementation::UNION_DISTINCT:
		case NativePhysicalImplementation::EXCEPT_ALL:
		case NativePhysicalImplementation::EXCEPT_DISTINCT:
		case NativePhysicalImplementation::INTERSECT_ALL:
		case NativePhysicalImplementation::INTERSECT_DISTINCT: {
			auto &setop = op.Cast<LogicalSetOperation>();
			if (implementation == NativePhysicalImplementation::UNION_ALL) {
				result.cost.operation = CostOperation::UNION_ALL;
			}
			if (implementation == NativePhysicalImplementation::UNION_DISTINCT) {
				result.cost.operation = CostOperation::UNION_DISTINCT;
			}
			if (implementation == NativePhysicalImplementation::EXCEPT_ALL) {
				result.cost.operation = CostOperation::EXCEPT_ALL;
			}
			if (implementation == NativePhysicalImplementation::EXCEPT_DISTINCT) {
				result.cost.operation = CostOperation::EXCEPT_DISTINCT;
			}
			if (implementation == NativePhysicalImplementation::INTERSECT_ALL) {
				result.cost.operation = CostOperation::INTERSECT_ALL;
			}
			if (implementation == NativePhysicalImplementation::INTERSECT_DISTINCT) {
				result.cost.operation = CostOperation::INTERSECT_DISTINCT;
			}
			result.cost.groups = result.cost.output.local_rows;
			result.cost.group_state_bytes = NativeCandidateAdd(64, result.cost.output.width_bytes);
			result.cost.variable_state = !setop.setop_all || setop.type != LogicalOperatorType::LOGICAL_UNION;
			if (!setop.setop_all || setop.type != LogicalOperatorType::LOGICAL_UNION) {
				for (auto &input : result.cost.inputs) {
					work.Step();
					result.cost.extra_cpu_work =
					    NativeCandidateAdd(result.cost.extra_cpu_work,
					                       double(setop.column_count + (setop.setop_all ? 1 : 0)) * input.local_rows);
				}
			}
			break;
		}
		case NativePhysicalImplementation::TABLE_SCAN:
		case NativePhysicalImplementation::DUMMY_SCAN:
		case NativePhysicalImplementation::EMPTY_RESULT:
			result.cost.operation = CostOperation::SCAN;
			break;
		case NativePhysicalImplementation::CROSS_PRODUCT:
			result.cost.operation = CostOperation::NESTED_LOOP_JOIN;
			result.cost.variable_state = true;
			break;
		case NativePhysicalImplementation::FILTER:
			result.cost.operation = CostOperation::FILTER;
			break;
		case NativePhysicalImplementation::PROJECTION:
			result.cost.operation = CostOperation::PROJECTION;
			break;
		case NativePhysicalImplementation::UNNEST:
			result.cost.operation = CostOperation::UNNEST;
			break;
		case NativePhysicalImplementation::HASH_JOIN:
		case NativePhysicalImplementation::NESTED_LOOP_JOIN:
			result.cost.operation = implementation == NativePhysicalImplementation::HASH_JOIN
			                            ? CostOperation::HASH_JOIN
			                            : CostOperation::NESTED_LOOP_JOIN;
			result.cost.variable_state = true;
			result.cost.extra_cpu_work = NativeCandidateAdd(
			    double(op.Cast<LogicalComparisonJoin>().conditions.size()) * result.cost.inputs[0].local_rows,
			    double(op.Cast<LogicalComparisonJoin>().conditions.size()) * result.cost.inputs[1].local_rows);
			break;
		case NativePhysicalImplementation::PARTITIONED_AGGREGATE:
		case NativePhysicalImplementation::PERFECT_HASH_AGGREGATE:
		case NativePhysicalImplementation::HASH_AGGREGATE:
		case NativePhysicalImplementation::UNGROUPED_AGGREGATE: {
			const bool perfect = implementation == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE;
			if (perfect && !PreparePerfectHashAggregate(snapshot, children[0], work, result.cost, group_statistics)) {
				return nullopt;
			}
			result.cost.operation =
			    perfect ? CostOperation::PERFECT_HASH_AGGREGATE
			            : (partitioned ? CostOperation::PARTITIONED_AGGREGATE : CostOperation::HASH_AGGREGATE);
			result.cost.groups = result.cost.output.local_rows;
			if (!perfect) {
				result.cost.group_state_bytes = NativeCandidateAdd(64, view.width_bytes);
				result.cost.extra_cpu_work = NativeCandidateAdd(
				    result.cost.extra_cpu_work,
				    double(op.Cast<LogicalAggregate>().groups.size()) *
				        (partitioned ? std::ceil(result.cost.inputs[0].local_rows / double(STANDARD_VECTOR_SIZE))
				                     : result.cost.inputs[0].local_rows));
			}
			result.cost.variable_state = true;
			for (auto &item : op.expressions) {
				work.Step();
				auto &aggregate = item->Cast<BoundAggregateExpression>();
				if (!aggregate.Function().HasStateSizeCallback()) {
					return nullopt;
				}
				AggregateStateInput input(aggregate.Function(), aggregate.BindInfo().get());
				if (!perfect) {
					result.cost.group_state_bytes = NativeCandidateAdd(
					    result.cost.group_state_bytes, double(aggregate.Function().GetStateSizeCallback()(input)));
				}
				work.budget.CheckInterrupt();
			}
			break;
		}
		case NativePhysicalImplementation::ORDER: {
			result.cost.operation = CostOperation::SORT;
			auto &order = op.Cast<LogicalOrder>();
			auto child_slots = Slots(children[0], memo.ResolveGroup(children[0]), work);
			const auto &raw_bindings = snapshot.GetChildOutputBindings()[0];
			vector<ColumnBinding> bindings(raw_bindings.size());
			for (idx_t i = 0; i < bindings.size(); i++) {
				work.Step();
				bindings[child_slots[i]] = raw_bindings[i];
			}
			vector<idx_t> projections;
			for (auto index : order.projection_map) {
				work.Step();
				projections.push_back(child_slots[index]);
			}
			PrepareSortCost(order.orders, child_requests[0].columns, std::move(bindings), std::move(projections), work,
			                result.cost);
			break;
		}
		case NativePhysicalImplementation::TOP_N: {
			auto &topn = op.Cast<LogicalTopN>();
			result.cost.operation = CostOperation::TOP_N;
			result.cost.retained_rows = NativeCandidateAdd(double(topn.limit), double(topn.offset));
			result.cost.variable_state = true;
			break;
		}
		case NativePhysicalImplementation::STREAMING_LIMIT:
			result.cost.operation = CostOperation::LIMIT;
			break;
		default:
			throw InternalException("Unregistered native physical cost operation");
		}
		if (version != memo.GetVersion()) {
			throw InternalException("Memo changed during native physical candidate registration");
		}
		result.implementation =
		    Register(expression, implementation, {}, view.GetEstimatedRows(), work, {}, std::move(group_statistics));
		result.executable = true;
		return result;
	}

	optional<SearchCandidate> Sort(GroupId group, const RequiredProperties &required,
	                               const SearchEnvironment &environment, NativeCandidateWork &work) {
		if (required.order.keys.empty() || !required.single_value_partitions.empty()) {
			return nullopt;
		}
		auto columns = Columns(group, work);
		double collation_functions = 0;
		vector<BoundOrderByNode> enforced_keys;
		for (auto &key : required.order.keys) {
			work.Step();
			if (key.slot >= columns.size()) {
				return nullopt;
			}
			auto comparison_type = columns[key.slot].type;
			if (!key.collation.empty()) {
				if (comparison_type.id() != LogicalTypeId::VARCHAR) {
					return nullopt;
				}
				comparison_type = LogicalType::VARCHAR_COLLATION(key.collation);
			}
			unique_ptr<Expression> expression = make_uniq<BoundColumnRefExpression>(
			    columns[key.slot].type, ColumnBinding(TableIndex(0), ProjectionIndex(key.slot)));
			ExpressionBinder::PushCollation(context, expression, comparison_type);
			vector<reference<const Expression>> pending {*expression};
			while (!pending.empty()) {
				work.Step();
				auto &current = pending.back().get();
				pending.pop_back();
				if (current.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
					collation_functions = NativeCandidateAdd(collation_functions, 1);
				}
				ExpressionIterator::EnumerateChildren(current,
				                                      [&](const Expression &child) { pending.emplace_back(child); });
			}
			enforced_keys.emplace_back(key.direction, key.null_order, std::move(expression));
		}
		auto properties = NativeCandidateProperties(columns);
		properties.order = required.order;
		if (!properties.Satisfies(required, environment.topology)) {
			return nullopt;
		}
		SearchCandidate result;
		result.expression = memo.GetRepresentativeExpressionId(group);
		result.children = {group};
		result.enforcer = true;
		RequiredProperties child;
		child.columns = columns;
		result.child_request = [child](idx_t index, const RequiredProperties &,
		                               const vector<reference<const DerivedProperties>> &) {
			if (index) {
				throw InternalException("Invalid native sort enforcer child");
			}
			return ChildOptimizationRequest(child);
		};
		result.derive = [properties](const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
			return properties;
		};
		auto view = statistics.GetGroupStatistics(group);
		result.cost.operation = CostOperation::SORT;
		result.cost.output = CostRelation::FromStatistics(view, double(view.GetEstimatedRows()));
		result.cost.extra_cpu_work =
		    MinValue(std::numeric_limits<double>::max(), collation_functions * double(view.GetEstimatedRows()));
		result.cost.inputs = {result.cost.output};
		vector<ColumnBinding> bindings;
		for (idx_t i = 0; i < columns.size(); i++) {
			work.Step();
			bindings.emplace_back(TableIndex(0), ProjectionIndex(i));
		}
		PrepareSortCost(enforced_keys, columns, std::move(bindings), {}, work, result.cost);
		result.cost.topology = environment.topology;
		result.implementation = Register(result.expression, NativePhysicalImplementation::ORDER, required.order,
		                                 view.GetEstimatedRows(), work, std::move(enforced_keys));
		result.executable = true;
		return result;
	}

	bool SupportsRequest(GroupId group, const RequiredProperties &required, const SearchEnvironment &environment,
	                     NativeCandidateWork &work) const {
		environment.topology.Validate();
		required.Validate(environment.topology);
		if (environment.topology.hosts != 1 || required.rewindability.rescan || required.rewindability.replay ||
		    required.rewindability.mark_restore) {
			return false;
		}
		auto properties = NativeCandidateProperties(Columns(group, work));
		auto structural = required;
		structural.order = OrderSpec();
		structural.single_value_partitions.clear();
		return properties.Satisfies(structural, environment.topology);
	}
};

NativePhysicalCandidateProvider::NativePhysicalCandidateProvider(ClientContext &context, const Memo &memo,
                                                                 NativeStatisticsProvider &statistics)
    : state(make_uniq<State>(context, memo, statistics)) {
}
NativePhysicalCandidateProvider::~NativePhysicalCandidateProvider() {
}
idx_t NativePhysicalCandidateProvider::GetVersion() const {
	return state->GetVersion();
}
StatisticsVersion NativePhysicalCandidateProvider::GetStatisticsVersion() const {
	return state->statistics.GetVersion();
}
vector<PropertyColumn> NativePhysicalCandidateProvider::GetOutputColumns(GroupId group, SearchBudget &budget) {
	NativeCandidateWork work {budget, true};
	return state->Columns(state->memo.ResolveGroup(group), work);
}
const NativePhysicalCandidateRecipe &NativePhysicalCandidateProvider::GetRecipe(ImplementationId implementation) const {
	if (!implementation.IsValid() || implementation.index >= state->recipes.size()) {
		throw InternalException("Unknown native physical recipe ID");
	}
	state->GetVersion();
	state->statistics.GetVersion();
	auto &recipe = *state->recipes[implementation.index];
	if (recipe.memo_version != state->memo.GetVersion()) {
		throw InternalException("Stale native physical recipe");
	}
	return recipe;
}
optional<SearchCandidate> NativePhysicalCandidateProvider::GetSeedCandidate(GroupId group,
                                                                            const RequiredProperties &required,
                                                                            const SearchEnvironment &environment,
                                                                            SearchBudget &budget) {
	NativeCandidateWork work {budget, true};
	group = state->memo.ResolveGroup(group);
	if (!state->SupportsRequest(group, required, environment, work)) {
		return nullopt;
	}
	auto expression = state->memo.GetRepresentativeExpressionId(group);
	for (auto implementation : NativeImplementations(state->memo.GetOperatorSnapshot(expression).GetOperator().type)) {
		auto candidate = state->Build(expression, implementation, required, environment, work);
		if (candidate && (required.order.keys.empty() ||
		                  candidate->derive(required, {}).Satisfies(required, environment.topology))) {
			return candidate;
		}
	}
	return state->Sort(group, required, environment, work);
}
SearchCandidateBatch NativePhysicalCandidateProvider::GetCandidates(GroupId group, const RequiredProperties &required,
                                                                    const SearchEnvironment &environment,
                                                                    SearchBudget &budget) {
	NativeCandidateWork work {budget, false};
	SearchCandidateBatch result;
	try {
		group = state->memo.ResolveGroup(group);
		if (!state->SupportsRequest(group, required, environment, work)) {
			return result;
		}
		for (auto expression : state->memo.GetGroupExpressions(group)) {
			work.Step();
			for (auto implementation :
			     NativeImplementations(state->memo.GetOperatorSnapshot(expression).GetOperator().type)) {
				auto candidate = state->Build(expression, implementation, required, environment, work);
				if (candidate) {
					result.candidates.push_back(std::move(*candidate));
				}
			}
		}
		auto sort = state->Sort(group, required, environment, work);
		if (sort) {
			result.candidates.push_back(std::move(*sort));
		}
	} catch (const NativeCandidateBudgetExhausted &) {
		result.complete = false;
	}
	return result;
}
} // namespace duckdb
