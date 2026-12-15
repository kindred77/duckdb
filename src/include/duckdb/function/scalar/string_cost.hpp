#pragma once

#include "duckdb/common/types/string_type.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

namespace duckdb {

//! A unary scalar function whose work grows with the bytes of its VARCHAR input.
constexpr const char *STRING_SCAN_COST_PROPERTY = "duckdb.cost.string_scan";
//! The function materializes an owned VARCHAR using native simple case conversion.
constexpr const char *CASE_CONVERSION_MATERIALIZATION_PROPERTY = "duckdb.cost.case_conversion_materialization";

inline idx_t MaxCaseConvertedStringLength(uint32_t input_bytes, bool contains_unicode) {
	// ASCII maps byte-for-byte. The bundled case mappings expand UTF-8 by at most three bytes per two.
	const auto extra_bytes = contains_unicode ? input_bytes / 2 : 0;
	return MinValue(idx_t(input_bytes) + extra_bytes, string_t::MAX_STRING_SIZE);
}

inline optional_ptr<const Expression> GetStringScanArgument(const Expression &expression) {
	if (expression.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return nullptr;
	}
	const auto &function = expression.Cast<BoundFunctionExpression>();
	const auto &arguments = function.GetChildren();
	if (arguments.size() != 1 || arguments[0]->GetReturnType().id() != LogicalTypeId::VARCHAR ||
	    !function.Function().GetProperties().GetBooleanProperty(STRING_SCAN_COST_PROPERTY)) {
		return nullptr;
	}
	return *arguments[0];
}

inline optional_ptr<const BoundColumnRefExpression> GetStringScanInput(const Expression &expression) {
	const auto input = GetStringScanArgument(expression);
	if (!input || input->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return nullptr;
	}
	return input->Cast<BoundColumnRefExpression>();
}

} // namespace duckdb
