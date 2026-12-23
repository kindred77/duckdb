#include "duckdb/optimizer/cbo/operators/physical_blocking.hpp"
#include "duckdb/common/no_destructor.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "binding_validation.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/operator/aggregate/physical_limited_distinct.hpp"
#include "duckdb/execution/operator/aggregate/physical_hash_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_perfecthash_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_partitioned_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_ungrouped_aggregate.hpp"

namespace duckdb {
namespace cbo {
namespace {
template <CostOperation ALGORITHM>
class AggregateEmitter final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &preflight, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		auto &binding = NativeBinding(node);
		if constexpr (ALGORITHM == CostOperation::PARTITIONED_AGGREGATE) {
			if (binding.parameters ||
			    binding.Prepare<AggregateExecution>().partition_columns.size() !=
			        logical.Cast<LogicalAggregate>().groups.size() ||
			    !PhysicalPlanGenerator::CanUsePartitionedAggregate(logical.Cast<LogicalAggregate>())) {
				throw InternalException("Selected native partitioned aggregate has an invalid static layout");
			}

		} else if constexpr (ALGORITHM == CostOperation::PERFECT_HASH_AGGREGATE) {
			auto &context = preflight.context;

			vector<idx_t> bits;
			if (binding.parameters ||
			    !PhysicalPlanGenerator::CanUsePerfectHashAggregate(context, logical.Cast<LogicalAggregate>(), bits)) {
				throw InternalException("Selected native perfect hash aggregate has an invalid static layout");
			}
			binding.Prepare<AggregateExecution>().bits = std::move(bits);

		} else if constexpr (ALGORITHM == CostOperation::LIMITED_DISTINCT) {
			optional_idx distinct_permission;
			auto depth = preflight.ancestors.size();
			if (depth && NativeBinding(preflight.ancestors[depth - 1].physical.get()).implementation ==
			                 NativePhysicalImplementation::PROJECTION) {
				depth--;
			}
			if (depth) {
				const auto &parent = preflight.ancestors[depth - 1];
				if (NativeBinding(parent.physical.get()).implementation ==
				    NativePhysicalImplementation::STREAMING_LIMIT) {
					distinct_permission =
					    NativeLimitedDistinctPlan::GetLimit(parent.logical.get().Cast<LogicalLimit>());
				}
			}

			const auto program = binding.Find<NativeLimitedDistinctPlan>();
			if (!program || !*program) {
				throw InternalException("Missing frozen native limited distinct plan");
			}
			if (!distinct_permission.IsValid() || distinct_permission.GetIndex() > (*program)->limit) {
				throw InternalException("Limited distinct lost its consuming LIMIT permission");
			}
			(*program)->Validate(logical.Cast<LogicalAggregate>());

		} else {
			NativeExecutionMapping::ValidateLocal(preflight, node, logical);
		}
	}

	void Seal(ClientContext &context, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);
		auto &aggregate = binding.local_operator->Cast<LogicalAggregate>();
		const bool ungrouped = ALGORITHM == CostOperation::UNGROUPED_AGGREGATE;

		auto &input = binding.Prepare<AggregateExecution>();
		input.projection = PrepareAggregateProjection(context, aggregate.expressions, aggregate.groups,
		                                              aggregate.grouping_sets, !ungrouped);
		const auto known = node.children.at(0)->known_rows;
		const auto rows = known.IsValid() ? std::optional<double>(known.GetIndex()) : std::nullopt;
		if (!input.projection.expressions.empty() && ALGORITHM != CostOperation::LIMITED_DISTINCT) {
			input.register_projection = cbo::BindProjection(context, input.projection.expressions, rows);
		}
		if (ungrouped) {
			input.register_operator = cbo::BindSummary(context, aggregate.expressions, rows);
		}
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		auto &source = inputs.at(0).get();
		reference<duckdb::PhysicalOperator> input = source;
		auto &prepared = binding.Execution<AggregateExecution>();
		if (!prepared.projection.expressions.empty()) {
			auto &projection = generator.Make<duckdb::PhysicalProjection>(std::move(prepared.projection.types),
			                                                              std::move(prepared.projection.expressions),
			                                                              source.estimated_cardinality);
			projection.children.push_back(source);
			if (prepared.register_projection) {
				prepared.register_projection(context, projection);
			}
			input = projection;
		}

		auto &aggregate = Build(context, generator, binding, prepared, input.get());
		if (prepared.register_operator) {
			prepared.register_operator(context, aggregate);
		}
		return aggregate;
	}

private:
	static duckdb::PhysicalOperator &Build(ClientContext &context, PhysicalPlanGenerator &generator,
	                                       NativePlanBinding &binding, AggregateExecution &prepared,
	                                       duckdb::PhysicalOperator &child) {
		auto &aggregate = binding.local_operator->Cast<LogicalAggregate>();
		constexpr bool ungrouped = ALGORITHM == CostOperation::UNGROUPED_AGGREGATE;
		auto &input = child;
		if constexpr (ALGORITHM == CostOperation::LIMITED_DISTINCT) {
			const auto &program = *binding.Require<NativeLimitedDistinctPlan>();
			auto &result = generator.Make<duckdb::PhysicalLimitedDistinct>(
			    aggregate.types, std::move(aggregate.groups), std::move(aggregate.expressions), program.limit,
			    aggregate.estimated_cardinality);
			result.children.emplace_back(input);
			return result;
		}
		if constexpr (ungrouped) {
			auto &result = generator.Make<duckdb::PhysicalUngroupedAggregate>(
			    aggregate.types, std::move(aggregate.expressions), aggregate.estimated_cardinality,
			    aggregate.distinct_validity);
			result.children.emplace_back(input);
			return result;
		}
		if constexpr (ALGORITHM == CostOperation::PARTITIONED_AGGREGATE) {
			auto &result = generator.Make<duckdb::PhysicalPartitionedAggregate>(
			    context, aggregate.types, std::move(aggregate.expressions), std::move(aggregate.groups),
			    std::move(prepared.partition_columns), aggregate.estimated_cardinality);
			result.children.emplace_back(input);
			return result;
		}
		if constexpr (ALGORITHM == CostOperation::PERFECT_HASH_AGGREGATE) {
			auto &result = generator.Make<duckdb::PhysicalPerfectHashAggregate>(
			    context, aggregate.types, std::move(aggregate.expressions), std::move(aggregate.groups),
			    aggregate.group_stats, std::move(prepared.bits), aggregate.estimated_cardinality);
			result.children.emplace_back(input);
			return result;
		}
		auto &result = generator.Make<duckdb::PhysicalHashAggregate>(
		    context, aggregate.types, std::move(aggregate.expressions), std::move(aggregate.groups),
		    std::move(aggregate.grouping_sets), std::move(aggregate.grouping_functions),
		    aggregate.estimated_cardinality, TupleDataValidityType::CAN_HAVE_NULL_VALUES, aggregate.distinct_validity);
		result.children.emplace_back(input);
		return result;
	}
};
} // namespace
template <CostOperation ALGORITHM>
const ExecutionMapping &AggregateMapping() {
	static const NoDestructor<AggregateEmitter<ALGORITHM>> mapping;
	return *mapping;
}
template const ExecutionMapping &AggregateMapping<CostOperation::LIMITED_DISTINCT>();
template const ExecutionMapping &AggregateMapping<CostOperation::HASH_AGGREGATE>();
template const ExecutionMapping &AggregateMapping<CostOperation::UNGROUPED_AGGREGATE>();
template const ExecutionMapping &AggregateMapping<CostOperation::PARTITIONED_AGGREGATE>();
template const ExecutionMapping &AggregateMapping<CostOperation::PERFECT_HASH_AGGREGATE>();
} // namespace cbo
} // namespace duckdb
