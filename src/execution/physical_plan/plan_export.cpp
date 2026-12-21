#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/operator/persistent/physical_export.hpp"
#include "duckdb/planner/operator/logical_export.hpp"
#include "duckdb/main/config.hpp"

namespace duckdb {

PhysicalOperator &BuildNativeExport(PhysicalPlanGenerator &generator, LogicalExport &op,
                                    optional_ptr<PhysicalOperator> input) {
	auto &export_op = generator.Make<PhysicalExport>(op.types, op.function, std::move(op.copy_info),
	                                                 op.estimated_cardinality, std::move(op.exported_tables));
	if (input) {
		export_op.children.push_back(*input);
	}
	return export_op;
}

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalExport &op) {
	optional_ptr<PhysicalOperator> input;
	if (!op.children.empty()) {
		input = CreatePlanRecursive(*op.children[0]);
	}
	return BuildNativeExport(*this, op, input);
}

} // namespace duckdb
