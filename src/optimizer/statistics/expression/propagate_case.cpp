#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"

namespace duckdb {

unique_ptr<BaseStatistics> StatisticsPropagator::PropagateExpression(BoundCaseExpression &bound_case,
                                                                     unique_ptr<Expression> &expr_ptr) {
	auto frame = CurrentFrame();
	idx_t local_next = 0;
	auto &next = frame ? frame->next : local_next;
	unique_ptr<BaseStatistics> local;
	auto &result_stats = frame ? frame->first : local;
	if (next == 0) {
		if (bound_case.Operand()) {
			PropagateExpression(bound_case.OperandMutable());
		}
		next++;
	}
	if (next == 1) {
		result_stats = PropagateExpression(bound_case.ElseMutable());
		next++;
	}
	for (idx_t i = (next - 2) / 2; i < bound_case.CaseChecksMutable().size(); i++) {
		auto &case_check = bound_case.CaseChecksMutable()[i];
		if (next % 2 == 0) {
			PropagateExpression(case_check.when_expr);
			next++;
		}
		auto then_stats = PropagateExpression(case_check.then_expr);
		next++;
		if (!then_stats) {
			result_stats.reset();
		} else if (result_stats) {
			result_stats->Merge(*then_stats);
			// A local validity proof can let COUNT discard its argument. Keep the merged value bounds.
			if (!optimizer && i == 0 && !bound_case.Operand() && !then_stats->CanHaveNull() &&
			    case_check.when_expr->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
				auto &condition = case_check.when_expr->Cast<BoundConstantExpression>().GetValue();
				if (!condition.IsNull() && BooleanValue::Get(condition) && IsRemovable(*case_check.then_expr)) {
					result_stats->Set(StatsInfo::CANNOT_HAVE_NULL_VALUES);
					break;
				}
			}
		}
	}
	return std::move(result_stats);
}

} // namespace duckdb
