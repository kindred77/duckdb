#pragma once

#include "duckdb/planner/expression.hpp"
#include <functional>

namespace duckdb {

//! Shared evaluation requires matching collations and ordered conjunction children at every level.
struct SharedExpressionEquality {
	optional_ptr<const std::function<void()>> checkpoint;

	bool operator()(const_reference<Expression> lhs, const_reference<Expression> rhs) const;
	//! After general equality, check ordered children and complete types throughout both trees.
	bool MatchesStructure(const Expression &left, const Expression &right) const;
	static void ChargeExpressionTree(const Expression &expr, const std::function<void()> &checkpoint);
};

} // namespace duckdb
