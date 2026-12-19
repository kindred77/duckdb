#pragma once
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"

namespace duckdb {
namespace selfevol {

inline unique_ptr<Expression> CanonicalNumericCast(const BoundFunctionExpression &cast, const Expression &source,
                                                   const LogicalType &target) {
	auto &type = source.GetReturnType();
	CastFunctionSet defaults;
	auto request = GetCastFunctionInput::Default();
	auto builtin = defaults.GetCastFunction(type, target, request);
	auto &actual = BoundCastExpression::GetBoundCast(cast);
	if (!actual.Equals(builtin) && actual.HasSameStatisticsCallback(builtin) &&
	    (type == LogicalType::INTEGER || target == LogicalType::INTEGER)) {
		// Recreate the optimizer's range-proven implementation on a private descriptor.
		auto stats = NumericStats::CreateEmpty(type);
		NumericStats::SetMin(stats, Value::INTEGER(INT32_MIN).DefaultCastAs(type));
		NumericStats::SetMax(stats, Value::INTEGER(INT32_MAX).DefaultCastAs(type));
		builtin.PropagateStatistics(type, target, stats);
	}
	if (actual.GetCastData() || actual.HasInitLocalState() || !actual.Equals(builtin)) {
		return nullptr;
	}
	return BoundCastExpression::Create(source.Copy(), target, std::move(builtin));
}
} // namespace selfevol
} // namespace duckdb
