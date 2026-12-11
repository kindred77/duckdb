#include "duckdb/execution/projection_plan.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

namespace duckdb {

bool CanOmitNativeProjection(const LogicalProjection &projection, const vector<LogicalType> &input_types) {
	if (input_types.size() != projection.types.size() || projection.expressions.size() != projection.types.size()) {
		return false;
	}
	for (idx_t i = 0; i < input_types.size(); i++) {
		const auto &expression = *projection.expressions[i];
		if (expression.GetExpressionType() != ExpressionType::BOUND_REF ||
		    expression.Cast<BoundReferenceExpression>().Index() != i ||
		    !projection.types[i].EqualsIncludingCollation(input_types[i])) {
			return false;
		}
	}
	return true;
}

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalProjection &op) {
	D_ASSERT(op.children.size() == 1);
	auto &plan = CreatePlanRecursive(*op.children[0]);

#ifdef DEBUG
	for (auto &expr : op.expressions) {
		D_ASSERT(!expr->IsWindow());
		D_ASSERT(!expr->IsAggregate());
	}
#endif
	if (CanOmitNativeProjection(op, plan.GetTypes())) {
		return plan;
	}

	auto &proj = Make<PhysicalProjection>(op.types, std::move(op.expressions), op.estimated_cardinality);
	proj.children.push_back(plan);
	return proj;
}

} // namespace duckdb
