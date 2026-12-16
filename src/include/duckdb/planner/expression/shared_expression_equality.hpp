#pragma once

#include "duckdb/planner/expression.hpp"
#include <functional>

namespace duckdb {

//! Shared evaluation requires matching collations and ordered conjunction children at every level.
struct SharedExpressionEquality {
	optional_ptr<const std::function<void()>> checkpoint;

	bool operator()(const_reference<Expression> lhs, const_reference<Expression> rhs) const;
	static void ChargeExpressionTree(const Expression &expr, const std::function<void()> &checkpoint);
};

} // namespace duckdb
