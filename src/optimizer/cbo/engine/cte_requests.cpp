#include "../metadata/cost_metadata.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/optimizer/cbo/engine/source_requests.hpp"
#include "duckdb/optimizer/cbo/operators/native_family.hpp"
#include "duckdb/optimizer/cbo/operators/physical_scope.hpp"

namespace duckdb {
namespace cbo {
void CTESourceRequests(SourceRequests &requests, bool materialize) {
	auto add = [&](PhysicalOperatorId family, optional<PhysicalSourceCapabilities> producer) {
		requests.Add(
		    [producer](idx_t slot, const RequiredProperties &parent, RequiredProperties &child) {
			    if (slot == 1) {
				    SourceRequests::Forward(slot, parent, child);
			    } else if (producer) {
				    child.native_source_order = producer->source_order;
				    child.native_source_batch_index = producer->supports_batch_index;
			    }
		    },
		    family);
	};
	const auto &required = requests.required;
	for (idx_t i = 0; i < (materialize ? 1U : 2U); i++) {
		auto family = i ? PhysicalOperatorId(native_family::MATERIALIZED) : PhysicalOperatorId();
		add(family, nullopt);
		if (required.native_source_order || required.native_source_batch_index || required.source_batch_index ||
		    required.preserve_source_order) {
			for (auto order : {OrderPreservationType::NO_ORDER, OrderPreservationType::INSERTION_ORDER,
			                   OrderPreservationType::FIXED_ORDER}) {
				for (bool batch : {false, true}) {
					requests.work.Step();
					add(family, PhysicalSourceCapabilities {order, batch});
				}
			}
		}
	}
}
namespace {
class ProducerRefinement final : public InputRefinementTask {
public:
	ProducerRefinement(const Memo &memo, NativeStatisticsProvider &statistics) : memo(memo), statistics(statistics) {
	}
	optional<RequiredProperties> Next(const CostContext &selected, SearchBudget &budget) override {
		NativeCandidateWork work {budget, false};
		try {
			return CTEProducerRequest(selected, work, progress);
		} catch (const NativeCandidateBudgetExhausted &) {
			return nullopt;
		}
	}

private:
	const Memo &memo;
	NativeStatisticsProvider &statistics;
	MemoSlotMapping Slots(GroupId from, GroupId to, NativeCandidateWork &work, Memo::SlotMappingProgress &cursor) {
		return memo.GetSlotMapping(
		    from, to, [&]() { work.Step(); }, cursor);
	}
	struct CTESafetyFrame {
		enum class Role : uint8_t { PRODUCER, INPUT, QUERY };
		CTESafetyFrame(const CostContext &plan, Role role) : plan(plan), role(role) {
		}
		reference<const CostContext> plan;
		Role role;
		bool entered = false;
		bool checked = false;
		idx_t child = 0;
	};

	struct CTEColumnFrame {
		explicit CTEColumnFrame(const CostContext &plan) : plan(plan) {
		}
		reference<const CostContext> plan;
		bool entered = false;
		optional<MemoSlotMapping> outputs;
		optional<MemoSlotMapping> inputs;
		column_binding_map_t<optional_idx> bindings;
		idx_t child = 0;
		idx_t column = 0;
	};

	struct CTERequestProgress {
		vector<shared_ptr<const CostContext>> children;
		vector<CTESafetyFrame> safety;
		reference_set_t<const CostContext> safe_producers;
		idx_t root = 0;
		vector<CTEColumnFrame> path;
		idx_t nodes = 0;
		Memo::SlotMappingProgress walk;
		//! Completed child slots are consumed by the parent before advancing to the next child.
		optional<vector<optional_idx>> columns;
		optional<MemoSlotMapping> output;
		optional<MemoSlotMapping> remap;
		optional<RequiredProperties> required;
		idx_t column = 0;
		idx_t distribution = 0;
		idx_t partition = 0;
		idx_t order = 0;
		OrderSpec requested;
	};
	CTERequestProgress progress;

	bool CTEReorderSafe(CTERequestProgress &cursor, NativeCandidateWork &work) {
		using Role = CTESafetyFrame::Role;
		auto &stack = cursor.safety;
		while (!stack.empty()) {
			auto &frame = stack.back();
			auto &plan = frame.plan.get();
			if (!frame.entered) {
				work.Step();
				if (stack.size() > 1000 || ++cursor.nodes > 100000) {
					throw InvalidInputException("Native CTE requirement graph exceeds its limit");
				}
				frame.entered = true;
			}
			if (!frame.checked) {
				const auto &snapshot = memo.GetOperatorSnapshot(plan.expression);
				const auto &op = snapshot.GetOperator();
				if (op.HasLocalSideEffects() ||
				    (op.type == LogicalOperatorType::LOGICAL_GET &&
				     op.Cast<LogicalGet>().function.stability == FunctionStability::VOLATILE)) {
					return false;
				}
				if (frame.role == Role::QUERY &&
				    (op.type == LogicalOperatorType::LOGICAL_LIMIT || op.type == LogicalOperatorType::LOGICAL_TOP_N ||
				     op.type == LogicalOperatorType::LOGICAL_SAMPLE || op.type == LogicalOperatorType::LOGICAL_WINDOW ||
				     op.type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER ||
				     op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY)) {
					return false;
				}
				const auto &scalar = snapshot.GetScalarProperties([&]() { work.Step(); });
				if (!scalar.supported_bindings || !scalar.can_push_order) {
					return false;
				}
				frame.checked = true;
				if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
					auto input = ResolveCTEInput(memo, statistics, plan, plan.key->implementations);
					if (!input) {
						return false;
					}
					if (!cursor.safe_producers.count(*input->producer)) {
						stack.emplace_back(*input->producer, Role::PRODUCER);
					}
					continue;
				}
			}
			if (frame.child == plan.children.size()) {
				// Only completed producers can be reused. Query paths have stricter order barriers.
				if (frame.role == Role::PRODUCER) {
					cursor.safe_producers.insert(plan);
				}
				stack.pop_back();
				continue;
			}
			auto &child = plan.children[frame.child++];
			if (!child) {
				return false;
			}
			const auto role = frame.role == Role::QUERY ? Role::QUERY : Role::INPUT;
			stack.emplace_back(*child, role);
		}
		return true;
	}

	void CTEOutputColumns(TableIndex cte, NativeCandidateWork &work, CTERequestProgress &cursor) {
		auto &path = cursor.path;
		while (!path.empty()) {
			auto &frame = path.back();
			auto &plan = frame.plan.get();
			if (!frame.entered) {
				work.Step();
				if (path.size() > 1000 || ++cursor.nodes > 100000) {
					throw InvalidInputException("Native CTE column mapping exceeds its limit");
				}
				frame.entered = true;
			}
			if (plan.enforcer) {
				if (plan.children.size() != 1 || plan.children[0]->key->group != plan.key->group) {
					throw InternalException("Native CTE order mapping has an invalid enforcer");
				}
				if (!cursor.columns) {
					path.emplace_back(*plan.children[0]);
				} else {
					path.pop_back();
				}
				continue;
			}
			auto &snapshot = memo.GetOperatorSnapshot(plan.expression);
			auto &op = snapshot.GetOperator();
			if (!frame.outputs) {
				frame.outputs = Slots(memo.GetExpressionGroup(plan.expression), plan.key->group, work, cursor.walk);
			}
			auto &outputs = *frame.outputs;
			const bool ref = op.type == LogicalOperatorType::LOGICAL_CTE_REF;
			if (!ref && memo.GetChildGroups(plan.expression).size() != plan.children.size()) {
				throw InternalException("Native CTE order mapping has an invalid child graph");
			}
			if (!ref && frame.child < plan.children.size()) {
				auto &groups = memo.GetChildGroups(plan.expression);
				auto &child = *plan.children[frame.child];
				if (!cursor.columns) {
					path.emplace_back(child);
					continue;
				}
				if (!frame.inputs) {
					frame.inputs = Slots(groups[frame.child], child.key->group, work, cursor.walk);
				}
				auto &bindings = snapshot.GetChildOutputBindings()[frame.child];
				for (auto &j = frame.column; j < bindings.size(); j++) {
					work.Step();
					auto value = (*cursor.columns)[frame.inputs->GetTarget(j)];
					auto inserted = frame.bindings.emplace(bindings[j], value);
					auto &previous = inserted.first->second;
					if (!inserted.second && (previous.IsValid() != value.IsValid() ||
					                         (previous.IsValid() && previous.GetIndex() != value.GetIndex()))) {
						previous = optional_idx();
					}
				}
				cursor.columns.reset();
				frame.inputs.reset();
				frame.column = 0;
				frame.child++;
				continue;
			}
			if (!cursor.columns) {
				cursor.columns.emplace(outputs.GetColumnCount());
			}
			if (!ref || op.Cast<LogicalCTERef>().cte_index == cte) {
				for (auto &i = frame.column; i < outputs.GetColumnCount(); i++) {
					work.Step();
					if (ref) {
						(*cursor.columns)[outputs.GetTarget(i)] = i;
						continue;
					}
					auto binding = snapshot.GetOutputBindings()[i];
					if (op.type == LogicalOperatorType::LOGICAL_PROJECTION) {
						auto &expression = *op.expressions[i];
						if (expression.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
						    expression.Cast<BoundColumnRefExpression>().Depth()) {
							continue;
						}
						binding = expression.Cast<BoundColumnRefExpression>().Binding();
					}
					auto found = frame.bindings.find(binding);
					if (found != frame.bindings.end()) {
						(*cursor.columns)[outputs.GetTarget(i)] = found->second;
					}
				}
			}
			path.pop_back();
		}
	}

	optional<RequiredProperties> CTEProducerRequest(const CostContext &selected, NativeCandidateWork &work,
	                                                CTERequestProgress &cursor) {
		if (cursor.children.empty()) {
			work.Step();
			if (selected.children.size() != 2 || !selected.IsExecutable()) {
				throw InternalException("Native CTE reoptimization requires a complete selected sequence");
			}
			if (selected.children[1]->properties.order.keys.empty()) {
				return nullopt;
			}
			cursor.children = selected.children;
		}
		auto &producer = *selected.children[0];
		auto &query = *selected.children[1];
		while (cursor.root < cursor.children.size()) {
			if (cursor.safety.empty()) {
				cursor.safety.emplace_back(*cursor.children[cursor.root], cursor.root == 1
				                                                              ? CTESafetyFrame::Role::QUERY
				                                                              : CTESafetyFrame::Role::PRODUCER);
			}
			if (!CTEReorderSafe(cursor, work)) {
				return nullopt;
			}
			cursor.root++;
		}
		if (cursor.path.empty() && !cursor.columns) {
			cursor.nodes = 0;
			cursor.path.emplace_back(query);
		}
		if (!cursor.path.empty()) {
			auto &op = memo.GetOperatorSnapshot(selected.expression).GetOperator().Cast<LogicalMaterializedCTE>();
			CTEOutputColumns(op.table_index, work, cursor);
		}
		auto physical_child = memo.GetChildGroups(selected.physical_expression)[0];
		if (!cursor.output) {
			auto declared = memo.GetChildGroups(selected.expression)[0];
			cursor.output = Slots(declared, physical_child, work, cursor.walk);
		}
		if (!cursor.remap) {
			cursor.remap = Slots(producer.key->group, physical_child, work, cursor.walk);
			cursor.required = producer.key->required;
			cursor.requested.scope = query.properties.order.scope;
		}
		auto &required = *cursor.required;
		auto &remap = *cursor.remap;
		for (auto &i = cursor.column; i < required.columns.size(); i++) {
			work.Step();
			auto &slot = required.columns[i].slot;
			slot = remap.GetTarget(slot);
		}
		for (auto &i = cursor.distribution; i < required.distribution.keys.size(); i++) {
			work.Step();
			auto &key = required.distribution.keys[i];
			key = remap.GetTarget(key);
		}
		for (auto &i = cursor.partition; i < required.single_value_partitions.size(); i++) {
			work.Step();
			auto &key = required.single_value_partitions[i];
			key = remap.GetTarget(key);
		}
		for (auto &i = cursor.order; i < required.order.keys.size(); i++) {
			work.Step();
			auto &slot = required.order.keys[i].slot;
			slot = remap.GetTarget(slot);
		}
		auto &keys = cursor.requested.keys;
		auto &columns = *cursor.columns;
		while (keys.size() < query.properties.order.keys.size()) {
			work.Step();
			auto key = query.properties.order.keys[keys.size()];
			if (key.slot >= columns.size() || !columns[key.slot].IsValid()) {
				break;
			}
			auto source = columns[key.slot].GetIndex();
			if (source >= cursor.output->GetColumnCount()) {
				throw InternalException("Native CTE order mapping changes producer arity");
			}
			key.slot = cursor.output->GetTarget(source);
			keys.push_back(std::move(key));
		}
		if (keys.empty() || cursor.requested == required.order) {
			return nullopt;
		}
		required.order = std::move(cursor.requested);
		return std::move(required);
	}
};
} // namespace
unique_ptr<InputRefinementTask> RefineProducer(const Memo &memo, NativeStatisticsProvider &statistics) {
	return make_uniq<ProducerRefinement>(memo, statistics);
}
} // namespace cbo
} // namespace duckdb
