#include "duckdb/execution/operator/projection/physical_unnest.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/planner/operator/logical_unnest.hpp"

namespace duckdb {

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalUnnest &op) {
	D_ASSERT(op.children.size() == 1);
	return BuildNativeUnnest(*this, op, CreatePlanRecursive(*op.children[0]));
}

PhysicalOperator &BuildNativeUnnest(PhysicalPlanGenerator &generator, LogicalUnnest &op, PhysicalOperator &plan) {
	auto &unnest = generator.Make<PhysicalUnnest>(op.types, std::move(op.expressions), op.estimated_cardinality);
	unnest.children.push_back(plan);
	return unnest;
}

} // namespace duckdb
