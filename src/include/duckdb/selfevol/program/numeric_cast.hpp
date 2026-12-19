#pragma once
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/selfevol/program/program.hpp"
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
	    (IsRegionInteger(type.id()) || type == LogicalType::HUGEINT) &&
	    (IsRegionInteger(target.id()) || target == LogicalType::HUGEINT)) {
		// Recreate the optimizer's range-proven implementation on a private descriptor.
		auto stats = NumericStats::CreateEmpty(type);
		auto &narrow = GetTypeIdSize(type.InternalType()) < GetTypeIdSize(target.InternalType()) ? type : target;
		NumericStats::SetMin(stats, Value::MinimumValue(narrow).DefaultCastAs(type));
		NumericStats::SetMax(stats, Value::MaximumValue(narrow).DefaultCastAs(type));
		builtin.PropagateStatistics(type, target, stats);
	}
	if (actual.GetCastData() || actual.HasInitLocalState() || !actual.Equals(builtin)) {
		return nullptr;
	}
	return BoundCastExpression::Create(source.Copy(), target, std::move(builtin));
}
} // namespace selfevol
} // namespace duckdb
