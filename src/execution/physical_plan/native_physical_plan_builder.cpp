#include "duckdb/execution/operator/set/physical_cte.hpp"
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
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"
#include "duckdb/planner/operator/logical_delim_get.hpp"
#include "duckdb/execution/top_key_plan.hpp"
#include "duckdb/execution/top_n_plan.hpp"
#include "duckdb/execution/sample_plan.hpp"
#include "duckdb/execution/native_physical_plan_builder.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/execution/window_plan.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/optimizer/cbo/execution_mapping.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/planner/operator/list.hpp"

#include <limits>

namespace duckdb {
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
	if (auto mapping = node.mapping) {
		cbo::ExecutionMapping::Inputs inputs;
		if (!mapping->CoversInputs()) {
			inputs.reserve(node.children.size());
			for (idx_t slot = 0; slot < node.children.size(); slot++) {
				inputs.emplace_back(child(slot));
			}
		}
		auto &result = mapping->Translate(generator.context, generator, binding, inputs);
		if (result.GetTypes() != local.types) {
			throw InternalException("Mapped physical operator changed output layout");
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
	case NativePhysicalImplementation::ORDER:
		return BuildNativeOrder(generator, local.Cast<LogicalOrder>(), child(0));
	case NativePhysicalImplementation::DELIM_SCAN:
		return generator.CreatePlan(local.Cast<LogicalDelimGet>());
	default:
		throw InternalException("Native selection changed after physical preflight");
	}
}

} // namespace duckdb
