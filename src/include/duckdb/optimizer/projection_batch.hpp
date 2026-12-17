#pragma once

#include "duckdb/planner/expression.hpp"

namespace duckdb {

// Projection Execute propagates the selection to all conjunction children. Select may narrow it.
inline bool PassesProjectionBatch(const Expression &expr, idx_t child) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_FUNCTION:
	case ExpressionClass::BOUND_CONJUNCTION:
		return true;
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
