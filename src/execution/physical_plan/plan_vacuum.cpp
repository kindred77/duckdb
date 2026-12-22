#include "duckdb/execution/operator/helper/physical_vacuum.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/operator/logical_vacuum.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"

namespace duckdb {

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalVacuum &op) {
	optional_ptr<PhysicalOperator> input;
	if (!op.children.empty()) {
		input = CreatePlanRecursive(*op.children[0]);
	}
	return BuildNativeVacuum(*this, op, input);
}

PhysicalOperator &BuildNativeVacuum(PhysicalPlanGenerator &generator, LogicalVacuum &op,
                                    optional_ptr<PhysicalOperator> input) {
	auto &vacuum = generator.Make<PhysicalVacuum>(std::move(op.info), op.table, std::move(op.column_id_map),
	                                              op.estimated_cardinality);
	if (input) {
		vacuum.children.push_back(*input);
	}
	return vacuum;
}

} // namespace duckdb
