#pragma once

#include "duckdb/optimizer/cbo/memo.hpp"
#include "duckdb/optimizer/cse_optimizer.hpp"

namespace duckdb {

class BoundColumnRefExpression;

//! Borrowed logical operator and opaque child layouts in the snapshot's coordinates.
class MemoExpressionHandle {
public:
	//! Per-application layout validation. The owning job discards it on a revision or scope change.
	class InputProgress {
		friend class MemoExpressionHandle;
		GroupExpressionId expression;
		GroupId group;
		idx_t revision = DConstants::INVALID_INDEX;
		idx_t child = 0;
		idx_t column = 0;
		CommonSubExpressionOptimizer::InputProgress index;
		Memo::SlotMappingProgress walk;
		optional<MemoSlotMapping> mapping;
		shared_ptr<vector<ColumnBinding>> reordered;
	};

	static optional<MemoExpressionHandle> Attach(const Memo &memo, GroupId group, GroupExpressionId expression,
	                                             SearchBudget &budget, optional_ptr<InputProgress> progress = nullptr);
	const LogicalOperator &GetOperator() const;
	const vector<ColumnBinding> &GetOutputBindings() const;
	const vector<vector<ColumnBinding>> &GetChildBindings() const;
	GroupId GetChildGroup(idx_t child) const;
	optional<CommonSubExpressionAnalysis>
	AnalyzeCommonSubExpressions(optional_ptr<InputProgress> progress = nullptr) const;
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
	shared_ptr<const vector<ColumnBinding>> outputs;
};

} // namespace duckdb
