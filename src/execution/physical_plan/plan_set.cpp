#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/operator/logical_set.hpp"
#include "duckdb/execution/operator/helper/physical_set.hpp"
#include "duckdb/execution/operator/helper/physical_set_variable.hpp"

namespace duckdb {

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalSet &op) {
	// Set a config setting.
	if (op.children.empty()) {
		return Make<PhysicalSet>(op.name, op.value, op.scope, op.estimated_cardinality);
	}

	// Set a variable.
	return BuildNativeSetVariable(*this, op, CreatePlanRecursive(*op.children[0]));
}

PhysicalOperator &BuildNativeSetVariable(PhysicalPlanGenerator &generator, LogicalSet &op, PhysicalOperator &input) {
	auto &set_variable = generator.Make<PhysicalSetVariable>(op.name, op.estimated_cardinality);
	set_variable.children.push_back(input);
	return set_variable;
}

} // namespace duckdb
