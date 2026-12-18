#pragma once

#include "duckdb/planner/expression/bound_case_expression.hpp"

namespace duckdb {

// Projection Execute propagates the selection to all conjunction children. Select may narrow it.
inline bool PassesProjectionBatch(const Expression &expr, idx_t child) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_FUNCTION:
	case ExpressionClass::BOUND_CONJUNCTION:
		return true;
	case ExpressionClass::BOUND_CASE: {
		const auto &conditional = expr.Cast<BoundCaseExpression>();
		if (child != 0 || conditional.Operand() || conditional.CaseChecks().empty()) {
			return false;
		}
		// Select can narrow a direct conjunction. These wrappers execute their entire argument first.
		switch (conditional.CaseChecks().front().when_expr->GetExpressionType()) {
		case ExpressionType::OPERATOR_NOT:
		case ExpressionType::OPERATOR_IS_NULL:
		case ExpressionType::OPERATOR_IS_NOT_NULL:
			return true;
		default:
			return false;
		}
	}
	case ExpressionClass::BOUND_OPERATOR:
		switch (expr.GetExpressionType()) {
		case ExpressionType::COMPARE_IN:
		case ExpressionType::COMPARE_NOT_IN:
		case ExpressionType::OPERATOR_NOT:
		case ExpressionType::OPERATOR_IS_NULL:
		case ExpressionType::OPERATOR_IS_NOT_NULL:
			return true;
		case ExpressionType::OPERATOR_COALESCE:
			// Subsequent arguments run on the remaining NULL rows.
			return child == 0;
		default:
			return false;
		}
	default:
		return false;
	}
}

} // namespace duckdb
