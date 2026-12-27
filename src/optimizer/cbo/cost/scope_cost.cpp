#include "column_data_cost.hpp"
#include "../metadata/cost_metadata.hpp"
#include "../base/source_properties.hpp"
#include "duckdb/optimizer/cbo/operators/physical_scope.hpp"
#include "duckdb/optimizer/cbo/engine/selection_catalog.hpp"
#include "duckdb/optimizer/cbo/operators/family_parameters.hpp"
#include "duckdb/common/types/row/tuple_data_layout.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/aggregate_plan.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"

namespace duckdb {
namespace cbo {
PhysicalSourceCapabilities CTESourceCapabilities(const PhysicalSourceCapabilities &producer, CTEExecutionPolicy policy,
                                                 bool preserve_insertion_order, idx_t native_threads) {
	const auto fixed = CTEProducerPlan::Bind(producer.source_order, producer.supports_batch_index,
	                                         preserve_insertion_order, native_threads);
	return {fixed.source_order, policy == CTEExecutionPolicy::MATERIALIZE || fixed.use_batch_index};
}

optional_ptr<const CTEPlanInput> CostMetadata::CTEBinding(const CostContext &consumer) const {
	return ResolveCTEInput(memo, statistics, consumer, GetVersion());
}
optional_ptr<const CTEPlanInput> ResolveCTEInput(const Memo &memo, NativeStatisticsProvider &statistics,
                                                 const CostContext &consumer, idx_t version) {
	auto &ref = memo.GetOperatorSnapshot(consumer.expression).GetOperator().Cast<LogicalCTERef>();
	optional_ptr<const CTEPlanInput> result;
	for (auto &input : consumer.key->inputs.cte_plans) {
		if (input.cte != ref.cte_index) {
			continue;
		}
		if (result || !input.producer || !input.producer->IsExecutable() ||
		    input.producer->key->stage != consumer.key->stage || input.producer->key->implementations != version ||
		    !(input.producer->key->statistics == statistics.GetVersion()) ||
		    memo.ResolveGroup(statistics.GetCTEProducerGroup(consumer.expression)) != input.producer->key->group) {
			throw InvalidInputException("Native CTE physical input does not match its producer");
		}
		result = input;
	}
	return result;
}

namespace {
struct CTEOrderProgress {
	Memo::SlotMappingProgress walk;
	optional<MemoSlotMapping> input;
	optional<MemoSlotMapping> output;
	OrderSpec order;
};

void DeriveCTEProperties(CostMetadata &metadata, const CostContext &consumer, DerivedProperties &properties,
                         NativeCandidateWork &work, CTEOrderProgress &cursor) {
	auto &statistics = metadata.statistics;
	const auto &memo = metadata.memo;
	auto preserve_insertion_order = Settings::Get<PreserveInsertionOrderSetting>(metadata.context);
	auto cte = metadata.CTEBinding(consumer);
	if (!cte) {
		return;
	}
	if (statistics.IsRecursiveCTEReference(consumer.expression)) {
		cbo::SetNativeSourceProperties(properties, {OrderPreservationType::INSERTION_ORDER, false},
		                               preserve_insertion_order);
		return;
	}
	auto &producer = *cte->producer;
	auto sources = NativeChildSourceCapabilities({producer.properties});
	if (!sources) {
		return;
	}
	auto caps = CTESourceCapabilities((*sources)[0], cte->execution_policy, preserve_insertion_order,
	                                  metadata.sources.native_threads);
	cbo::SetNativeSourceProperties(properties, caps, preserve_insertion_order);
	if (caps.source_order == OrderPreservationType::NO_ORDER) {
		return;
	}
	if (!cursor.input) {
		auto input = statistics.GetCTEProducerGroup(consumer.expression);
		cursor.input = memo.GetSlotMapping(producer.key->group, input, [&]() { work.Step(); }, cursor.walk);
	}
	if (!cursor.output) {
		cursor.output = memo.GetSlotMapping(
		    memo.GetExpressionGroup(consumer.expression), consumer.key->group, [&]() { work.Step(); }, cursor.walk);
	}
	if (cursor.input->GetColumnCount() != cursor.output->GetColumnCount()) {
		throw InvalidInputException("Native CTE physical input changes its producer layout");
	}
	const auto &order = producer.properties.order;
	cursor.order.scope = order.scope;
	auto &keys = cursor.order.keys;
	while (keys.size() < order.keys.size()) {
		work.Step();
		auto key = order.keys[keys.size()];
		if (key.slot >= cursor.input->GetColumnCount()) {
			throw InvalidInputException("Native CTE producer order has an invalid output slot");
		}
		key.slot = cursor.output->GetTarget(cursor.input->GetTarget(key.slot));
		keys.push_back(std::move(key));
	}
}

class ReaderTask final : public CostPreparationTask {
public:
	bool Apply(const SelectedCostInputs &inputs, CostInput &) override {
		auto &properties = inputs.selection.properties;
		DeriveCTEProperties(inputs.metadata, inputs.owner, properties, inputs.work, cursor);
		properties.order = std::move(cursor.order);
		return true;
	}

private:
	CTEOrderProgress cursor;
};
struct CTEDeliveryProgress {
	enum class Mode : uint8_t { SCHEDULED, BUFFERED, DIRECT, SERIALIZED };
	struct Branch {
		reference<const CostContext> node;
		Mode mode;
		bool waits_for_build;
		double prefix = 0;
		idx_t next_child = 0;
		optional_idx references_before = optional_idx();
		optional_ptr<const CostContext> nested_producer = nullptr;
		bool grouped_input = false;
	};

	vector<Branch> pending;
	PipelineBroadcastExchangeConsumerSummary consumers;
	double prefix_rows = 0;
	double gated_prefix_rows = 0;
	idx_t gated_readers = 0;
	idx_t grouped_readers = 0;
	reference_set_t<const CostContext> independent_producers;
	idx_t cte_references = 0;
	bool exhaustive_reader = false;
	bool blocking_sort = false;
	bool started = false;
};

PipelineBroadcastExchangeConsumerSummary EstimateCTEDelivery(CostMetadata &metadata, const CostContext &owner,
                                                             TableIndex cte, NativeCandidateWork &work,
                                                             CTEDeliveryProgress &cursor) {
	using Mode = CTEDeliveryProgress::Mode;
	const auto &memo = metadata.memo;
	if (!cursor.started) {
		cursor.pending.push_back({*owner.children[1], Mode::SCHEDULED, false});
		cursor.started = true;
	}
	while (!cursor.pending.empty()) {
		work.Step();
		const auto &node = cursor.pending.back().node.get();
		auto mode = cursor.pending.back().mode;
		const auto &branch = cursor.pending.back();
		const bool depends =
		    branch.references_before.IsValid() && cursor.cte_references != branch.references_before.GetIndex();
		const bool waits_for_build = branch.waits_for_build || (!branch.nested_producer && depends);
		auto prefix = cursor.pending.back().prefix;
		const auto grouped_input = branch.grouped_input;
		const auto next = cursor.pending.back().next_child;
		if (!node.parameters || !node.physical_expression.IsValid()) {
			return {};
		}
		auto &parameters = node.parameters->Get<NativeCandidateParameters>();
		auto &physical = memo.GetPhysicalExpression(node.physical_expression);
		if (!physical.op || physical.op->family != parameters.physical_operator) {
			return {};
		}
		const auto flow = physical.op->ExchangeInput();
		const bool aggregate = flow == ExchangeFlow::GROUPED || flow == ExchangeFlow::REDUCTION;
		const bool external = mode == Mode::DIRECT || mode == Mode::SERIALIZED;
		if (aggregate || (external && flow == ExchangeFlow::FORWARD)) {
			// Both explicit projections and the projection extracted below an aggregate must be parallel.
			const auto &snapshot = memo.GetOperatorSnapshot(node.expression);
			if (snapshot.GetScalarProperties([&]() { work.Step(); }).requires_ordered_execution) {
				return {};
			}
		}
		// A nested body follows its producer. Publish independence only after the whole producer was visited.
		if (branch.nested_producer && !depends) {
			cursor.independent_producers.insert(*branch.nested_producer);
		}
		cursor.pending.pop_back();
		switch (flow) {
		case ExchangeFlow::LEAF:
			if (!node.children.empty()) {
				return {};
			}
			continue;
		case ExchangeFlow::READER: {
			const auto binding = metadata.CTEBinding(node);
			if (binding && binding->cte != cte) {
				// Only a dependency propagates across exchanges. The sibling owns its reader and prefix.
				if (!cursor.independent_producers.count(*binding->producer)) {
					cursor.cte_references++;
				}
				continue;
			}
			cursor.cte_references++;
			if (!binding || binding->producer != owner.children[0] ||
			    binding->execution_policy != CTEExecutionPolicy::ADAPTIVE) {
				return {};
			}
			auto &consumers = cursor.consumers;
			if (mode == Mode::SERIALIZED) {
				if (waits_for_build) {
					return {};
				}
				consumers.unresolved++;
			} else if (mode == Mode::DIRECT) {
				consumers.direct++;
				cursor.grouped_readers += idx_t(grouped_input);
			} else if (mode == Mode::BUFFERED) {
				auto &longest = waits_for_build ? cursor.gated_prefix_rows : cursor.prefix_rows;
				longest = MaxValue(longest, prefix);
				consumers.buffered++;
				cursor.gated_readers += idx_t(waits_for_build);
			} else {
				consumers.materialized++;
				cursor.exhaustive_reader = !waits_for_build;
			}
			continue;
		}
		case ExchangeFlow::GROUPED:
		case ExchangeFlow::REDUCTION: {
			const auto &recipe = parameters.AggregateProgram().expressions;
			// A limit above this sink bounds output groups, not the input of its own pipeline.
			if (!recipe || (flow == ExchangeFlow::REDUCTION && recipe->IsOrderDependent())) {
				return {};
			}
			mode = Mode::DIRECT;
			prefix = 0;
			break;
		}
		case ExchangeFlow::BARRIER:
			// A blocking sort consumes its entire input and does not accept direct external pushes.
			if (node.input.operation == CostOperation::SORT) {
				cursor.blocking_sort = true;
				mode = Mode::SCHEDULED;
				prefix = 0;
			}
			break;
		case ExchangeFlow::PREFIX: {
			const auto &limit = memo.GetOperatorSnapshot(node.expression).GetOperator().Cast<LogicalLimit>();
			if (mode == Mode::BUFFERED || limit.limit_val.Type() != LimitNodeType::CONSTANT_VALUE ||
			    !limit.limit_val.GetConstantValue() ||
			    (limit.offset_val.Type() != LimitNodeType::UNSET &&
			     limit.offset_val.Type() != LimitNodeType::CONSTANT_VALUE)) {
				return {};
			}
			const auto offset = limit.offset_val.Type() == LimitNodeType::CONSTANT_VALUE
			                        ? double(limit.offset_val.GetConstantValue())
			                        : 0;
			prefix = NativeCandidateAdd(double(limit.limit_val.GetConstantValue()), offset);
			mode = Mode::BUFFERED;
			break;
		}
		case ExchangeFlow::NESTED:
			if (mode == Mode::BUFFERED || node.children.size() != 2) {
				return {};
			}
			// The nested producer starts its own pipeline. Only its body inherits the parent build dependency.
			cursor.pending.push_back(
			    {*node.children[1], mode, waits_for_build, 0, 0, cursor.cte_references, *node.children[0]});
			cursor.pending.push_back({*node.children[0], Mode::SCHEDULED, false});
			continue;
		case ExchangeFlow::FANOUT:
			if (mode != Mode::SCHEDULED || node.children.size() < 2) {
				return {};
			}
			// Union siblings inherit the same dependency. Keep wide fanouts interruptible.
			if (next + 2 < node.children.size()) {
				cursor.pending.push_back({node, mode, waits_for_build, 0, next + 1});
			} else {
				cursor.pending.push_back({*node.children[next + 1], mode, waits_for_build});
			}
			cursor.pending.push_back({*node.children[next], mode, waits_for_build});
			continue;
		case ExchangeFlow::BUILD_FIRST: {
			if (mode == Mode::BUFFERED || node.children.size() != 2) {
				return {};
			}
			// Hash builds accept external input. A probe also needs a compatible downstream sink.
			const auto build = node.input.operation == CostOperation::HASH_JOIN ? Mode::SERIALIZED : Mode::SCHEDULED;
			const auto probe = external ? build : Mode::SCHEDULED;
			cursor.pending.push_back({*node.children[0], probe, waits_for_build, 0, 0, cursor.cte_references});
			cursor.pending.push_back({*node.children[1], build, false});
			continue;
		}
		case ExchangeFlow::FORWARD:
			break;
		case ExchangeFlow::FILTER:
			if (mode == Mode::BUFFERED) {
				return {};
			}
			break;
		default:
			return {};
		}
		if (node.children.size() != 1) {
			return {};
		}
		cursor.pending.push_back({*node.children[0], mode, waits_for_build, prefix});
		// Grouping creates a fresh sink pipeline. Require the scan immediately below it.
		cursor.pending.back().grouped_input = flow == ExchangeFlow::GROUPED;
	}
	auto consumers = cursor.consumers;
	const auto readers = consumers.materialized + consumers.ExchangeConsumerCount() + consumers.unresolved;
	// Multiple readers behind blocking sorts need the complete pipeline dependency graph.
	if (cursor.blocking_sort && readers != 1) {
		return {};
	}
	if (consumers.unresolved) {
		// Only competing streams need a runtime fanout decision.
		if (readers == 1) {
			consumers.direct++;
		} else if (consumers.materialized) {
			consumers.materialized += consumers.unresolved;
		} else {
			return {};
		}
		consumers.unresolved = 0;
	}
	// PhysicalCTE buffers a sole reader even without a stopping limit.
	if (cursor.exhaustive_reader && consumers.materialized == 1 && !consumers.ExchangeConsumerCount()) {
		consumers.materialized = 0;
		consumers.buffered = 1;
		cursor.prefix_rows = owner.children[0]->input.output.local_rows;
	}
	if (consumers.direct) {
		// Direct pushes keep the producer live even when buffered readers cannot start yet.
		cursor.prefix_rows = MaxValue(cursor.prefix_rows, cursor.gated_prefix_rows);
	} else {
		consumers.buffered -= cursor.gated_readers;
		consumers.materialized += cursor.gated_readers;
	}
	return consumers;
}

class ProducerTask final : public CostPreparationTask {
public:
	bool Apply(const SelectedCostInputs &task, CostInput &cost) override {
		auto &metadata = task.metadata;
		auto &context = task.context;
		const auto &memo = task.memo;
		auto &work = task.work;
		const auto &owner = task.owner;
		const auto native_threads = task.sources.native_threads;
		auto &types = types_buffer;
		const auto &outputs = memo.GetOperatorSnapshot(owner.expression).GetChildOutputTypes()[0];
		while (types.size() < outputs.size()) {
			work.Step();
			types.push_back(outputs[types.size()]);
		}
		collection.Prepare(metadata, owner.expression, 0, *owner.children[0], work);
		auto &op = memo.GetOperatorSnapshot(owner.expression).GetOperator().Cast<LogicalMaterializedCTE>();
		if (cost.cte_policy == CTEExecutionPolicy::ADAPTIVE) {
			if (!delivery_state) {
				delivery_state = make_uniq<CTEDeliveryProgress>();
			}
			cost.cte_delivery = EstimateCTEDelivery(metadata, owner, op.table_index, work, *delivery_state);
			const auto &delivery = cost.cte_delivery;
			if (delivery.direct && delivery.direct == delivery_state->grouped_readers && !delivery.buffered &&
			    !delivery.materialized) {
				cost.direct_grouped_consumers = delivery.direct;
			}
			if (delivery.buffered) {
				cost.consumed_rows = delivery_state->prefix_rows;
				if (native_threads > 1) {
					auto sources = NativeChildSourceCapabilities({owner.children[0]->properties});
					// Pending batches have their own watermark when the exchange restores order.
					const bool staged =
					    !sources ||
					    CTESourceCapabilities((*sources)[0], cost.cte_policy,
					                          Settings::Get<PreserveInsertionOrderSetting>(context), native_threads)
					        .supports_batch_index;
					cost.cte_read_ahead_chunks = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * (staged ? 2 : 1);
				}
			}
		}
		auto &producer = owner.children[0]->properties;
		auto batch_index = producer.native_source_batch_index;
		if (!batch_index && producer.source_batch_index) {
			batch_index = true;
		}
		task.parameters = cbo::FreezeParameters(
		    NativeCTEParameters::Freeze(context, std::move(types), op.materialize, producer.native_source_order,
		                                batch_index, cost.cte_policy, cost.direct_grouped_consumers));
		cost.cte_materialization_rows = owner.children[0]->baseline_statistics->max_cardinality;

		cost.column_data_block = std::move(collection.block);
		return true;
	}

private:
	ColumnDataProgress collection;
	vector<LogicalType> types_buffer;
	unique_ptr<CTEDeliveryProgress> delivery_state;
};

class RecursiveTask final : public CostPreparationTask {
public:
	bool Apply(const SelectedCostInputs &task, CostInput &cost) override {
		auto &context = task.context;
		auto &work = task.work;
		if (cost.operation == CostOperation::RECURSIVE_UNION || cost.recursive_using_key) {
			auto &rec = task.logical.Cast<LogicalRecursiveCTE>();
			vector<LogicalType> types;
			vector<AggregateObject> aggregates;
			vector<unique_ptr<Expression>> representatives;
			if (cost.recursive_using_key) {
				for (auto &payload : rec.payload_aggregates) {
					work.budget.CheckInterrupt();
					aggregates.emplace_back(payload->Cast<BoundAggregateExpression>());
				}
				for (auto &key : rec.key_targets) {
					work.budget.CheckInterrupt();
					unique_ptr<Expression> normalizer;
					auto index = key->Cast<BoundColumnRefExpression>().Binding().column_index.GetIndex();
					auto representative =
					    PrepareRecursiveKey(context, key->GetReturnType(), types.size(), index, normalizer);
					types.push_back(normalizer->GetReturnType());
					if (representative) {
						aggregates.emplace_back(representative->Cast<BoundAggregateExpression>());
						representatives.push_back(std::move(representative));
					}
				}
			} else {
				types = rec.internal_types;
			}
			types.push_back(LogicalType::HASH);
			TupleDataLayout layout;
			layout.Initialize(std::move(types), std::move(aggregates), TupleDataValidityType::CAN_HAVE_NULL_VALUES);
			auto memory = cbo::GroupedJoinMemory(context, layout, cost.output.local_rows, cost.output.width_bytes, 0);
			if (!memory) {
				return false;
			}
			cost.aggregate_memory_bytes = *memory;
		}

		collection.Materialize(task, cost, cost.build_child);
		return true;
	}

private:
	ColumnDataProgress collection;
};

template <class TASK>
class ScopeProgram final : public CostProgram {
public:
	explicit ScopeProgram(idx_t nodes) : nodes(nodes) {
	}
	double ExpressionWork(const CostInput &cost) const override {
		return NativeCandidateAdd(0, double(nodes) *
		                                 (cost.inputs.empty() ? cost.output.local_rows : cost.inputs[0].local_rows));
	}
	unique_ptr<CostPreparationTask> Start() const override {
		return make_uniq<TASK>();
	}

private:
	const idx_t nodes;
};
} // namespace
shared_ptr<const CostProgram> CTEReaderCost(const NativeScalarProperties &scalar) {
	return make_shared_ptr<const ScopeProgram<ReaderTask>>(scalar.node_count);
}
shared_ptr<const CostProgram> CTEProducerCost(const NativeScalarProperties &scalar) {
	return make_shared_ptr<const ScopeProgram<ProducerTask>>(scalar.node_count);
}
shared_ptr<const CostProgram> RecursiveCost(const NativeScalarProperties &scalar) {
	return make_shared_ptr<const ScopeProgram<RecursiveTask>>(scalar.node_count);
}

} // namespace cbo
} // namespace duckdb
