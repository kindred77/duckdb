#include "duckdb/execution/write_plan.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/execution/operator/persistent/physical_batch_insert.hpp"
#include "duckdb/execution/operator/persistent/physical_insert.hpp"
#include "duckdb/execution/operator/schema/physical_create_table.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/planner/constraints/bound_check_constraint.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"

namespace duckdb {

PhysicalOperator &DuckCatalog::PlanCreateTableAs(ClientContext &context, PhysicalPlanGenerator &planner,
                                                 LogicalCreateTable &op, PhysicalOperator &plan) {
	return DuckWritePlan::BuildCreateAs(planner, op, plan,
	                                    DuckWritePlan::CreateAs(WriteSource::Inspect(context, plan)));
}
PhysicalOperator &DuckWritePlan::BuildCreateAs(PhysicalPlanGenerator &planner, LogicalCreateTable &op,
                                               PhysicalOperator &plan, InsertMode mode) {
	if (mode == InsertMode::BATCH) {
		auto &insert = planner.Make<PhysicalBatchInsert>(op, op.schema, std::move(op.info), 0U);
		insert.children.push_back(plan);
		return insert;
	}

	auto parallel = mode == InsertMode::PARALLEL;
	auto &insert = planner.Make<PhysicalInsert>(op, op.schema, std::move(op.info), 0U, parallel);
	insert.children.push_back(plan);
	return insert;
}

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalCreateTable &op) {
	if (op.children.empty()) {
		return BuildNativeCreateTable(context, *this, op, {});
	}
	D_ASSERT(op.children.size() == 1);
	return BuildNativeCreateTable(context, *this, op,
	                              [&]() -> PhysicalOperator & { return CreatePlanRecursive(*op.children[0]); });
}

PhysicalOperator &BuildNativeCreateTable(ClientContext &context, PhysicalPlanGenerator &generator,
                                         LogicalCreateTable &op, const std::function<PhysicalOperator &()> &input) {
	if (DuckWritePlan::NeedsInput(context, op) && input) {
		return op.schema.catalog.PlanCreateTableAs(context, generator, op, input());
	}
	return DuckWritePlan::BuildCreate(generator, op);
}
bool DuckWritePlan::NeedsInput(ClientContext &context, const LogicalCreateTable &op) {
	const auto &create_info = op.info->base->Cast<CreateTableInfo>();
	auto &catalog = op.info->schema.catalog;
	// probe the bound schema entry directly: re-resolving by name can hit a sibling schema with the same leaf name
	auto existing_entry = op.info->schema.GetEntry(catalog.GetCatalogTransaction(context), CatalogType::TABLE_ENTRY,
	                                               create_info.GetTableName());
	bool replace = op.info->Base().on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT;
	return !existing_entry || replace;
}
PhysicalOperator &DuckWritePlan::BuildCreate(PhysicalPlanGenerator &generator, LogicalCreateTable &op) {
	return generator.Make<PhysicalCreateTable>(op, op.schema, std::move(op.info), op.estimated_cardinality);
}

} // namespace duckdb
