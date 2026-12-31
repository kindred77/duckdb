#include "selection_bindings.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/optimizer/cbo/operators/physical_blocking.hpp"
#include "duckdb/common/no_destructor.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "binding_validation.hpp"
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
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
	void Extract(const ExtractedOccurrence &occurrence) const override {
		const auto &recipe = occurrence.recipe;
		auto purpose = occurrence.purpose;
		if (ALGORITHM == CostOperation::HASH_AGGREGATE && purpose == NativeSelectionPurpose::EXECUTION) {
			const auto program = cbo::ReadParameters<NativeAggregateCandidateProgram, false>(recipe.parameters);
			if (program && program->expressions) {
				auto &prepared = NativeBinding(occurrence.node).Prepare<AggregateExecution>();
				prepared.group_validity = program->expressions->GroupValidity();
				prepared.bindings = program->expressions->Bindings();
			}
		}
		if (ALGORITHM == CostOperation::PERFECT_HASH_AGGREGATE && purpose == NativeSelectionPurpose::EXECUTION) {
			NativeBinding(occurrence.node).Prepare<AggregateExecution>().max_sample_runs =
			    recipe.AggregateProgram().max_sample_runs;
		}
		if (ALGORITHM == CostOperation::PARTITIONED_AGGREGATE && purpose == NativeSelectionPurpose::EXECUTION) {
			const auto &columns = recipe.AggregateProgram().partition_columns;
			if (columns.empty()) {
				throw InternalException("Missing frozen partition source columns");
			}
			NativeBinding(occurrence.node).Prepare<AggregateExecution>().partition_columns = columns;
		}
	}
	void Rebind(const ReboundOccurrence &occurrence) const override {
		auto &logical = occurrence.logical;
		auto &recipe = occurrence.recipe;
		auto &replacements = occurrence.replacements;
		auto &budget = occurrence.budget;
		const auto program = cbo::ReadParameters<NativeAggregateCandidateProgram, false>(recipe.parameters);
		if (program && program->expressions) {
			if (logical.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				throw InternalException("Selected aggregate metadata has a different operator layout");
			}
			auto rebind = [&](vector<unique_ptr<Expression>> &target, vector<unique_ptr<Expression>> expressions) {
				if (expressions.size() != target.size()) {
					throw InternalException("Selected aggregate metadata has a different expression count");
				}
				for (idx_t i = 0; i < expressions.size(); i++) {
					budget.RecordMandatoryWork();
					if (!expressions[i]->GetReturnType().EqualsIncludingCollation(target[i]->GetReturnType())) {
						throw InternalException("Selected aggregate metadata changed its return type");
					}
					ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
					    expressions[i], [&](BoundColumnRefExpression &reference, unique_ptr<Expression> &slot) {
						    budget.RecordMandatoryWork();
						    auto found = replacements.find(reference.Binding());
						    if (reference.Depth() || found == replacements.end()) {
							    throw InternalException("Selected aggregate metadata contains a foreign input binding");
						    }
						    slot = reference.WithBinding(found->second);
					    });
				}
				target = std::move(expressions);
			};
			rebind(logical.Cast<LogicalAggregate>().groups, program->expressions->CopyGroups());
			rebind(logical.expressions, program->expressions->Copy());
		}
		if constexpr (ALGORITHM == CostOperation::PERFECT_HASH_AGGREGATE) {
			auto &aggregate = logical.Cast<LogicalAggregate>();
			if (!program || aggregate.groups.size() != program->group_statistics.size()) {
				throw InternalException("Selected perfect hash group statistics mismatch");
			}
			aggregate.group_stats.clear();
			for (auto &stats : program->group_statistics) {
				budget.RecordMandatoryWork();
				aggregate.group_stats.push_back(make_uniq<BaseStatistics>(stats->Copy()));
			}
		}
	}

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
			if (binding.registration && binding.registration->type == PhysicalOperatorType::PROJECTION) {
				binding.registration->bind(context, projection);
			}
			input = projection;
		}

		auto &aggregate = Build(context, generator, binding, prepared, input.get());
		if (binding.registration && binding.registration->type == PhysicalOperatorType::UNGROUPED_AGGREGATE) {
			binding.registration->bind(context, aggregate);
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
			result.Cast<duckdb::PhysicalPerfectHashAggregate>().max_sample_runs = prepared.max_sample_runs;
			result.children.emplace_back(input);
			return result;
		}
		auto &result = generator.Make<duckdb::PhysicalHashAggregate>(
		    context, aggregate.types, std::move(aggregate.expressions), std::move(aggregate.groups),
		    std::move(aggregate.grouping_sets), std::move(aggregate.grouping_functions),
		    aggregate.estimated_cardinality, prepared.group_validity, aggregate.distinct_validity,
		    prepared.bindings.get());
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
