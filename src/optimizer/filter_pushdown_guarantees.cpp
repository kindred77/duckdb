#include "duckdb/optimizer/filter_pushdown.hpp"

#include "duckdb/optimizer/filter_combiner.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/subquery/has_volatile_expressions.hpp"

namespace duckdb {

namespace {

static optional_ptr<const BoundColumnRefExpression> PlainColumn(const Expression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return nullptr;
	}
	auto &column_ref = expr.Cast<BoundColumnRefExpression>();
	if (column_ref.Depth() != 0) {
		return nullptr;
	}
	return &column_ref;
}

static bool IsEquality(const JoinCondition &condition) {
	return condition.IsComparison() && (condition.GetComparisonType() == ExpressionType::COMPARE_EQUAL ||
	                                    condition.GetComparisonType() == ExpressionType::COMPARE_NOT_DISTINCT_FROM);
}

static bool HasBinding(LogicalOperator &op, const ColumnBinding &binding) {
	for (auto &op_binding : op.GetColumnBindings()) {
		if (op_binding == binding) {
			return true;
		}
	}
	return false;
}

//! Adds safe constraints on the whole key; optional scan hints are not constraints
static void AddColumnFilters(const Expression &filter, const BoundColumnRefExpression &column,
                             vector<unique_ptr<Expression>> &result) {
	if (filter.GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
		for (auto &child : filter.Cast<BoundConjunctionExpression>().GetChildren()) {
			AddColumnFilters(*child, column, result);
		}
		return;
	}
	if (FilterCombiner::IsKeyConstraint(filter, {column})) {
		result.push_back(filter.Copy());
	}
}

class GuaranteedFilterSearch {
public:
	explicit GuaranteedFilterSearch(FilterPushdown::InputFilterCallback inputs_p = {}) : inputs(std::move(inputs_p)) {
	}
	//! Adds constraints on `column` that every row of `op` passes
	void Collect(LogicalOperator &op, const BoundColumnRefExpression &column, vector<unique_ptr<Expression>> &result);

	void CollectLocal(const LogicalOperator &op, idx_t child_count,
	                  const FilterPushdown::ChildBindingCallback &has_binding,
	                  const FilterPushdown::ChildFilterCallback &collect, const BoundColumnRefExpression &column,
	                  vector<unique_ptr<Expression>> &result);

private:
	void FollowColumn(idx_t child, const FilterPushdown::ChildFilterCallback &collect,
	                  const BoundColumnRefExpression &source, const BoundColumnRefExpression &target,
	                  vector<unique_ptr<Expression>> &result);
	void CollectJoinFilters(const LogicalComparisonJoin &join, idx_t child_count,
	                        const FilterPushdown::ChildBindingCallback &has_binding,
	                        const FilterPushdown::ChildFilterCallback &collect, const BoundColumnRefExpression &column,
	                        vector<unique_ptr<Expression>> &result);

private:
	//! Limit operator visits per key: equality paths may revisit subtrees. Exhaustion only skips further inference.
	static constexpr idx_t MAX_SEARCH_STEPS = 256;
	idx_t steps = 0;
	FilterPushdown::InputFilterCallback inputs;
};

void GuaranteedFilterSearch::FollowColumn(idx_t child, const FilterPushdown::ChildFilterCallback &collect,
                                          const BoundColumnRefExpression &source,
                                          const BoundColumnRefExpression &target,
                                          vector<unique_ptr<Expression>> &result) {
	if (source.Binding() == target.Binding()) {
		collect(child, target, result);
		return;
	}
	if (source.GetReturnType() != target.GetReturnType()) {
		return;
	}
	vector<unique_ptr<Expression>> source_filters;
	collect(child, source, source_filters);
	for (auto &filter : source_filters) {
		result.push_back(ExpressionIterator::ReplaceExpression(*filter, source, target));
	}
}

void GuaranteedFilterSearch::Collect(LogicalOperator &op, const BoundColumnRefExpression &column,
                                     vector<unique_ptr<Expression>> &result) {
	if (++steps > MAX_SEARCH_STEPS) {
		return;
	}
	if (inputs) {
		vector<unique_ptr<Expression>> supplied;
		if (inputs(op, column, supplied)) {
			for (auto &filter : supplied) {
				D_ASSERT(filter);
				AddColumnFilters(*filter, column, result);
			}
			return;
		}
	}
	CollectLocal(
	    op, op.children.size(),
	    [&](idx_t child, const ColumnBinding &binding) { return HasBinding(*op.children[child], binding); },
	    [&](idx_t child, const BoundColumnRefExpression &key, vector<unique_ptr<Expression>> &filters) {
		    Collect(*op.children[child], key, filters);
	    },
	    column, result);
}

void GuaranteedFilterSearch::CollectLocal(const LogicalOperator &op, idx_t child_count,
                                          const FilterPushdown::ChildBindingCallback &has_binding,
                                          const FilterPushdown::ChildFilterCallback &collect,
                                          const BoundColumnRefExpression &column,
                                          vector<unique_ptr<Expression>> &result) {
	auto &binding = column.Binding();
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_FILTER:
		for (auto &expr : op.expressions) {
			AddColumnFilters(*expr, column, result);
		}
		collect(0, column, result);
		break;
	case LogicalOperatorType::LOGICAL_PROJECTION: {
		auto &projection = op.Cast<LogicalProjection>();
		if (binding.table_index != projection.table_index || binding.column_index.GetIndex() >= op.expressions.size()) {
			break;
		}
		auto source = PlainColumn(*op.expressions[binding.column_index.GetIndex()]);
		if (source) {
			FollowColumn(0, collect, *source, column, result);
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
		// grouping sets add NULL groups that the filters below do not describe
		auto &aggregate = op.Cast<LogicalAggregate>();
		if (binding.table_index != aggregate.group_index || aggregate.grouping_sets.size() > 1 ||
		    binding.column_index.GetIndex() >= aggregate.groups.size()) {
			break;
		}
		auto source = PlainColumn(*aggregate.groups[binding.column_index.GetIndex()]);
		if (source) {
			FollowColumn(0, collect, *source, column, result);
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_GET: {
		auto &get = op.Cast<LogicalGet>();
		if (binding.table_index != get.table_index || child_count != 0) {
			break;
		}
		auto filter = get.table_filters.TryGetFilterByColumnIndex(binding.column_index);
		// an optional filter is a hint the scan may ignore
		if (!filter || ExpressionFilter::IsOptionalFilter(*filter)) {
			break;
		}
		AddColumnFilters(*filter->ToExpression(column), column, result);
		break;
	}
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		CollectJoinFilters(op.Cast<LogicalComparisonJoin>(), child_count, has_binding, collect, column, result);
		break;
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		for (idx_t child = 0; child < child_count; child++) {
			if (has_binding(child, binding)) {
				collect(child, column, result);
				break;
			}
		}
		break;
	case LogicalOperatorType::LOGICAL_ORDER_BY:
	case LogicalOperatorType::LOGICAL_LIMIT:
	case LogicalOperatorType::LOGICAL_TOP_N:
	case LogicalOperatorType::LOGICAL_DISTINCT:
	case LogicalOperatorType::LOGICAL_WINDOW:
		// rows are removed, reordered or kept, the columns of the child pass through under their own bindings
		if (child_count == 1 && has_binding(0, binding)) {
			collect(0, column, result);
		}
		break;
	default:
		// set operations and CTE references end the search
		break;
	}
}

void GuaranteedFilterSearch::CollectJoinFilters(const LogicalComparisonJoin &join, idx_t child_count,
                                                const FilterPushdown::ChildBindingCallback &has_binding,
                                                const FilterPushdown::ChildFilterCallback &collect,
                                                const BoundColumnRefExpression &column,
                                                vector<unique_ptr<Expression>> &result) {
	if (child_count != 2) {
		return;
	}
	auto &binding = column.Binding();
	optional_idx side;
	for (idx_t child_idx = 0; child_idx < 2; child_idx++) {
		if (has_binding(child_idx, binding)) {
			side = child_idx;
			break;
		}
	}
	if (!side.IsValid()) {
		return;
	}
	// The side that an outer join extends with NULLs does not retain its input's guarantees.
	const auto side_idx = side.GetIndex();
	switch (join.join_type) {
	case JoinType::INNER:
		break;
	case JoinType::LEFT:
	case JoinType::SEMI:
	case JoinType::ANTI:
	case JoinType::MARK:
		if (side_idx != 0) {
			return;
		}
		break;
	case JoinType::RIGHT:
		if (side_idx != 1) {
			return;
		}
		break;
	default:
		return;
	}
	collect(side_idx, column, result);
	if (join.join_type != JoinType::INNER) {
		return;
	}
	// INNER join rows also satisfy constraints implied by equalities with the other side.
	const auto other_child = 1 - side_idx;
	vector<unique_ptr<Expression>> other_filters;
	for (auto &condition : join.conditions) {
		if (!IsEquality(condition)) {
			continue;
		}
		auto own = PlainColumn(side_idx == 0 ? condition.GetLHS() : condition.GetRHS());
		auto other = PlainColumn(side_idx == 0 ? condition.GetRHS() : condition.GetLHS());
		if (own && other && own->Binding() == binding && has_binding(other_child, other->Binding())) {
			collect(other_child, *other, other_filters);
		}
	}
	vector<reference<const Expression>> filters;
	for (auto &filter : other_filters) {
		filters.push_back(*filter);
	}
	FilterCombiner::GenerateJoinFilters(
	    join.conditions, filters, side_idx == 0 ? JoinSide::LEFT : JoinSide::RIGHT,
	    [&](unique_ptr<Expression> filter) { AddColumnFilters(*filter, column, result); });
}

} // namespace

void FilterPushdown::CollectGuaranteedFilters(LogicalOperator &op, const BoundColumnRefExpression &column,
                                              vector<unique_ptr<Expression>> &result, InputFilterCallback inputs) {
	GuaranteedFilterSearch search(std::move(inputs));
	search.Collect(op, column, result);
}

void FilterPushdown::CollectGuaranteedFilters(const LogicalOperator &op, idx_t child_count,
                                              const ChildBindingCallback &has_binding,
                                              const ChildFilterCallback &inputs, const BoundColumnRefExpression &column,
                                              vector<unique_ptr<Expression>> &result) {
	GuaranteedFilterSearch search;
	search.CollectLocal(op, child_count, has_binding, inputs, column, result);
}

bool FilterPushdown::IsMarkFilter(const LogicalComparisonJoin &join, const Expression &filter) {
	auto column = PlainColumn(filter);
	return join.join_type == JoinType::MARK && join.children.size() == 2 && column &&
	       column->Binding() == ColumnBinding(join.mark_index, ProjectionIndex(0));
}

vector<unique_ptr<Expression>> FilterPushdown::GenerateJoinFilters(LogicalComparisonJoin &join) {
	D_ASSERT(join.children.size() == 2);
	// the filters on the join keys that every right row passes
	vector<unique_ptr<Expression>> right_filters;
	InputFilterCallback inputs;
	if (input_properties) {
		inputs = [&](LogicalOperator &op, const BoundColumnRefExpression &column,
		             vector<unique_ptr<Expression>> &result) {
			return CollectInputFilters(op, column, result);
		};
	}
	for (auto &condition : join.conditions) {
		if (!IsEquality(condition)) {
			continue;
		}
		auto right_key = PlainColumn(condition.GetRHS());
		if (right_key && HasBinding(*join.children[1], right_key->Binding())) {
			CollectGuaranteedFilters(*join.children[1], *right_key, right_filters, inputs);
		}
	}

	// Inferred pruning must not change which left rows reach volatile expressions.
	if (right_filters.empty() || (!input_is_nonvolatile && InputHasVolatileExpressions(*join.children[0]))) {
		return {};
	}

	// a left row with a match passes what they imply for the left side
	vector<reference<const Expression>> filters;
	for (auto &filter : right_filters) {
		filters.push_back(*filter);
	}
	vector<unique_ptr<Expression>> left_filters;
	FilterCombiner::GenerateJoinFilters(
	    join.conditions, filters, JoinSide::LEFT,
	    [&](unique_ptr<Expression> left_filter) { left_filters.push_back(std::move(left_filter)); });
	FilterCombiner::DeduplicateFilters(left_filters);
	return left_filters;
}

} // namespace duckdb
