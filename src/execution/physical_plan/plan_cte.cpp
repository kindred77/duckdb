#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/execution/operator/scan/physical_column_data_scan.hpp"
#include "duckdb/execution/operator/set/physical_cte.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/native_physical_plan_builder.hpp"
#include "duckdb/parallel/pipeline_broadcast_exchange.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"

namespace duckdb {

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalMaterializedCTE &op) {
	D_ASSERT(op.children.size() == 2);

	auto cte_body_has_side_effects = GetLogicalProperties(*op.children[0]).has_side_effects;
	const auto policy =
	    selected_builder ? selected_builder->cte_parameters.at(op)->execution_policy : CTEExecutionPolicy::ADAPTIVE;
	auto use_exchange = policy == CTEExecutionPolicy::ADAPTIVE && planning_recursive_cte_depth == 0 &&
	                    !GetLogicalProperties(op).has_recursive_cte;
	auto build_child = [&](idx_t slot) -> PhysicalOperator & {
		return CreatePlanRecursive(*op.children[slot]);
	};
	return BuildNativeMaterializedCTE(context, *this, op, op.children[0]->types, cte_body_has_side_effects,
	                                  use_exchange, build_child);
}

PhysicalOperator &BuildNativeMaterializedCTE(ClientContext &context, PhysicalPlanGenerator &generator,
                                             LogicalMaterializedCTE &op, const vector<LogicalType> &producer_types,
                                             bool cte_body_has_side_effects, bool use_exchange,
                                             const std::function<PhysicalOperator &(idx_t)> &child) {
	// Create the working_table that the PhysicalCTE will use for evaluation.
	auto working_table = make_shared_ptr<ColumnDataCollection>(context, producer_types);

	// Add the ColumnDataCollection to the context of this PhysicalPlanGenerator
	generator.recursive_cte_tables[op.table_index] = working_table;
	generator.materialized_ctes[op.table_index] = vector<const_reference<PhysicalOperator>>();

	// Create the plan for the left side. This is the materialization.
	auto &left = child(0);
	const auto cte_body_order = PhysicalPlanGenerator::OrderPreservationRecursive(left);
	const auto preserve_cte_order = PhysicalPlanGenerator::PreserveInsertionOrder(context, left);
	const auto use_batch_index = preserve_cte_order && PhysicalPlanGenerator::UseBatchIndex(context, left);
	const auto source_order = preserve_cte_order ? cte_body_order : OrderPreservationType::NO_ORDER;
	generator.materialized_cte_orders[op.table_index] = source_order;

	shared_ptr<PipelineBroadcastExchange> exchange;
	if (use_exchange) {
		auto completion_mode = cte_body_has_side_effects
		                           ? PipelineBroadcastExchangeCompletionMode::RUN_TO_COMPLETION
		                           : PipelineBroadcastExchangeCompletionMode::STOP_WHEN_UNCONSUMED;
		exchange = make_shared_ptr<PipelineBroadcastExchange>(context, producer_types, completion_mode, source_order,
		                                                      use_batch_index);
		generator.materialized_cte_exchanges[op.table_index] = exchange;
	}

	// Initialize an empty vector to collect the scan operators.
	auto &right = child(1);

	auto &cte =
	    generator.Make<PhysicalCTE>(op.ctename, op.table_index, right.types, left, right, op.estimated_cardinality);
	auto &cast_cte = cte.Cast<PhysicalCTE>();
	cast_cte.working_table = working_table;
	cast_cte.exchange = exchange;
	cast_cte.cte_scans = generator.materialized_ctes[op.table_index];
	cast_cte.cte_body_has_side_effects = cte_body_has_side_effects;
	cast_cte.preserve_order = preserve_cte_order;
	cast_cte.use_batch_index = use_batch_index;
	cast_cte.parallel = !preserve_cte_order || use_batch_index;
	return cte;
}

} // namespace duckdb
