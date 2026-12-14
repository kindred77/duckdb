#pragma once

#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

namespace duckdb {

//! A unary scalar function whose work grows with the bytes of its VARCHAR input.
constexpr const char *STRING_SCAN_COST_PROPERTY = "duckdb.cost.string_scan";
//! Ascii input is materialized into an owned VARCHAR result of the same byte length.
constexpr const char *ASCII_STRING_MATERIALIZATION_PROPERTY = "duckdb.cost.ascii_string_materialization";

inline optional_ptr<const BoundColumnRefExpression> GetStringScanInput(const Expression &expression) {
	if (expression.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return nullptr;
	}
	const auto &function = expression.Cast<BoundFunctionExpression>();
	const auto &arguments = function.GetChildren();
	if (arguments.size() != 1 || arguments[0]->GetReturnType().id() != LogicalTypeId::VARCHAR ||
	    arguments[0]->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
	    !function.Function().GetProperties().GetBooleanProperty(STRING_SCAN_COST_PROPERTY)) {
		return nullptr;
	}
	return arguments[0]->Cast<BoundColumnRefExpression>();
}

} // namespace duckdb
