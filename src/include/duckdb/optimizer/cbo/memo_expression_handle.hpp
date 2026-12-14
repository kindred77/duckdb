#pragma once

#include "duckdb/optimizer/cbo/memo.hpp"
#include "duckdb/optimizer/cse_optimizer.hpp"

namespace duckdb {

class BoundColumnRefExpression;

//! Borrowed logical operator and opaque child layouts in the snapshot's coordinates.
class MemoExpressionHandle {
public:
	static optional<MemoExpressionHandle> Attach(const Memo &memo, GroupId group, GroupExpressionId expression,
	                                             SearchBudget &budget);
	const LogicalOperator &GetOperator() const;
	const vector<ColumnBinding> &GetOutputBindings() const;
	const vector<vector<ColumnBinding>> &GetChildBindings() const;
	GroupId GetChildGroup(idx_t child) const;
	optional<vector<CommonSubExpression>> AnalyzeCommonSubExpressions() const;
	unique_ptr<Expression> MapChildColumn(idx_t child, const BoundColumnRefExpression &column,
	                                      bool exact_collation = true) const;

private:
	MemoExpressionHandle(const Memo &memo, GroupId group, GroupExpressionId expression, SearchBudget &budget);
	void CheckCurrent() const;

private:
	const Memo &memo;
	GroupId group;
	GroupExpressionId expression;
	SearchBudget &budget;
	GroupPropertyVersion properties;
	vector<ColumnBinding> outputs;
};

} // namespace duckdb
