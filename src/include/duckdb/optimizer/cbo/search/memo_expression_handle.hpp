#pragma once

#include "duckdb/optimizer/cbo/search/memo.hpp"
#include "duckdb/optimizer/cse_optimizer.hpp"

namespace duckdb {

class BoundColumnRefExpression;

//! Borrowed logical operator and opaque child layouts in the snapshot's coordinates.
class MemoExpressionHandle {
public:
	//! One immutable binding layout. Preserve duplicate slots for type-sensitive lookups.
	class BindingIndex {
	public:
		optional_idx Find(const vector<ColumnBinding> &bindings, ColumnBinding binding, SearchBudget &budget,
		                  const std::function<bool(idx_t)> &matches = {});

	private:
		idx_t next = 0;
		column_binding_map_t<vector<idx_t>> slots;
	};

	//! Per-application layout validation. The owning job discards it on a revision or scope change.
	class InputProgress {
		friend class MemoExpressionHandle;
		GroupExpressionId expression;
		GroupId group;
		idx_t revision = DConstants::INVALID_INDEX;
		bool entered = false;
		bool child_started = false;
		idx_t child = 0;
		idx_t column = 0;
		CommonSubExpressionOptimizer::InputProgress index;
		Memo::SlotMappingProgress walk;
		optional<MemoOutputLayout> child_layout;
		optional<MemoSlotMapping> output_mapping;
		shared_ptr<vector<ColumnBinding>> reordered;
	};

	//! An optional transformation can decline a merged input with a different collation.
	enum class CollationMismatch : uint8_t { THROW, REJECT };

	static optional<MemoExpressionHandle> Attach(const Memo &memo, GroupId group, GroupExpressionId expression,
	                                             SearchBudget &budget, optional_ptr<InputProgress> progress = nullptr,
	                                             CollationMismatch mismatch = CollationMismatch::THROW);
	const LogicalOperator &GetOperator() const;
	const vector<ColumnBinding> &GetOutputBindings() const;
	const vector<vector<ColumnBinding>> &GetChildBindings() const;
	GroupId GetChildGroup(idx_t child) const;
	optional<CommonSubExpressionAnalysis>
	AnalyzeCommonSubExpressions(optional_ptr<InputProgress> progress = nullptr) const;
	bool HasChildBinding(idx_t child, ColumnBinding binding) const;
	unique_ptr<Expression> MapChildColumn(idx_t child, const BoundColumnRefExpression &column,
	                                      bool exact_collation = true) const;

private:
	MemoExpressionHandle(const Memo &memo, GroupId group, GroupExpressionId expression, SearchBudget &budget);
	void CheckCurrent() const;
	optional_idx FindChildSlot(idx_t child, ColumnBinding binding, optional_ptr<const LogicalType> type,
	                           bool exact_collation) const;

private:
	const Memo &memo;
	GroupId group;
	GroupExpressionId expression;
	SearchBudget &budget;
	GroupPropertyVersion properties;
	mutable vector<BindingIndex> child_indexes;
	shared_ptr<const vector<ColumnBinding>> outputs;
};

} // namespace duckdb
