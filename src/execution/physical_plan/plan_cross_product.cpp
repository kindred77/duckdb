#include "duckdb/execution/operator/join/physical_cross_product.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"

namespace duckdb {

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalCrossProduct &op) {
	D_ASSERT(op.children.size() == 2);
	auto &left = CreatePlanRecursive(*op.children[0]);
	auto &right = CreatePlanRecursive(*op.children[1]);
	return BuildNativeCrossProduct(*this, op, left, right);
}

PhysicalOperator &BuildNativeCrossProduct(PhysicalPlanGenerator &generator, LogicalCrossProduct &op,
                                          PhysicalOperator &left, PhysicalOperator &right) {
	return generator.Make<PhysicalCrossProduct>(op.types, left, right, op.estimated_cardinality);
}

} // namespace duckdb
