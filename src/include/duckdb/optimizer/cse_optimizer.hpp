//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/cse_optimizer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/optimizer/rule.hpp"
#include "duckdb/common/map.hpp"
#include "duckdb/parser/expression_map.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"

namespace duckdb {
class Binder;
class LogicalAggregate;
struct CSEOperatorCounts;

struct CSEPathIndex {
	struct Entry {
		uint32_t parent;
		uint32_t slot;
	};
	//! One entry per node in preorder. Roots are their own parent.
	vector<Entry> entries;

	vector<idx_t> GetPath(idx_t node) const;
};

struct CommonSubExpression {
	//! Preorder node indices. The first occurrence is unconditional.
	vector<uint32_t> occurrences;
	idx_t node_count;
	vector<ColumnBinding> input_bindings;
	//! Indices in visitor order that cannot start an eager slot after an outer occurrence was selected.
	vector<idx_t> conditional_occurrences;
};

struct CommonSubExpressionAnalysis {
	CSEPathIndex paths;
	vector<CommonSubExpression> expressions;
	//! Per-root copy and rewrite work before selected subtrees are replaced by slots.
	vector<idx_t> root_work;
	//! First input slot for each binding, populated only when checking repeated expressions.
	column_binding_map_t<idx_t> input_slots;
	//! Repeated aggregate argument or FILTER path -> first physical slot source.
	map<vector<idx_t>, vector<idx_t>> aggregate_slot_sources;
};

//! The CommonSubExpression optimizer traverses the expressions of a LogicalOperator to look for duplicate expressions
//! if there are any, it pushes a projection under the operator that resolves these expressions
class CommonSubExpressionOptimizer : public LogicalOperatorVisitor {
public:
	explicit CommonSubExpressionOptimizer(Binder &binder) : binder(binder) {
	}

public:
	void VisitOperator(LogicalOperator &op) override;

	//! Conservative root test before binding a projection or aggregate in the Memo.
	static bool MayHaveCommonSubExpressions(const LogicalOperator &op);

	//! Identify grouping keys shared with aggregate inputs, optionally skipping unchanged keys.
	static vector<bool> SharedAggregateGroups(const LogicalAggregate &source, const std::function<void()> &checkpoint,
	                                          optional_ptr<const vector<unique_ptr<Expression>>> prepared = nullptr);

	//! Recover the group expressions visible to ORDER BY after shared inputs have been projected.
	static vector<unique_ptr<Expression>>
	AggregateOrderGroups(const LogicalAggregate &source, const vector<unique_ptr<Expression>> &prepared,
	                     const std::function<bool(unique_ptr<Expression> &)> &simplify,
	                     const std::function<void()> &checkpoint);

	//! Count filters that remain after projecting shared inputs and folding constants.
	static idx_t
	CountSharedConjunctionFilters(const LogicalAggregate &aggregate, const vector<idx_t> &filters,
	                              const reference_map_t<const Expression, unique_ptr<Expression>> &sharing_inputs,
	                              const std::function<bool(unique_ptr<Expression>)> &survives,
	                              optional_idx grouping_set, const std::function<void()> &checkpoint);

	//! Owned operator visibility and input index prefixes for one immutable operator.
	class InputProgress {
		friend class CommonSubExpressionOptimizer;
		idx_t visible = 0;
		idx_t candidates = 0;
		vector<idx_t> scalar_roots;
		shared_ptr<CSEOperatorCounts> counts;
		idx_t next = 0;
		column_binding_map_t<idx_t> slots;
	};

	//! Analyze one operator without borrowing expression references in the result.
	static optional<CommonSubExpressionAnalysis> Analyze(const LogicalOperator &op,
	                                                     const vector<ColumnBinding> &input_bindings,
	                                                     idx_t maximum_depth, const std::function<void()> &checkpoint,
	                                                     optional_ptr<InputProgress> progress = nullptr);

private:
	//! Main method to extract common subexpressions
	void ExtractCommonSubExpressions(LogicalOperator &op);

private:
	Binder &binder;
};
} // namespace duckdb
