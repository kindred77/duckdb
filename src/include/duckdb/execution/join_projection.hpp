#pragma once

#include "duckdb/planner/expression.hpp"

namespace duckdb {
class LogicalComparisonJoin;
class LogicalJoin;
class PhysicalOperator;
class PhysicalPlanGenerator;

//! A full-width join may need a projection to restore the selected output layout.
struct PreparedJoinOutput {
	bool active = false;
	vector<LogicalType> types;
	vector<unique_ptr<Expression>> projection;

	static PreparedJoinOutput Prepare(LogicalJoin &join, const vector<LogicalType> &left,
	                                  const vector<LogicalType> &right, bool expand_left, bool expand_right);
	void Begin(LogicalJoin &join);
	PhysicalOperator &Finish(PhysicalPlanGenerator &generator, LogicalJoin &join, PhysicalOperator &result);
};
unique_ptr<Expression> BindBlockwisePredicate(LogicalComparisonJoin &op, idx_t left_width);
} // namespace duckdb
