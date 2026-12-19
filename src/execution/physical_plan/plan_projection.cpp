#include "duckdb/execution/projection_plan.hpp"
#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

namespace duckdb {

bool CanOmitNativeProjection(const LogicalProjection &projection, const vector<LogicalType> &input_types) {
	if (projection.expressions.size() != projection.types.size()) {
		return false;
	}
	return CanOmitNativeProjection(projection.types, input_types.size(),
	                               [&](idx_t i) -> optional_ptr<const LogicalType> {
		                               const auto &expression = *projection.expressions[i];
		                               if (expression.GetExpressionType() != ExpressionType::BOUND_REF ||
		                                   expression.Cast<BoundReferenceExpression>().Index() != i) {
			                               return nullptr;
		                               }
		                               return input_types[i];
	                               });
}

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalProjection &op) {
	D_ASSERT(op.children.size() == 1);
	auto &child = CreatePlanRecursive(*op.children[0]);
	if (child.type == PhysicalOperatorType::FILTER) {
		auto fused = selfevol::ProjectionExperiment::TryFuse(context, *this, op, child);
		if (fused) {
			return *fused;
		}
	}
	return BuildNativeProjection(*this, op, child);
}

PhysicalOperator &BuildNativeProjection(PhysicalPlanGenerator &generator, LogicalProjection &op,
                                        PhysicalOperator &plan) {
#ifdef DEBUG
	for (auto &expr : op.expressions) {
		D_ASSERT(!expr->IsWindow());
		D_ASSERT(!expr->IsAggregate());
	}
#endif
	if (CanOmitNativeProjection(op, plan.GetTypes())) {
		return plan;
	}

	auto &proj = generator.Make<PhysicalProjection>(op.types, std::move(op.expressions), op.estimated_cardinality);
	proj.children.push_back(plan);
	return proj;
}

} // namespace duckdb
