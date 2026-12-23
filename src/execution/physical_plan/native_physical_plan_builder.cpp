#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/operator/helper/physical_secure_view.hpp"
#include "duckdb/execution/operator/set/physical_cte.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/planner/operator/logical_copy_to_file.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_create.hpp"
#include "duckdb/planner/operator/logical_set.hpp"
#include "duckdb/planner/operator/logical_vacuum.hpp"
#include "duckdb/planner/operator/logical_export.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/execution/operator/projection/physical_pivot.hpp"
#include "duckdb/planner/operator/logical_pivot.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"
#include "duckdb/planner/operator/logical_delim_get.hpp"
#include "duckdb/execution/operator/aggregate/physical_limited_distinct.hpp"
#include "duckdb/execution/operator/projection/physical_tableinout_function.hpp"
#include "duckdb/execution/top_key_plan.hpp"
#include "duckdb/execution/top_n_plan.hpp"
#include "duckdb/execution/sample_plan.hpp"
#include "duckdb/execution/native_physical_plan_builder.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/execution/window_plan.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/operator/aggregate/physical_hash_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_perfecthash_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_partitioned_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_ungrouped_aggregate.hpp"
#include "duckdb/execution/operator/helper/physical_streaming_limit.hpp"
#include "duckdb/execution/operator/join/physical_hash_join.hpp"
#include "duckdb/execution/operator/join/physical_positional_join.hpp"
#include "duckdb/execution/operator/scan/physical_positional_scan.hpp"
#include "duckdb/execution/operator/join/physical_iejoin.hpp"
#include "duckdb/execution/operator/join/physical_nested_loop_join.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/planner/operator/list.hpp"

#include <limits>

namespace duckdb {
namespace {
PhysicalOperator &BuildSelectedStreamingLimit(ClientContext &context, PhysicalPlanGenerator &generator,
                                              LogicalLimit &limit, PhysicalOperator &child) {
	PhysicalPlanGenerator::ValidateLimitOffsetOrder(context, limit, child);
	auto &result = generator.Make<PhysicalStreamingLimit>(
	    limit.types, std::move(limit.limit_val), std::move(limit.offset_val), limit.estimated_cardinality, false);
	result.children.emplace_back(child);
	return result;
}

} // namespace

unique_ptr<PhysicalPlan> NativePhysicalPlanBuilder::Finish(PhysicalPlanGenerator &generator, PhysicalOperator &root,
                                                           idx_t cardinality) {
	return FinishNativePlan(generator.context, std::move(generator.physical_plan), root, cardinality);
}

unique_ptr<PhysicalPlan> CBOPlanTranslator::Translate(ClientContext &context, cbo::SealedPhysicalPlan sealed,
                                                      optional_ptr<LogicalDependencyList> dependencies) {
	auto &selected = sealed.plan.root;
	if (&sealed.context != &context || !selected) {
		throw InvalidInputException("Invalid or consumed CBO plan for this context");
	}
	PhysicalPlanGenerator generator(context);
	unique_ptr<PhysicalPlan> result;
	{
		auto timer = QueryProfiler::Get(context).StartTimer<MetricPhysicalPlannerCreatePlan>();
		generator.ArenaRef();
		auto &root = NativePhysicalPlanBuilder::CreateSelectedPlan(generator, *selected);
		result = NativePhysicalPlanBuilder::Finish(generator, root,
		                                           NativeBinding(*selected).local_operator->estimated_cardinality);
	}
	result->Root().Verify();
	if (dependencies) {
		for (const auto &dependency : generator.dependencies.Set()) {
			dependencies->AddDependency(dependency);
		}
	}
	return result;
}

PhysicalOperator &NativePhysicalPlanBuilder::CreateSelectedPlan(PhysicalPlanGenerator &generator,
                                                                cbo::PhysicalExpression &node) {
	generator.context.InterruptCheck();
	auto &physical = CreateSelectedPlanInternal(generator, node);
	if (!node.repeatable) {
		generator.non_repeatable_operators.insert(physical);
	}
	if (node.single_source && physical.GetSources().size() != 1) {
		throw InternalException("Selected native single source proof does not match the constructed graph");
	}
	return physical;
}

PhysicalOperator &NativePhysicalPlanBuilder::CreateSelectedPlanInternal(PhysicalPlanGenerator &generator,
                                                                        cbo::PhysicalExpression &node) {
	auto &binding = NativeBinding(node);
	auto &local = *binding.local_operator;
	auto child = [&](idx_t slot) -> PhysicalOperator & {
		return CreateSelectedPlan(generator, *node.children[slot]);
	};
	if (binding.implementation == NativePhysicalImplementation::PUBLISHED) {
		auto &result = binding.Execution<PublishedExecution>().factory(generator, child(0));
		if (result.GetTypes() != local.types) {
			throw InternalException("Published physical operator changed output layout");
		}
		return result;
	}
	switch (binding.implementation) {
	case NativePhysicalImplementation::WINDOW: {
		const auto &program = binding.Require<NativeWindowRecipe>();
		auto &input = child(0);
		return BuildNativeWindowPlan(generator.context, generator, input, program->Copy(), local.estimated_cardinality);
	}
	case NativePhysicalImplementation::SAMPLE:
	case NativePhysicalImplementation::SAMPLE_SCAN: {
		const auto &program = binding.Require<NativeSampleRecipe>();
		auto &input = child(0);
		return BuildNativeSamplePlan(generator.context, generator, input, program->Copy(), local.estimated_cardinality);
	}
	case NativePhysicalImplementation::TOP_N:
		return binding.Require<NativeTopNRecipe>()->Build(generator.context, generator, local.Cast<LogicalTopN>(),
		                                                  child(0));
	case NativePhysicalImplementation::TOP_KEY_FILTER:
		return binding.Require<NativeTopKeyRecipe>()->Build(generator.context, generator,
		                                                    local.Cast<LogicalTopKeyFilter>(), child(0));
	case NativePhysicalImplementation::TABLE_IN_OUT: {
		auto &get = local.Cast<LogicalGet>();
		auto column_ids = get.GetColumnIds();
		auto &input = child(0);
		auto &finished = PrepareNativePlanRoot(generator.context, *generator.physical_plan, input,
		                                       NativeBinding(*node.children[0]).local_operator->estimated_cardinality);
		return BuildNativeTableInOut(generator.context, generator, get, finished, std::move(column_ids),
		                             binding.Require<NativeTableInOutInputPlan>());
	}
	case NativePhysicalImplementation::STAGED_FILTER:
	case NativePhysicalImplementation::LOOKUP_TABLE_SCAN:
	case NativePhysicalImplementation::STAGED_TABLE_SCAN:
	case NativePhysicalImplementation::TABLE_SCAN: {
		auto &prepared = binding.Execution<ScanExecution>();
		auto &scan = EmitNativeScan(generator, prepared.source.get(), *prepared.scan);
		if (binding.implementation == NativePhysicalImplementation::STAGED_FILTER && local.types.empty()) {
			// Empty native projections are identity, while the selected filter emits no columns.
			scan.types.clear();
		}
		return scan;
	}
	case NativePhysicalImplementation::EXPRESSION_SCAN:
	case NativePhysicalImplementation::COLUMN_DATA_SCAN:
		if (local.type == LogicalOperatorType::LOGICAL_EXPRESSION_GET) {
			return generator.CreatePlan(local.Cast<LogicalExpressionGet>(), child(0),
			                            binding.implementation == NativePhysicalImplementation::COLUMN_DATA_SCAN);
		}
		if (local.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			auto &ref = local.Cast<LogicalCTERef>();
			if (!generator.materialized_ctes.count(ref.cte_index) &&
			    !generator.recursive_cte_tables.count(ref.cte_index)) {
				throw InternalException("Selected native CTE consumer lost its producer");
			}
			return generator.CreatePlan(ref);
		}
		return generator.CreatePlan(local.Cast<LogicalColumnDataGet>());
	case NativePhysicalImplementation::RECURSIVE_UNION_ALL:
	case NativePhysicalImplementation::RECURSIVE_UNION:
		return generator.BuildRecursiveUnion(local.Cast<LogicalRecursiveCTE>(), child);
	case NativePhysicalImplementation::MATERIALIZED_CTE: {
		const auto &program = *binding.Require<NativeCTEParameters>();
		auto &result = BuildNativeMaterializedCTE(generator.context, generator, local.Cast<LogicalMaterializedCTE>(),
		                                          program.producer_types, node.children[0]->subtree_has_side_effects,
		                                          program.execution_policy, child);
		program.ValidateProducer(result.children[0]);
		auto &cte = result.Cast<PhysicalCTE>();
		if (program.direct_grouped_consumers &&
		    (!cte.exchange || cte.cte_scans.size() != program.direct_grouped_consumers)) {
			throw InternalException("Fixed grouped CTE reader count changed during construction");
		}
		cte.direct_grouped_consumers = program.direct_grouped_consumers;
		return result;
	}
	case NativePhysicalImplementation::EXPLAIN: {
		auto &explain = local.Cast<LogicalExplain>();
		return BuildNativeExplain(generator.context, generator, explain, child(0), node.explain_single_plan,
		                          std::move(explain.logical_plan_opt));
	}
	case NativePhysicalImplementation::DELETE_OPERATOR: {
		auto &del = local.Cast<LogicalDelete>();
		generator.dependencies.AddDependency(del.table);
		return del.table.catalog.PlanDelete(generator.context, generator, del, child(0));
	}
	case NativePhysicalImplementation::UPDATE: {
		auto &update = local.Cast<LogicalUpdate>();
		generator.dependencies.AddDependency(update.table);
		return update.table.catalog.PlanUpdate(generator.context, generator, update, child(0));
	}
	case NativePhysicalImplementation::MERGE_INTO:
		return BuildNativeMergeInto(generator.context, generator, local.Cast<LogicalMergeInto>(), child(0));
	case NativePhysicalImplementation::INSERT:
		return BuildNativeInsert(generator.context, generator, local.Cast<LogicalInsert>(), child(0));
	case NativePhysicalImplementation::CREATE_TABLE_AS:
		return BuildNativeCreateTable(generator.context, generator, local.Cast<LogicalCreateTable>(),
		                              [&]() -> PhysicalOperator & { return child(0); });
	case NativePhysicalImplementation::COPY_TO_FILE:
		return generator.CreatePlan(local.Cast<LogicalCopyToFile>(), child(0));
	case NativePhysicalImplementation::SET_VARIABLE:
		return BuildNativeSetVariable(generator, local.Cast<LogicalSet>(), child(0));
	case NativePhysicalImplementation::VACUUM:
		return BuildNativeVacuum(generator, local.Cast<LogicalVacuum>(), child(0));
	case NativePhysicalImplementation::CREATE_TYPE:
		return BuildNativeCreateType(generator, local.Cast<LogicalCreate>(), child(0));
	case NativePhysicalImplementation::EXPORT_DATABASE:
		return BuildNativeExport(generator, local.Cast<LogicalExport>(), child(0));
	case NativePhysicalImplementation::PREPARE: {
		auto &prepare = local.Cast<LogicalPrepare>();
		auto &parameters = prepare.prepared->properties;
		if (parameters.bound_all_parameters && !parameters.always_require_rebind) {
			auto &input = *node.children[0];
			PhysicalPlanGenerator inner(generator.context);
			inner.ArenaRef();
			auto &plan = CreateSelectedPlan(inner, input);
			prepare.prepared->physical_plan =
			    FinishNativePlan(generator.context, std::move(inner.physical_plan), plan,
			                     NativeBinding(input).local_operator->estimated_cardinality);
			prepare.prepared->physical_plan->Root().Verify();
			prepare.prepared->types = prepare.prepared->physical_plan->Root().types;
		}
		return BuildNativePrepare(generator, prepare);
	}
	case NativePhysicalImplementation::DUMMY_SCAN:
		return generator.CreatePlan(local.Cast<LogicalDummyScan>());
	case NativePhysicalImplementation::EMPTY_RESULT:
		return generator.CreatePlan(local.Cast<LogicalEmptyResult>());
	case NativePhysicalImplementation::FILTER:
		return BuildNativeFilter(generator.context, generator, local.Cast<LogicalFilter>(), child(0),
		                         binding.Execution<FilterExecution>().filter);
	case NativePhysicalImplementation::PROJECTION: {
		auto &input = child(0);
		if (*binding.Execution<ProjectionExecution>().omit) {
			return input;
		}
		auto &projection =
		    generator.Make<PhysicalProjection>(local.types, std::move(local.expressions), local.estimated_cardinality);
		projection.children.push_back(input);
		if (binding.Execution<ProjectionExecution>().register_operator) {
			binding.Execution<ProjectionExecution>().register_operator(generator.context, projection);
		}
		return projection;
	}
	case NativePhysicalImplementation::ORDER:
		return BuildNativeOrder(generator, local.Cast<LogicalOrder>(), child(0));
	case NativePhysicalImplementation::SECURE_VIEW: {
		auto &view = local.Cast<LogicalSecureView>();
		return generator.Make<PhysicalSecureView>(child(0), view.view_name, view.pushed_filters,
		                                          view.estimated_cardinality);
	}
	case NativePhysicalImplementation::PIVOT: {
		auto &input = child(0);
		return generator.Make<PhysicalPivot>(std::move(local.types), input,
		                                     std::move(local.Cast<LogicalPivot>().bound_pivot));
	}
	case NativePhysicalImplementation::UNNEST:
		return BuildNativeUnnest(generator, local.Cast<LogicalUnnest>(), child(0));
	case NativePhysicalImplementation::POSITIONAL_SCAN:
	case NativePhysicalImplementation::POSITIONAL_JOIN: {
		auto &left = child(0);
		auto &right = child(1);
		if (binding.implementation == NativePhysicalImplementation::POSITIONAL_SCAN) {
			if (!PhysicalPositionalScan::IsSupportedInput(left) || !PhysicalPositionalScan::IsSupportedInput(right)) {
				throw InternalException("Selected positional scan lost its direct inputs");
			}
			return generator.Make<PhysicalPositionalScan>(local.types, left, right);
		}
		return generator.Make<PhysicalPositionalJoin>(local.types, left, right, local.estimated_cardinality);
	}
	case NativePhysicalImplementation::CROSS_PRODUCT: {
		auto &left = child(0);
		auto &right = child(1);
		return BuildNativeCrossProduct(generator, local.Cast<LogicalCrossProduct>(), left, right);
	}
	case NativePhysicalImplementation::BLOCKWISE_NL_JOIN: {
		auto &left = child(0);
		auto &right = child(1);
		if (local.type == LogicalOperatorType::LOGICAL_ANY_JOIN) {
			auto &join = local.Cast<LogicalAnyJoin>();
			return generator.BuildBlockwiseJoin(join, left, right, std::move(join.condition));
		}
		return generator.BuildBlockwiseJoin(local.Cast<LogicalComparisonJoin>(), left, right);
	}
	case NativePhysicalImplementation::DELIM_SCAN:
		return generator.CreatePlan(local.Cast<LogicalDelimGet>());
	case NativePhysicalImplementation::DELIM_HASH_JOIN: {
		auto &left = child(0);
		auto &right = child(1);
		auto &join = local.Cast<LogicalComparisonJoin>();
		auto &hash = BuildSelectedJoin(generator, join, NativePhysicalImplementation::HASH_JOIN, left, right);
		return BuildDelimJoin(generator.context, generator, join, hash, ++generator.delim_index);
	}
	case NativePhysicalImplementation::ASOF_LOOP_JOIN: {
		auto &left = child(0);
		auto &right = child(1);
		auto &plan = binding.Require<NativeAsOfLoopPlan>();
		return BuildAsOfLoopPlan(generator.context, generator, *plan, local.Cast<LogicalComparisonJoin>(), left, right);
	}
	case NativePhysicalImplementation::ASOF_JOIN: {
		auto &left = child(0);
		auto &right = child(1);
		return generator.BuildSortedAsOfJoin(local.Cast<LogicalComparisonJoin>(), left, right, {}, {});
	}
	case NativePhysicalImplementation::HASH_JOIN:
	case NativePhysicalImplementation::NESTED_LOOP_JOIN: {
		auto &probe = child(0);
		auto &build = child(1);
		auto &join =
		    BuildSelectedJoin(generator, local.Cast<LogicalComparisonJoin>(), binding.implementation, probe, build);
		if (binding.implementation == NativePhysicalImplementation::HASH_JOIN &&
		    binding.Execution<JoinExecution>().register_operator) {
			binding.Execution<JoinExecution>().register_operator(generator.context, join);
		}
		return join;
	}
	case NativePhysicalImplementation::RECURSIVE_KEY_JOIN:
	case NativePhysicalImplementation::IE_JOIN:
	case NativePhysicalImplementation::PIECEWISE_MERGE_JOIN: {
		auto &left = child(0);
		auto &right = child(1);
		return BuildSelectedJoin(generator, local.Cast<LogicalComparisonJoin>(), binding.implementation, left, right);
	}
	case NativePhysicalImplementation::LIMITED_DISTINCT:
	case NativePhysicalImplementation::PARTITIONED_AGGREGATE:
	case NativePhysicalImplementation::PERFECT_HASH_AGGREGATE:
	case NativePhysicalImplementation::HASH_AGGREGATE:
	case NativePhysicalImplementation::UNGROUPED_AGGREGATE: {
		auto &source = child(0);
		reference<PhysicalOperator> input = source;
		auto &prepared = binding.Execution<AggregateExecution>();
		if (!prepared.projection.expressions.empty()) {
			auto &projection = generator.Make<PhysicalProjection>(std::move(prepared.projection.types),
			                                                      std::move(prepared.projection.expressions),
			                                                      source.estimated_cardinality);
			projection.children.push_back(source);
			if (prepared.register_projection) {
				prepared.register_projection(generator.context, projection);
			}
			input = projection;
		}
		auto &aggregate = BuildSelectedAggregate(
		    generator, local.Cast<LogicalAggregate>(), binding.implementation, input.get(),
		    binding.implementation == NativePhysicalImplementation::LIMITED_DISTINCT
		        ? binding.Require<NativeLimitedDistinctPlan>().get()
		        : nullptr,
		    binding.implementation == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE ? std::move(prepared.bits)
		                                                                                   : vector<idx_t>(),
		    std::move(prepared.partition_columns));
		if (prepared.register_operator) {
			prepared.register_operator(generator.context, aggregate);
		}
		return aggregate;
	}
	case NativePhysicalImplementation::UNION_ALL:
	case NativePhysicalImplementation::UNION_DISTINCT:
	case NativePhysicalImplementation::EXCEPT_ALL:
	case NativePhysicalImplementation::EXCEPT_DISTINCT:
	case NativePhysicalImplementation::INTERSECT_ALL:
	case NativePhysicalImplementation::INTERSECT_DISTINCT: {
		ArenaLinkedList<reference<PhysicalOperator>> children(generator.ArenaRef());
		for (idx_t slot = 0; slot < node.children.size(); slot++) {
			children.push_back(child(slot));
		}
		return BuildNativeSetOperation(generator.context, generator, local.Cast<LogicalSetOperation>(), children);
	}
	case NativePhysicalImplementation::STREAMING_LIMIT:
		return BuildSelectedStreamingLimit(generator.context, generator, local.Cast<LogicalLimit>(), child(0));
	default:
		throw InternalException("Native selection changed after physical preflight");
	}
}

PhysicalOperator &NativePhysicalPlanBuilder::BuildSelectedJoin(PhysicalPlanGenerator &generator,
                                                               LogicalComparisonJoin &join,
                                                               NativePhysicalImplementation implementation,
                                                               PhysicalOperator &left, PhysicalOperator &right) {
	if (implementation == NativePhysicalImplementation::RECURSIVE_KEY_JOIN) {
		return BuildNativeRecursiveKeyJoin(generator.context, generator, join, left, right);
	}
	if (implementation == NativePhysicalImplementation::HASH_JOIN) {
		return generator.Make<PhysicalHashJoin>(join, left, right, std::move(join.conditions), join.join_type,
		                                        join.left_projection_map, join.right_projection_map,
		                                        std::move(join.mark_types), join.estimated_cardinality,
		                                        std::move(join.filter_pushdown));
	}
	if (implementation == NativePhysicalImplementation::IE_JOIN) {
		if (!generator.recursive_cte_tables.empty()) {
			throw InternalException("Selected IEJoin cannot run inside a recursive CTE");
		}
		return generator.Make<PhysicalIEJoin>(generator.context, join, left, right, std::move(join.conditions),
		                                      join.join_type, join.estimated_cardinality,
		                                      std::move(join.filter_pushdown));
	}
	if (implementation == NativePhysicalImplementation::PIECEWISE_MERGE_JOIN) {
		return generator.BuildPiecewiseMergeJoin(join, left, right);
	}
	auto pruned = generator.ExtractPrunedJoinProjection(join, left, right, join.join_type != JoinType::MARK, true);
	auto &result = generator.Make<PhysicalNestedLoopJoin>(generator.context, join, left, right,
	                                                      std::move(join.conditions), join.join_type,
	                                                      join.estimated_cardinality, std::move(join.filter_pushdown));
	return generator.RestorePrunedJoinProjection(join, result, std::move(pruned));
}

PhysicalOperator &
NativePhysicalPlanBuilder::BuildSelectedAggregate(PhysicalPlanGenerator &generator, LogicalAggregate &aggregate,
                                                  NativePhysicalImplementation implementation, PhysicalOperator &child,
                                                  optional_ptr<const NativeLimitedDistinctPlan> limited,
                                                  vector<idx_t> required_bits, vector<column_t> partition_columns) {
	const bool ungrouped = implementation == NativePhysicalImplementation::UNGROUPED_AGGREGATE;
	auto &input = child;
	if (implementation == NativePhysicalImplementation::LIMITED_DISTINCT) {
		if (!limited) {
			throw InternalException("Missing frozen native limited distinct plan");
		}
		const auto &program = *limited;

		auto &result = generator.Make<PhysicalLimitedDistinct>(aggregate.types, std::move(aggregate.groups),
		                                                       std::move(aggregate.expressions), program.limit,
		                                                       aggregate.estimated_cardinality);
		result.children.emplace_back(input);
		return result;
	}
	if (ungrouped) {
		auto &result =
		    generator.Make<PhysicalUngroupedAggregate>(aggregate.types, std::move(aggregate.expressions),
		                                               aggregate.estimated_cardinality, aggregate.distinct_validity);
		result.children.emplace_back(input);
		return result;
	}
	if (implementation == NativePhysicalImplementation::PARTITIONED_AGGREGATE) {
		auto &result = generator.Make<PhysicalPartitionedAggregate>(
		    generator.context, aggregate.types, std::move(aggregate.expressions), std::move(aggregate.groups),
		    std::move(partition_columns), aggregate.estimated_cardinality);
		result.children.emplace_back(input);
		return result;
	}
	if (implementation == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE) {
		auto &result = generator.Make<PhysicalPerfectHashAggregate>(
		    generator.context, aggregate.types, std::move(aggregate.expressions), std::move(aggregate.groups),
		    aggregate.group_stats, std::move(required_bits), aggregate.estimated_cardinality);
		result.children.emplace_back(input);
		return result;
	}
	auto &result = generator.Make<PhysicalHashAggregate>(
	    generator.context, aggregate.types, std::move(aggregate.expressions), std::move(aggregate.groups),
	    std::move(aggregate.grouping_sets), std::move(aggregate.grouping_functions), aggregate.estimated_cardinality,
	    TupleDataValidityType::CAN_HAVE_NULL_VALUES, aggregate.distinct_validity);
	result.children.emplace_back(input);
	return result;
}

} // namespace duckdb
