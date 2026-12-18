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

template <class REF>
struct StringScanSource {
	optional_ptr<const REF> column;
	idx_t case_conversions;

	idx_t ScanCount() const {
		D_ASSERT(column);
		return case_conversions ? case_conversions : 1;
	}
};

//! Only consecutive simple case conversions can share the source column's width bound.
template <class REF = BoundColumnRefExpression>
inline StringScanSource<REF> GetStringScanSource(const Expression &expression, idx_t parent_conversions) {
	const auto input = GetStringScanArgument(expression);
	if (!input) {
		return {nullptr, 0};
	}
	const auto &properties = expression.Cast<BoundFunctionExpression>().Function().GetProperties();
	const auto conversions =
	    properties.GetBooleanProperty(CASE_CONVERSION_MATERIALIZATION_PROPERTY) ? parent_conversions + 1 : 0;
	if (input->GetExpressionClass() != REF::TYPE) {
		return {nullptr, conversions};
	}
	return {input->Cast<REF>(), conversions};
}

} // namespace duckdb
