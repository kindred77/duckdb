#include "duckdb/execution/operator/order/physical_order.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/execution/operator/join/physical_join.hpp"

namespace duckdb {

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalOrder &op) {
	D_ASSERT(op.children.size() == 1);

	return BuildNativeOrder(*this, op, CreatePlanRecursive(*op.children[0]));
}

PhysicalOperator &BuildNativeOrder(PhysicalPlanGenerator &generator, LogicalOrder &op, PhysicalOperator &plan) {
	if (op.orders.empty()) {
		return plan;
	}

	auto projection_map = PhysicalJoin::FillProjectionMap(plan, op.projection_map);
	auto &order = generator.Make<PhysicalOrder>(op.types, std::move(op.orders), std::move(projection_map),
	                                            op.estimated_cardinality);
	order.children.push_back(plan);
	return order;
}

} // namespace duckdb
