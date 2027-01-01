#include "duckdb/optimizer/projection_batch.hpp"
#include "conditional_aggregate.hpp"
#include "compression_rules.hpp"
#include "duckdb/function/aggregate/distributive_functions.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/optimizer/expression_heuristics.hpp"
#include "duckdb/optimizer/column_lifetime_analyzer.hpp"
#include "duckdb/optimizer/column_origin.hpp"
#include "duckdb/optimizer/common_aggregate_optimizer.hpp"
#include "duckdb/optimizer/cse_optimizer.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/optimizer/topn_window_elimination.hpp"
#include "duckdb/optimizer/window_fusion.hpp"
#include "duckdb/optimizer/scalar_fn_pushdown.hpp"
#include "duckdb/optimizer/type_pushdown.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/optimizer/row_group_pruner.hpp"
#include "duckdb/optimizer/unnest_rewriter.hpp"
#include "duckdb/optimizer/remove_duplicate_groups.hpp"
#include "duckdb/optimizer/remove_redundant_order_keys.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/optimizer/join_elimination.hpp"
#include "duckdb/optimizer/remove_redundant_distinct.hpp"
#include "duckdb/optimizer/join_simplification.hpp"
#include "duckdb/optimizer/projection_pullup.hpp"
#include "duckdb/optimizer/common_subplan_optimizer.hpp"
#include "duckdb/optimizer/cte_join_filter_pusher.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/optimizer/regex_range_filter.hpp"
#include "duckdb/optimizer/mark_join_simplifier.hpp"
#include "duckdb/optimizer/cbo/xforms/implementation_offers.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_extractor.hpp"
#include "duckdb/optimizer/remove_unused_columns.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/optimizer/filter_statistics.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/optimizer/aggregate_function_rewriter.hpp"
#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/optimizer/partitioned_execution.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_adapter.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_callback.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/constant_or_null_simplification.hpp"
#include "duckdb/optimizer/constant_propagation.hpp"
#include "duckdb/optimizer/remove_redundant_order.hpp"
#include "duckdb/optimizer/aggregate_rewrite_helper.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_plan_cardinality.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/main/settings.hpp"
#include <algorithm>

namespace duckdb {

namespace {
bool ReserveInputPass(SearchBudget &budget, idx_t nodes) {
	if (budget.GetRemainingWork() < nodes) {
		return false;
	}
	for (idx_t i = 0; i < nodes; i++) {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			return false;
		}
	}
	return true;
}

// An independent safe comparison can restrict the pairs before evaluating a throwing key.
JoinSide ThrowingKeySide(const LogicalComparisonJoin &join, SearchBudget &budget) {
	if (join.join_type != JoinType::INNER || join.children.size() != 2) {
		return JoinSide::NONE;
	}
	JoinSide side = JoinSide::NONE;
	for (auto &key : join.conditions) {
		budget.CheckInterrupt();
		if (!key.IsComparison()) {
			return JoinSide::NONE;
		}
		const bool left = key.GetLHS().CanThrow();
		const bool right = key.GetRHS().CanThrow();
		if (left == right) {
			return JoinSide::NONE;
		}
		side = JoinSide::CombineJoinSide(side, left ? JoinSide::LEFT : JoinSide::RIGHT);
		if (side == JoinSide::BOTH) {
			return JoinSide::NONE;
		}
	}
	return side;
}

void ProtectJoinKeys(unique_ptr<LogicalOperator> &filter, SearchBudget &budget) {
	if (filter->type != LogicalOperatorType::LOGICAL_FILTER || filter->children.size() != 1 ||
	    filter->HasProjectionMap() || filter->expressions.empty()) {
		return;
	}
	auto &child = filter->children.front();
	if (child->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		return;
	}
	auto &join = child->Cast<LogicalComparisonJoin>();
	auto side = ThrowingKeySide(join, budget);
	if (side == JoinSide::NONE || join.HasVolatileExpressions() || join.HasSideEffects()) {
		return;
	}
	unordered_set<TableIndex> left, right;
	LogicalJoin::GetTableReferences(*join.children[0], left);
	LogicalJoin::GetTableReferences(*join.children[1], right);
	for (auto &expr : filter->expressions) {
		budget.CheckInterrupt();
		if (ExpressionBarrier::Contains(*expr) || ExpressionBarrier::Required(*expr) ||
		    JoinSide::GetJoinSide(*expr, left, right) != side) {
			return;
		}
	}
	// Keep the whole guard on the input whose keys would otherwise read rejected rows.
	auto &input = join.children[side == JoinSide::LEFT ? 0 : 1];
	auto next = std::move(child);
	child = std::move(input);
	filter->ResolveOperatorTypesFromChildren();
	filter->has_estimated_cardinality = false;
	input = std::move(filter);
	filter = std::move(next);
}

// A proven non-throwing equality key can let an inner join absorb its residual filter.
bool HasCheckedJoinKey(const LogicalComparisonJoin &join, SearchBudget &budget) {
	if (join.join_type != JoinType::INNER || join.conditions.size() != 1 || !join.conditions.front().IsComparison() ||
	    join.conditions.front().GetComparisonType() != ExpressionType::COMPARE_EQUAL || join.children.size() != 2) {
		return false;
	}
	for (auto &child : join.children) {
		reference<const LogicalOperator> input = *child;
		while (input.get().type == LogicalOperatorType::LOGICAL_PROJECTION && input.get().children.size() == 1) {
			budget.CheckInterrupt();
			input = *input.get().children.front();
		}
		if (input.get().type != LogicalOperatorType::LOGICAL_GET) {
			return false;
		}
	}
	auto checked = [](const Expression &key) {
		return key.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
		       key.Cast<BoundFunctionExpression>().Function().HasStatisticsCallback() && key.CanThrow() &&
		       !key.IsVolatile();
	};
	return checked(join.conditions.front().GetLHS()) || checked(join.conditions.front().GetRHS());
}

// A filtered NULL can be the last reference keeping the null-extended side of a join alive.
void FoldFilteredNullInputs(Optimizer &optimizer, LogicalOperator &root, SearchBudget &budget) {
	reference<LogicalOperator> current = root;
	while (current.get().children.size() == 1 &&
	       current.get().type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		budget.RecordMandatoryWork();
		current = *current.get().children.front();
	}
	auto &op = current.get();
	if (op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY || op.expressions.empty() ||
	    op.children.size() != 1) {
		return;
	}
	auto &filter = op.children.front();
	if (filter->type != LogicalOperatorType::LOGICAL_FILTER || filter->expressions.size() != 1 ||
	    filter->children.size() != 1 || filter->HasProjectionMap()) {
		return;
	}
	auto &input = *filter->children.front();
	if (input.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		return;
	}
	auto &original = input.Cast<LogicalComparisonJoin>();
	if (original.join_type != JoinType::LEFT || original.conditions.size() != 1 ||
	    !original.conditions.front().IsComparison() ||
	    original.conditions.front().GetComparisonType() != ExpressionType::COMPARE_EQUAL) {
		return;
	}
	auto &right_key = original.conditions.front().GetRHS();
	if (right_key.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
	    right_key.Cast<BoundColumnRefExpression>().Depth()) {
		return;
	}
	auto binding = right_key.Cast<BoundColumnRefExpression>().Binding();
	auto tests_key = [&](const Expression &expr) {
		if (expr.GetExpressionType() != ExpressionType::OPERATOR_IS_NULL) {
			return false;
		}
		auto &child = *expr.Cast<BoundOperatorExpression>().GetChildren().front();
		return child.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
		       !child.Cast<BoundColumnRefExpression>().Depth() &&
		       child.Cast<BoundColumnRefExpression>().Binding() == binding;
	};
	auto &condition = *filter->expressions.front();
	if (condition.GetExpressionType() == ExpressionType::CONJUNCTION_OR) {
		if (optimizer.OptimizerDisabled(OptimizerType::STATISTICS_PROPAGATION) ||
		    optimizer.OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN)) {
			return;
		}
		for (auto &side : input.children) {
			if (side->type != LogicalOperatorType::LOGICAL_GET || !side->children.empty() || side->HasSideEffects() ||
			    side->HasVolatileExpressions()) {
				return;
			}
		}
		bool null_test = false;
		for (auto &term : condition.Cast<BoundConjunctionExpression>().GetChildren()) {
			budget.RecordMandatoryWork();
			null_test |= tests_key(*term);
		}
		if (!null_test || ExpressionBarrier::Required(condition) || ExpressionBarrier::Contains(condition)) {
			return;
		}
		StatisticsPropagator stats(optimizer, filter, StatisticsPropagationMode::FILTER_SIMPLIFICATION);
		stats.PropagateStatistics(filter);
	}
	if (filter->type != LogicalOperatorType::LOGICAL_FILTER || filter->expressions.size() != 1 ||
	    !tests_key(*filter->expressions.front())) {
		return;
	}
	auto &key = *filter->expressions.front()->Cast<BoundOperatorExpression>().GetChildren().front();
	for (auto &expr : op.expressions) {
		budget.RecordMandatoryWork();
		if (ExpressionBarrier::Required(*expr) || ExpressionBarrier::Contains(*expr)) {
			continue;
		}
		expr = ExpressionIterator::PreorderReplace<BoundColumnRefExpression>(
		    std::move(expr), [&](const BoundColumnRefExpression &ref) -> unique_ptr<Expression> {
			    return ref.Equals(key) ? make_uniq<BoundConstantExpression>(Value(ref.GetReturnType())) : nullptr;
		    });
	}
}

bool PrepareUnmatchedJoinStatistics(LogicalOperator &plan, SearchBudget &budget) {
	reference<LogicalOperator> current = plan;
	while (current.get().children.size() == 1) {
		budget.RecordMandatoryWork();
		current = *current.get().children.front();
	}
	if (current.get().type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		return false;
	}
	auto &join = current.get().Cast<LogicalComparisonJoin>();
	const bool anti = join.join_type == JoinType::ANTI;
	if ((!anti && join.join_type != JoinType::LEFT) || join.children.size() != 2) {
		return false;
	}
	bool null_safe = false;
	bool unmatched = false;
	// A disjoint comparison can promote the preserved side of an anti join before Memo insertion.
	bool needs_bounds = anti;
	for (auto &condition : join.conditions) {
		budget.RecordMandatoryWork();
		if (condition.IsComparison()) {
			null_safe |= condition.GetComparisonType() == ExpressionType::COMPARE_NOT_DISTINCT_FROM;
			if (condition.GetLHS().GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
			    condition.GetRHS().GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				return false;
			}
			continue;
		}
		if (anti) {
			return false;
		}
		auto &expr = condition.GetJoinExpression();
		if (expr.GetExpressionType() == ExpressionType::COMPARE_EQUAL && !expr.CanThrow() && !expr.IsVolatile() &&
		    !expr.HasParameter()) {
			needs_bounds = true;
			continue;
		}
		if (expr.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
		    expr.GetReturnType() != LogicalType::BOOLEAN) {
			return false;
		}
		auto &value = expr.Cast<BoundConstantExpression>().GetValue();
		unmatched |= value.IsNull() || !BooleanValue::Get(value);
	}
	// Set difference can project scan columns before the null-safe anti join.
	auto input = [&](LogicalOperator &child) -> LogicalOperator & {
		reference<LogicalOperator> current = child;
		while (anti && null_safe && current.get().type == LogicalOperatorType::LOGICAL_PROJECTION &&
		       current.get().children.size() == 1) {
			budget.RecordMandatoryWork();
			for (auto &expr : current.get().expressions) {
				budget.CheckInterrupt();
				if (expr->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
				    expr->Cast<BoundColumnRefExpression>().Depth()) {
					return current.get();
				}
			}
			current = *current.get().children[0];
		}
		return current.get();
	};
	auto &right = input(*join.children[1]);
	if (right.type != LogicalOperatorType::LOGICAL_GET || !right.children.empty() || right.HasSideEffects() ||
	    right.HasVolatileExpressions() || right.Cast<LogicalGet>().table_filters.HasFilters()) {
		return false;
	}
	if (unmatched) {
		// Keep the join and its bindings for NULL extension of every preserved row.
		join.children[1] = make_uniq<LogicalEmptyResult>(std::move(join.children[1]));
		join.children[1]->ResolveOperatorTypes();
		return false;
	}
	auto &left = input(*join.children[0]);
	return needs_bounds && left.type == LogicalOperatorType::LOGICAL_GET && left.children.empty();
}

optional_ptr<LogicalOperator> InputBelowFilter(LogicalOperator &op, SearchBudget &budget,
                                               optional_ptr<bool> guarded = nullptr) {
	if (op.type != LogicalOperatorType::LOGICAL_FILTER || op.children.size() != 1) {
		return nullptr;
	}
	reference<LogicalOperator> child = *op.children.front();
	auto check = [&](const vector<unique_ptr<Expression>> &expressions) {
		if (guarded && !*guarded) {
			*guarded = std::any_of(expressions.begin(), expressions.end(),
			                       [](const unique_ptr<Expression> &expr) { return expr->CanThrow(); });
		}
	};
	while (child.get().type == LogicalOperatorType::LOGICAL_PROJECTION && child.get().children.size() == 1) {
		budget.CheckInterrupt();
		check(child.get().expressions);
		child = *child.get().children.front();
	}
	if (child.get().type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		check(child.get().Cast<LogicalAggregate>().groups);
	}
	return child.get();
}

bool CanPruneCountInput(LogicalAggregate &aggregate, SearchBudget &budget) {
	auto &source = *aggregate.children.front();
	if (aggregate.groups.empty()) {
		auto scan = InputBelowFilter(source, budget);
		return scan && scan->type == LogicalOperatorType::LOGICAL_GET && scan->children.empty();
	}
	// Keep an input for partial aggregation to identify the owning join side.
	return source.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
	       source.Cast<LogicalComparisonJoin>().join_type == JoinType::INNER;
}

// Join ordering normally publishes the filtered cardinality before TopN window elimination.
void EstimateWindowFilters(ClientContext &context, LogicalOperator &root, SearchBudget &budget) {
	vector<reference<LogicalOperator>> pending {root};
	RelationStatsExtractor extractor(context);
	while (!pending.empty()) {
		budget.CheckInterrupt();
		auto &op = pending.back().get();
		pending.pop_back();
		for (auto &child : op.children) {
			pending.emplace_back(*child);
		}
		if (op.has_estimated_cardinality || op.expressions.size() != 1) {
			continue;
		}
		auto window = InputBelowFilter(op, budget);
		if (!window || window->type != LogicalOperatorType::LOGICAL_WINDOW || window->children.size() != 1 ||
		    window->expressions.size() != 1 || window->children.front()->type != LogicalOperatorType::LOGICAL_GET ||
		    !window->children.front()->Cast<LogicalGet>().GetTable() ||
		    !window->expressions.front()->Cast<BoundWindowExpression>().Partitions().empty()) {
			continue;
		}
		if (auto stats = extractor.Extract(op)) {
			op.SetEstimatedCardinality(stats->GetCardinalityForPlan());
		}
	}
}

bool IsScalarScanAggregate(const LogicalOperator &root, SearchBudget &budget) {
	reference<const LogicalOperator> current = root;
	bool aggregate = false;
	while (current.get().children.size() == 1) {
		budget.RecordMandatoryWork();
		auto &op = current.get();
		if (!aggregate && op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY &&
		    op.Cast<LogicalAggregate>().groups.empty()) {
			aggregate = true;
		} else if (op.type != LogicalOperatorType::LOGICAL_PROJECTION) {
			return false;
		}
		current = *op.children.front();
	}
	return aggregate && current.get().type == LogicalOperatorType::LOGICAL_GET;
}

bool HasDirectScanFilter(const LogicalOperator &root, SearchBudget &budget) {
	reference<const LogicalOperator> current = root;
	while (current.get().children.size() == 1) {
		budget.RecordMandatoryWork();
		auto &op = current.get();
		if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
			auto &child = *op.children.front();
			return child.type == LogicalOperatorType::LOGICAL_GET && child.children.empty();
		}
		if (op.type != LogicalOperatorType::LOGICAL_PROJECTION &&
		    op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			break;
		}
		current = *op.children.front();
	}
	return false;
}

bool CanPruneReaderFilter(const LogicalOperator &op, Optimizer &optimizer, SearchBudget &budget) {
	if (op.type != LogicalOperatorType::LOGICAL_PROJECTION || op.children.size() != 1) {
		return false;
	}
	const auto &filter = *op.children[0];
	if (filter.type != LogicalOperatorType::LOGICAL_FILTER || filter.children.size() != 1 ||
	    filter.children[0]->type != LogicalOperatorType::LOGICAL_GET || !filter.children[0]->children.empty()) {
		return false;
	}
	const auto &get = filter.children[0]->Cast<LogicalGet>();
	if (!get.function.projection_expression_pushdown ||
	    (!get.function.statistics && !get.function.statistics_extended)) {
		return false;
	}
	for (auto &expr : op.expressions) {
		budget.CheckInterrupt();
		if (expr->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
			continue;
		}
		const auto &children = expr->Cast<BoundFunctionExpression>().GetChildren();
		if (children.size() == 1 && children[0]->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
		    !optimizer.OptimizerDisabled(BoundCastExpression::IsCast(*expr) ? OptimizerType::TYPE_PUSHDOWN
		                                                                    : OptimizerType::SCALAR_FN_PUSHDOWN)) {
			return true;
		}
	}
	return false;
}

void ReorderProjectedInput(ExpressionHeuristics &heuristics, Expression &input) {
	idx_t index = 0;
	ExpressionIterator::EnumerateChildren(input, [&](unique_ptr<Expression> &child) {
		if (PassesProjectionBatch(input, index++)) {
			ReorderProjectedInput(heuristics, *child);
		} else {
			heuristics.VisitExpression(&child);
		}
	});
}

void ReorderInput(ExpressionHeuristics &heuristics, LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		auto &aggregate = op.Cast<LogicalAggregate>();
		if (!aggregate.groups.empty() || aggregate.grouping_sets.size() > 1) {
			for (auto &group : aggregate.groups) {
				ReorderProjectedInput(heuristics, *group);
			}
			for (auto &expr : aggregate.expressions) {
				ExpressionIterator::EnumerateChildren(
				    *expr, [&](unique_ptr<Expression> &child) { ReorderProjectedInput(heuristics, *child); });
			}
			return;
		}
	}
	heuristics.ReorderLocal(op);
}

void PrepareOperatorInputs(Optimizer &optimizer, LogicalOperator &root, SearchBudget &budget, bool prepare_values) {
	const bool prepare_aggregates = !optimizer.OptimizerDisabled(OptimizerType::AGGREGATE_FUNCTION_REWRITER) ||
	                                !optimizer.OptimizerDisabled(OptimizerType::DISTINCT_AGGREGATE_REWRITE);
	const bool reorder = !optimizer.OptimizerDisabled(OptimizerType::REORDER_FILTER) && budget.GetRemainingWork();
	if (!prepare_aggregates && !prepare_values && !reorder) {
		return;
	}
	ExpressionHeuristics heuristics(optimizer);
	vector<pair<reference<LogicalOperator>, idx_t>> pending {{root, 0}};
	idx_t nodes = 0;
	bool changed = false;
	while (!pending.empty()) {
		auto entry = pending.back();
		pending.pop_back();
		budget.RecordMandatoryWork();
		if (entry.second >= 1000 || ++nodes > 100000) {
			throw InvalidInputException("CBO operator input preparation traversal limit exceeded");
		}
		auto &op = entry.first.get();
		if (reorder && ReserveInputPass(budget, 1)) {
			ReorderInput(heuristics, op);
		}
		if (prepare_aggregates && op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			auto &aggregate = op.Cast<LogicalAggregate>();
			changed |= AggregateRewriteHelper::StageVolatileAggregateInputs(optimizer, aggregate);
		} else if (prepare_values && op.type == LogicalOperatorType::LOGICAL_EXPRESSION_GET) {
			auto &values = op.Cast<LogicalExpressionGet>();
			if (values.children.size() == 1 && values.children[0]->type != LogicalOperatorType::LOGICAL_DUMMY_SCAN &&
			    values.IsFoldable() &&
			    PlanReturnsExactlyOneRow(*values.children[0], [&]() { budget.RecordMandatoryWork(); })) {
				// Scalar rewriting can remove a reference to a subquery in an unreachable branch.
				values.children[0] = make_uniq<LogicalDummyScan>(optimizer.binder.GenerateTableIndex());
				changed = true;
			}
		}
		for (auto &child : op.children) {
			pending.emplace_back(*child, entry.second + 1);
		}
	}
	if (changed) {
		root.ResolveOperatorTypes();
	}
}

// A MARK consumer only needs its keys until aggregate reuse introduces a payload reader.
void PreserveAggregateInputs(LogicalOperator &root, RemoveUnusedColumns &unused, SearchBudget &budget) {
	unordered_map<TableIndex, reference<LogicalOperator>> producers;
	vector<reference<LogicalOperator>> pending {root};
	while (!pending.empty()) {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			return;
		}
		auto &op = pending.back().get();
		pending.pop_back();
		for (auto &child : op.children) {
			pending.emplace_back(*child);
		}
		if (op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
			producers.emplace(op.Cast<LogicalMaterializedCTE>().table_index, *op.children[0]);
		}
		if (op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY || op.expressions.empty() ||
		    !op.Cast<LogicalAggregate>().IgnoresDuplicates() || op.children.size() != 1) {
			continue;
		}
		reference<LogicalOperator> input = *op.children[0];
		while (input.get().children.size() == 1) {
			budget.CheckInterrupt();
			input = *input.get().children[0];
		}
		if (input.get().type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
		    input.get().Cast<LogicalComparisonJoin>().join_type != JoinType::MARK) {
			continue;
		}
		reference<LogicalOperator> domain = *input.get().children[1];
		while (domain.get().children.size() == 1) {
			budget.CheckInterrupt();
			domain = *domain.get().children[0];
		}
		if (domain.get().type != LogicalOperatorType::LOGICAL_CTE_REF) {
			continue;
		}
		auto &ref = domain.get().Cast<LogicalCTERef>();
		auto producer = producers.find(ref.cte_index);
		if (producer == producers.end() || ref.correlated_columns || ref.is_recurring) {
			continue;
		}
		for (auto &expr : op.expressions) {
			ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
			    *expr, [&](const BoundColumnRefExpression &column) {
				    auto source = ColumnOriginHelper::GetTableColumnOrigin(*op.children[0], column, true);
				    if (!source) {
					    return;
				    }
				    for (idx_t i = 0; i < ref.chunk_types.size(); i++) {
					    if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
						    return;
					    }
					    auto output = ColumnOriginHelper::GetTableColumnOrigin(producer->second.get(), i, true);
					    if (output && ColumnOriginHelper::SameOrigin(*source, *output)) {
						    unused.PreserveCTEColumn(ref.cte_index, ColumnBinding(ref.table_index, ProjectionIndex(i)));
						    return;
					    }
				    }
			    });
		}
	}
}

} // namespace

unique_ptr<LogicalOperator> NativeRuleAdapter::NormalizeInput(Optimizer &optimizer, unique_ptr<LogicalOperator> plan,
                                                              SearchBudget &budget,
                                                              optional_ptr<unique_ptr<LogicalOperator>> copy_owner) {
	budget.CheckInterrupt();
	if (!plan) {
		throw InternalException("CBO scalar preparation requires a logical plan");
	}
	if (!Settings::Get<EnableOptimizerSetting>(optimizer.context)) {
		return plan;
	}
	if (plan->type == LogicalOperatorType::LOGICAL_LIMIT &&
	    !optimizer.OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN)) {
		auto &limit = plan->Cast<LogicalLimit>();
		if (limit.limit_val.Type() == LimitNodeType::CONSTANT_VALUE && limit.limit_val.GetConstantValue() == 0 &&
		    limit.offset_val.Type() != LimitNodeType::EXPRESSION_VALUE && !plan->CTEContainsDML()) {
			budget.RecordMandatoryWork();
			FilterPushdown pushdown(optimizer);
			plan = pushdown.Rewrite(std::move(plan));
			plan->ResolveOperatorTypes();
			return plan;
		}
	}
	vector<pair<reference<LogicalOperator>, idx_t>> pending;
	pending.emplace_back(*plan, 0);
	idx_t nodes = 0;
	bool prepare_values = false;
	bool has_constant_source = false;
	bool has_mark = false;
	bool has_regex = false;
	bool has_domain_dependency = false;
	bool has_volatile_join_filter = false;
	bool has_guarded_expression = false;
	bool has_pullup_input = false;
	bool has_materialized_cte = false;
	bool has_recursive_cte = false;
	bool has_outer_join = false;
	bool has_anti_join = false;
	bool has_single_join = false;
	bool has_single_filter = false;
	bool guarded_keys = false;
	bool checked_join_filter = false;
	bool has_compound_filter = false;
	bool has_group_only = false;
	bool has_multiple_groups = false;
	reference_set_t<TableCatalogEntry> grouped_inputs;
	bool repeated_group_input = false;
	bool has_correlation_input = false;
	bool has_unnest_input = false;
	bool has_nested_projection = false;
	bool projected_case = false;
	bool has_order_keys = false;
	bool has_limit = false;
	bool needs_output_pruning = false;
	bool has_output_with_effects = false;
	bool has_window_filter = false;
	bool has_unnest_filter = false;
	bool has_reader_pushdown = false;
	const bool preserve_distinct = !optimizer.OptimizerDisabled(OptimizerType::DISTINCT_AGGREGATE_REWRITE);
	bool needs_statistics = false;
	bool count_payload = false;
	vector<reference<LogicalAggregate>> aggregates;
	vector<reference<LogicalSecureView>> views;
	while (!pending.empty()) {
		auto entry = pending.back();
		pending.pop_back();
		budget.RecordMandatoryWork();
		if (entry.second >= 1000 || ++nodes > 100000) {
			throw InvalidInputException("CBO scalar preparation traversal limit exceeded");
		}
		auto &op = entry.first.get();
		has_recursive_cte |= op.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE;
		has_correlation_input |= op.type == LogicalOperatorType::LOGICAL_DELIM_JOIN ||
		                         op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE;
		has_unnest_input |= op.type == LogicalOperatorType::LOGICAL_UNNEST ||
		                    (op.type == LogicalOperatorType::LOGICAL_GET && !op.children.empty());
		has_nested_projection |= entry.second && op.type == LogicalOperatorType::LOGICAL_PROJECTION;
		if (op.type == LogicalOperatorType::LOGICAL_GET &&
		    op.Cast<LogicalGet>().function.projection_expression_pushdown) {
			has_reader_pushdown = true;
		}
		if (!has_volatile_join_filter && op.type == LogicalOperatorType::LOGICAL_FILTER && op.children.size() == 1 &&
		    op.children.front()->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			const auto type = op.children.front()->Cast<LogicalComparisonJoin>().join_type;
			if (type == JoinType::SEMI || type == JoinType::ANTI) {
				for (auto &expr : op.expressions) {
					has_volatile_join_filter |= expr->IsVolatile();
				}
			}
		}
		if (op.type == LogicalOperatorType::LOGICAL_FILTER && !op.expressions.empty()) {
			has_compound_filter |= op.expressions.size() > 1 ||
			                       op.expressions.front()->GetExpressionType() == ExpressionType::CONJUNCTION_OR;
		}
		if (auto input = InputBelowFilter(op, budget, &has_guarded_expression)) {
			if (input->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
				auto &join = input->Cast<LogicalComparisonJoin>();
				guarded_keys |= ThrowingKeySide(join, budget) != JoinSide::NONE;
				checked_join_filter |= HasCheckedJoinKey(join, budget);
				has_single_filter |= join.join_type == JoinType::SINGLE;
			}
			has_window_filter |= input->type == LogicalOperatorType::LOGICAL_WINDOW;
			has_unnest_filter |= input->type == LogicalOperatorType::LOGICAL_UNNEST;
		}
		if (entry.second && !needs_output_pruning && !has_output_with_effects &&
		    (op.type == LogicalOperatorType::LOGICAL_PROJECTION ||
		     op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY ||
		     op.type == LogicalOperatorType::LOGICAL_WINDOW)) {
			has_output_with_effects =
			    std::any_of(op.expressions.begin(), op.expressions.end(), [](const unique_ptr<Expression> &expr) {
				    return RemoveUnusedColumns::HasObservableEffects(*expr);
			    });
		}
		if (entry.second && op.type == LogicalOperatorType::LOGICAL_PROJECTION && op.children.size() == 1) {
			projected_case |= op.expressions.size() == 1 &&
			                  op.expressions.front()->GetExpressionClass() == ExpressionClass::BOUND_CASE;
			const auto input_type = op.children.front()->type;
			needs_output_pruning |=
			    input_type == LogicalOperatorType::LOGICAL_WINDOW || input_type == LogicalOperatorType::LOGICAL_UNNEST;
			// A nested projection can expose more reader columns than its consumers demand.
			if (input_type == LogicalOperatorType::LOGICAL_GET) {
				auto &get = op.children.front()->Cast<LogicalGet>();
				needs_output_pruning |=
				    get.children.empty() && get.function.projection_pushdown && get.GetColumnIds().size() > 1;
			}
			for (auto &expr : op.expressions) {
				if (expr->GetReturnType().id() == LogicalTypeId::STRUCT) {
					needs_output_pruning = true;
					break;
				}
			}
		}
		has_limit |= op.type == LogicalOperatorType::LOGICAL_LIMIT;
		has_order_keys |=
		    op.type == LogicalOperatorType::LOGICAL_ORDER_BY || op.type == LogicalOperatorType::LOGICAL_WINDOW;
		if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			if (!repeated_group_input && !op.Cast<LogicalAggregate>().groups.empty() && op.children.size() == 1) {
				reference<LogicalOperator> input = *op.children.front();
				while (input.get().children.size() == 1 &&
				       (input.get().type == LogicalOperatorType::LOGICAL_FILTER ||
				        input.get().type == LogicalOperatorType::LOGICAL_PROJECTION)) {
					budget.CheckInterrupt();
					input = *input.get().children.front();
				}
				if (input.get().type == LogicalOperatorType::LOGICAL_GET) {
					auto table = input.get().Cast<LogicalGet>().GetTable();
					if (table) {
						repeated_group_input = !grouped_inputs.insert(*table).second;
					}
				}
			}
			has_group_only |= op.expressions.empty();
			has_multiple_groups |= op.Cast<LogicalAggregate>().groups.size() > 1;
			aggregates.emplace_back(op.Cast<LogicalAggregate>());
			// Unused states can change how the remaining aggregates combine their inputs.
			needs_output_pruning |= op.expressions.size() > 1;
			optional_ptr<const BoundColumnRefExpression> count_column;
			bool other_input = false;
			for (auto &expression : op.expressions) {
				auto &aggregate = expression->Cast<BoundAggregateExpression>();
				auto &args = aggregate.GetChildren();
				if (args.size() == 1 && args[0]->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
					const bool count = aggregate.Function().GetName() == CountFun::Name;
					if (count && !aggregate.IsDistinct()) {
						count_column = args[0]->Cast<BoundColumnRefExpression>();
					}
					other_input |= !count;
				}
			}
			if (count_column && other_input && CanPruneCountInput(op.Cast<LogicalAggregate>(), budget)) {
				idx_t references = 0;
				auto check = [&](const BoundColumnRefExpression &column) {
					budget.CheckInterrupt();
					references += column.Binding() == count_column->Binding();
				};
				for (auto &expr : op.expressions) {
					ExpressionIterator::VisitExpression<BoundColumnRefExpression>(*expr, check);
				}
				for (auto &group : op.Cast<LogicalAggregate>().groups) {
					ExpressionIterator::VisitExpression<BoundColumnRefExpression>(*group, check);
				}
				count_payload = references == 1;
			}
		}
		has_regex = has_regex || RegexRangeFilter::HasCandidate(op);
		if (op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
			has_materialized_cte = true;
			auto &cte = op.Cast<LogicalMaterializedCTE>();
			has_domain_dependency |= cte.filter_dependency != nullptr;
			needs_output_pruning |= cte.column_count > 1;
		}
		if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			auto type = op.Cast<LogicalComparisonJoin>().join_type;
			has_single_join |= type == JoinType::SINGLE;
			has_anti_join |= type == JoinType::ANTI;
			has_outer_join |= type == JoinType::LEFT || type == JoinType::RIGHT || type == JoinType::OUTER;
		}
		if (op.type == LogicalOperatorType::LOGICAL_FILTER || op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
		    op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT || op.type == LogicalOperatorType::LOGICAL_ANY_JOIN) {
			for (auto &child : op.children) {
				has_pullup_input |= child->type == LogicalOperatorType::LOGICAL_PROJECTION;
			}
		}
		if (op.type == LogicalOperatorType::LOGICAL_SECURE_VIEW) {
			views.emplace_back(op.Cast<LogicalSecureView>());
		} else if (!needs_statistics && views.empty() && op.type == LogicalOperatorType::LOGICAL_PROJECTION) {
			for (auto &expr : op.expressions) {
				if (!expr->IsVolatile()) {
					continue;
				}
				// Volatile projections can depend on bind data populated by statistics propagation.
				ExpressionIterator::EnumerateExpression(expr, [&](Expression &child) {
					if (child.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
						return;
					}
					auto &fn = child.Cast<BoundFunctionExpression>();
					budget.CheckInterrupt();
					if (fn.Function().GetStability() == FunctionStability::VOLATILE &&
					    fn.Function().HasStatisticsCallback()) {
						needs_statistics = true;
					}
				});
			}
		}
		if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
		    op.Cast<LogicalComparisonJoin>().join_type == JoinType::MARK && op.children.size() == 2 &&
		    op.children[1]->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			has_mark = true;
		}
		if (entry.second && (op.type == LogicalOperatorType::LOGICAL_PROJECTION ||
		                     op.type == LogicalOperatorType::LOGICAL_EXPRESSION_GET)) {
			has_constant_source = true;
		}
		prepare_values =
		    prepare_values || (op.type == LogicalOperatorType::LOGICAL_EXPRESSION_GET && op.children.size() == 1 &&
		                       op.children[0]->type != LogicalOperatorType::LOGICAL_DUMMY_SCAN);
		for (auto &child : op.children) {
			pending.emplace_back(*child, entry.second + 1);
		}
	}
	if (!views.empty()) {
		LogicalSecureView::AnalyzeStatistics(*plan);
	}
	for (auto &entry : views) {
		auto &view = entry.get();
		if (!view.propagate_statistics && !view.has_estimated_cardinality) {
			budget.RecordMandatoryWork();
			view.SetEstimatedCardinality(view.EstimateCardinality(optimizer.context));
		}
	}
	if (has_mark && !optimizer.OptimizerDisabled(OptimizerType::MARK_JOIN_SIMPLIFIER)) {
		// Expose singleton comparisons to scalar folding without converting filtering joins.
		budget.RecordMandatoryWork();
		MarkJoinSimplifier simplifier(optimizer);
		simplifier.OptimizeConstantInput(plan);
		budget.CheckInterrupt();
	}
	const bool rewrite_expressions = !optimizer.OptimizerDisabled(OptimizerType::EXPRESSION_REWRITER);
	if (rewrite_expressions) {
		optimizer.rewriter.VisitOperator(*plan);
	}
	bool has_conditional_aggregate = false;
	bool check_case_updates = false;
	bool share_aggregate_states = false;
	bool simplify_aggregate_filters = false;
	bool distinct_case = false;
	// Scalar simplification can expose a CASE argument or remove redundant ordering.
	for (auto &entry : aggregates) {
		budget.CheckInterrupt();
		auto &op = entry.get();
		bool conditional = false;
		idx_t order_dependent = 0;
		bool filtered = false;
		for (auto &expression : op.expressions) {
			auto &aggregate = expression->Cast<BoundAggregateExpression>();
			if (aggregate.Function().GetOrderDependent() == AggregateOrderDependent::ORDER_DEPENDENT) {
				order_dependent++;
				filtered |= bool(aggregate.GetFilter());
			}
			if (HasCaseArgument(aggregate)) {
				conditional |= !preserve_distinct || !aggregate.IsDistinct();
				distinct_case |= aggregate.IsDistinct();
			}
		}
		has_conditional_aggregate |= conditional;
		check_case_updates |= conditional && order_dependent && !op.groups.empty();
		if (order_dependent > 1 && !optimizer.OptimizerDisabled(OptimizerType::COMMON_AGGREGATE)) {
			share_aggregate_states = true;
			simplify_aggregate_filters |= filtered;
		}
	}
	const auto aggregate_count = aggregates.size();
	aggregates.clear();
	if (has_constant_source && !optimizer.OptimizerDisabled(OptimizerType::CONSTANT_PROPAGATION)) {
		budget.RecordMandatoryWork();
		ConstantPropagation propagation(optimizer.context);
		propagation.Optimize(*plan);
		budget.CheckInterrupt();
	}
	if (rewrite_expressions) {
		ConstantOrNullSimplification simplifier(optimizer.context);
		plan = simplifier.Optimize(std::move(plan));
	}
	// Input rewrites never introduce a writer. Keep the original CTE side-effect boundary throughout.
	const bool read_only_ctes = !(has_materialized_cte || has_recursive_cte) || !plan->CTEContainsDML();
	auto reserve_pass = [&](OptimizerType type) {
		return read_only_ctes && !optimizer.OptimizerDisabled(type) && ReserveInputPass(budget, nodes);
	};
	auto resolve_types = [&] {
		plan->ResolveOperatorTypes();
		budget.CheckInterrupt();
	};
	// The binder's row/domain proof is valid only before Memo copies and rebinds consumers.
	if (has_domain_dependency && !optimizer.OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN) &&
	    !optimizer.OptimizerDisabled(OptimizerType::CTE_FILTER_PUSHER) && read_only_ctes &&
	    ReserveInputPass(budget, 2 * nodes)) {
		plan = FilterPushdown::RewriteAndRestrictCTEs(optimizer, std::move(plan),
		                                              FilterPushdown::ProjectionMode::PRESERVE_COMPUTED_EXPRESSIONS);
		budget.CheckInterrupt();
		has_volatile_join_filter = false;
		CTEJoinFilterPusher pusher(optimizer);
		pusher.Optimize(*plan);
		resolve_types();
	}
	if (has_regex && !optimizer.OptimizerDisabled(OptimizerType::REGEX_RANGE)) {
		budget.RecordMandatoryWork();
		RegexRangeFilter ranges(optimizer.context);
		plan = ranges.Rewrite(std::move(plan));
		budget.CheckInterrupt();
	}
	// Filters can guard throwing projections, grouping keys and lateral UNNEST inputs even without exploration.
	// Volatile predicates also need their evaluation domain fixed before Memo reorders filtering joins.
	if ((!views.empty() || has_volatile_join_filter || has_unnest_filter || has_guarded_expression) &&
	    !optimizer.OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN)) {
		budget.RecordMandatoryWork();
		FilterPushdown pushdown(optimizer, views.empty() ? FilterPushdown::ProjectionMode::PRESERVE_COMPUTED_EXPRESSIONS
		                                                 : FilterPushdown::ProjectionMode::ALLOW_COMPUTED_EXPRESSIONS);
		plan = pushdown.Rewrite(std::move(plan));
	}
	// Table identity is only a cheap prefilter. Protect bindings on matching aggregate paths.
	unordered_set<TableIndex> preserved;
	if (repeated_group_input && !optimizer.OptimizerDisabled(OptimizerType::COMMON_SUBPLAN) && read_only_ctes &&
	    budget.GetRemainingWork() >= nodes) {
		preserved = CommonSubplanOptimizer::SharedAggregateBindings(
		    optimizer.context, plan, [&]() { return budget.TryConsumeWork(SearchWork::GENERATE); });
	}
	if (has_pullup_input && reserve_pass(OptimizerType::PROJECTION_PULLUP)) {
		ProjectionPullup::Optimize(optimizer, plan, ProjectionPullup::Mode::PRESERVE_DOMAIN_INPUTS, &preserved);
		resolve_types();
	}
	if (has_outer_join && reserve_pass(OptimizerType::OUTER_JOIN_SIMPLIFICATION)) {
		if (aggregate_count && !copy_owner && !optimizer.OptimizerDisabled(OptimizerType::CONSTANT_PROPAGATION)) {
			FoldFilteredNullInputs(optimizer, *plan, budget);
		}
		JoinSimplification simplify(optimizer.context, JoinSimplificationPhase::AFTER_FILTER_PUSHDOWN);
		simplify.Optimize(plan);
		if (simplify.ExposedFilterInput() && reserve_pass(OptimizerType::FILTER_PUSHDOWN)) {
			FilterPushdown pushdown(optimizer, FilterPushdown::ProjectionMode::PRESERVE_COMPUTED_EXPRESSIONS);
			plan = pushdown.Rewrite(std::move(plan));
		}
		resolve_types();
	}
	if (has_group_only && reserve_pass(OptimizerType::REDUNDANT_DISTINCT)) {
		RemoveRedundantDistinct distinct;
		distinct.VisitOperator(plan);
		resolve_types();
	}
	const bool eliminate_joins = (has_outer_join || has_single_join) &&
	                             !optimizer.OptimizerDisabled(OptimizerType::JOIN_ELIMINATION) && read_only_ctes;
	if (eliminate_joins && ReserveInputPass(budget, nodes)) {
		// A filter can be the last reader of a scalar subquery. Uniqueness is still checked by join elimination.
		if (has_single_filter && !optimizer.OptimizerDisabled(OptimizerType::STATISTICS_PROPAGATION) &&
		    ReserveInputPass(budget, nodes)) {
			FilterStatisticsOptimizer statistics(optimizer);
			statistics.Optimize(plan);
			budget.CheckInterrupt();
		}
		JoinElimination elimination;
		plan = elimination.Optimize(std::move(plan));
		resolve_types();
	}
	// Keep DISTINCT CASE inputs available for the grouped alternative in Memo.
	if (has_conditional_aggregate && read_only_ctes &&
	    !optimizer.OptimizerDisabled(OptimizerType::CASE_TO_FILTER_AGGREGATE)) {
		const bool reserved = ReserveInputPass(budget, nodes);
		// When skipping the optional pass, account for constant vectors produced at runtime too.
		// Removing a clustered companion can change how a floating sum combines a run.
		if (reserved || check_case_updates) {
			if (!reserved) {
				for (idx_t i = 0; i < nodes; i++) {
					budget.RecordMandatoryWork();
				}
			}
			AggregateFunctionRewriter rewriter(optimizer);
			auto defer =
			    optimizer.OptimizerDisabled(OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN) ? nullptr : DeferJoinAggregate;
			if (!reserved) {
				defer = [](const LogicalAggregate &aggr) {
					return !HasOrderSensitiveClusterUpdate(aggr, false);
				};
			} else if (defer && check_case_updates) {
				defer = [](const LogicalAggregate &aggr) {
					return DeferJoinAggregate(aggr) && !HasOrderSensitiveClusterUpdate(aggr, true);
				};
			}
			rewriter.RewriteCaseToFilter(plan, true, preserve_distinct, defer, true,
			                             [&]() { budget.RecordMandatoryWork(); });
			resolve_types();
		}
	}
	bool removed_keys = false;
	if (has_order_keys && reserve_pass(OptimizerType::REDUNDANT_ORDER_KEYS)) {
		RemoveRedundantOrderKeys keys;
		removed_keys = keys.Optimize(*plan);
		budget.CheckInterrupt();
	}
	if (has_correlation_input && has_unnest_input && reserve_pass(OptimizerType::UNNEST_REWRITER)) {
		UnnestRewriter unnest(optimizer.context);
		plan = unnest.Optimize(std::move(plan));
		resolve_types();
	}
	PrepareOperatorInputs(optimizer, *plan, budget, prepare_values);
	const bool normalize = cbo::PruneInputs(optimizer.context, true);
	if (normalize && !optimizer.OptimizerDisabled(OptimizerType::AGGREGATE_FUNCTION_REWRITER)) {
		budget.RecordMandatoryWork();
		AggregateFunctionRewriter rewriter(optimizer);
		rewriter.Optimize(plan);
	}
	const bool eliminate_window = has_window_filter && reserve_pass(OptimizerType::TOP_N_WINDOW_ELIMINATION);
	const bool fuse_window = has_window_filter && reserve_pass(OptimizerType::WINDOW_FUSION);
	const bool prune_join = eliminate_joins && has_nested_projection;
	// Resolve column demand across consumers before optional search freezes their layouts.
	const bool prune_outputs = needs_output_pruning && read_only_ctes;
	if (!optimizer.OptimizerDisabled(OptimizerType::UNUSED_COLUMNS) &&
	    (prune_outputs || eliminate_window || removed_keys || !views.empty() || cbo::PruneInputs(optimizer.context) ||
	     (prune_join && ReserveInputPass(budget, nodes)) ||
	     (read_only_ctes && has_output_with_effects &&
	      RemoveUnusedColumns::HasUnusedOutputWithEffects(optimizer, plan, [&] { budget.RecordMandatoryWork(); })))) {
		auto prune = [&]() {
			RemoveUnusedColumns unused(
			    optimizer, [&] { budget.RecordMandatoryWork(); }, &preserved);
			if (has_materialized_cte && has_mark && !optimizer.OptimizerDisabled(OptimizerType::AGGREGATE_REUSE) &&
			    !optimizer.OptimizerDisabled(OptimizerType::MARK_JOIN_SIMPLIFIER) &&
			    !optimizer.OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN)) {
				PreserveAggregateInputs(*plan, unused, budget);
			}
			unused.VisitOperator(plan);
		};
		prune();
		// Pruning can drop the last reference to an inner column. Only a removed join exposes more unused keys.
		if (prune_join && ReserveInputPass(budget, nodes)) {
			JoinElimination elimination;
			plan = elimination.Optimize(std::move(plan));
			if (elimination.RemovedJoin()) {
				prune();
			}
		}
		// Pruning alone can change a UNION ALL layout before the prepared input check.
		resolve_types();
	}
	const bool simplify_join = (has_outer_join || has_anti_join) &&
	                           !optimizer.OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN) && read_only_ctes &&
	                           PrepareUnmatchedJoinStatistics(*plan, budget);
	bool derived_projection = false;
	if (has_multiple_groups && plan->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY &&
	    reserve_pass(OptimizerType::DUPLICATE_GROUPS)) {
		RemoveDuplicateGroups groups(optimizer);
		groups.VisitOperator(*plan);
		derived_projection = groups.HasDerivedProjection();
		resolve_types();
	}
	if (eliminate_window && reserve_pass(OptimizerType::JOIN_ORDER)) {
		EstimateWindowFilters(optimizer.context, *plan, budget);
	}
	if (eliminate_window && reserve_pass(OptimizerType::COLUMN_LIFETIME)) {
		ColumnLifetimeAnalyzer lifetime(optimizer, *plan, true);
		lifetime.VisitOperator(*plan);
		resolve_types();
	}
	column_binding_map_t<unique_ptr<BaseStatistics>> window_stats;
	bool prune_payload = false;
	const bool simplify_case = distinct_case && rewrite_expressions && !copy_owner &&
	                           !optimizer.OptimizerDisabled(OptimizerType::STATISTICS_PROPAGATION) &&
	                           IsScalarScanAggregate(*plan, budget) && ReserveInputPass(budget, nodes);
	// A redundant filter can be the last reference to the reader's original column.
	const bool simplify_filter = has_compound_filter && HasDirectScanFilter(*plan, budget);
	const bool propagate = simplify_join || copy_owner || normalize || simplify_filter || needs_statistics ||
	                       simplify_case || !views.empty() || eliminate_window || fuse_window;
	const bool can_propagate = read_only_ctes && !optimizer.OptimizerDisabled(OptimizerType::STATISTICS_PROPAGATION);
	const bool prune_reader = can_propagate && !propagate && has_reader_pushdown &&
	                          CanPruneReaderFilter(*plan, optimizer, budget) && ReserveInputPass(budget, nodes);
	const bool check_keys = can_propagate && !propagate && !prune_reader && checked_join_filter &&
	                        reserve_pass(OptimizerType::FILTER_PUSHDOWN);
	// A non-null count argument can be the last use of a payload column.
	const bool prune_count = can_propagate && !propagate && !prune_reader && !check_keys && count_payload &&
	                         aggregate_count == 1 && reserve_pass(OptimizerType::UNUSED_COLUMNS);
	// Derived keys moved out of the aggregate no longer receive its local expression statistics.
	const bool simplify_filters = check_keys || prune_count ||
	                              ((simplify_aggregate_filters || derived_projection) && !propagate && !prune_reader);
	if (can_propagate && (propagate || prune_reader || simplify_filters)) {
		budget.RecordMandatoryWork();
		// Run the writer callback once on the original bindings, before alternatives enter the Memo.
		auto &root = copy_owner ? *copy_owner : plan;
		if (copy_owner) {
			D_ASSERT(root->type == LogicalOperatorType::LOGICAL_COPY_TO_FILE && root->children.size() == 1 &&
			         !root->children[0]);
			root->children[0] = std::move(plan);
		}
		// Keep join alternatives visible even when a writer also needs the output statistics.
		const auto mode = (simplify_join || simplify_filters) ? StatisticsPropagationMode::FILTER_SIMPLIFICATION
		                                                      : StatisticsPropagationMode::FULL;
		StatisticsPropagator propagator(optimizer, root, mode);
		if (!optimizer.OptimizerDisabled(OptimizerType::COMMON_SUBEXPRESSIONS)) {
			// Preserve shared slots until aggregate ordering has been bound in the Memo.
			propagator.preserve_group_keys = [&](const LogicalAggregate &aggr) {
				for (auto &expr : aggr.expressions) {
					if (expr->Cast<BoundAggregateExpression>().GetOrderBys()) {
						return CommonSubExpressionOptimizer::SharedAggregateGroups(
						    aggr, [&]() { budget.RecordMandatoryWork(); });
					}
				}
				return vector<bool>();
			};
		}
		propagator.PropagateStatistics(root);
		if (copy_owner) {
			plan = std::move(root->children[0]);
		}
		if (projected_case && mode == StatisticsPropagationMode::FULL &&
		    reserve_pass(OptimizerType::COMPRESSED_MATERIALIZATION)) {
			pending.emplace_back(*plan, 0);
			while (!pending.empty()) {
				auto entry = pending.back();
				pending.pop_back();
				budget.RecordMandatoryWork();
				auto &op = entry.first.get();
				FoldProjectedCaseEncoding(optimizer.context, op);
				for (auto &child : op.children) {
					pending.emplace_back(*child, entry.second + 1);
				}
			}
		}
		prune_payload = propagator.HasRemovedExpressions();
		if (simplify_case) {
			// A constant CASE guard can be the last reader of a column shared by DISTINCT branches.
			optimizer.rewriter.VisitOperator(*plan);
			prune_payload = true;
		}
		if (eliminate_window || fuse_window) {
			window_stats = propagator.GetStatisticsMap();
		}
	}
	// Statistics can prove a checked key safe. Recheck before moving its filter.
	if (guarded_keys && read_only_ctes && !optimizer.OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN)) {
		vector<reference<unique_ptr<LogicalOperator>>> inputs {plan};
		while (!inputs.empty()) {
			budget.RecordMandatoryWork();
			auto &input = inputs.back().get();
			inputs.pop_back();
			ProtectJoinKeys(input, budget);
			for (auto &child : input->children) {
				inputs.push_back(child);
			}
		}
	}
	// Sharing equal states after folding can change how order-dependent aggregates combine inputs.
	if (share_aggregate_states && read_only_ctes) {
		CommonAggregateOptimizer common([&] { budget.RecordMandatoryWork(); });
		common.VisitOperator(*plan);
		if (common.WasChanged()) {
			resolve_types();
		}
	}
	budget.CheckInterrupt();
	// Elimination can change bindings across siblings. Finish it before freezing the remaining window limits.
	if (eliminate_window) {
		TopNWindowElimination elimination(optimizer.context, optimizer, &window_stats);
		plan = elimination.Optimize(std::move(plan));
		prune_payload |= elimination.UsedLateMaterialization();
		resolve_types();
	}
	if (fuse_window) {
		WindowFusion fusion(optimizer.context, &window_stats);
		plan = fusion.Optimize(std::move(plan));
		resolve_types();
	}
	if (prune_payload && !optimizer.OptimizerDisabled(OptimizerType::UNUSED_COLUMNS)) {
		ColumnLifetimeAnalyzer::ClearProjectionMaps(*plan);
		RemoveUnusedColumns unused(
		    optimizer, [&] { budget.RecordMandatoryWork(); }, &preserved);
		unused.VisitOperator(plan);
		resolve_types();
	}
	if (!optimizer.OptimizerDisabled(OptimizerType::REDUNDANT_ORDER)) {
		RemoveRedundantOrder remove_redundant_order;
		remove_redundant_order.Optimize(plan);
	}
	budget.CheckInterrupt();
	// Freeze the adjusted offset together with the scan order before either enters the Memo.
	if (has_limit && has_order_keys && reserve_pass(OptimizerType::ROW_GROUP_PRUNER)) {
		RowGroupPruner pruner(optimizer.context);
		plan = pruner.Optimize(std::move(plan));
		budget.CheckInterrupt();
	}
	// Resolve conflicting uses across the whole plan before freezing reader types and bind data.
	if (has_reader_pushdown) {
		if (reserve_pass(OptimizerType::TYPE_PUSHDOWN)) {
			TypePushdown casts(optimizer.context);
			plan = casts.Optimize(std::move(plan));
			budget.CheckInterrupt();
		}
		if (reserve_pass(OptimizerType::SCALAR_FN_PUSHDOWN)) {
			ScalarFnPushdown functions(optimizer.context);
			plan = functions.Optimize(std::move(plan), true);
			budget.CheckInterrupt();
		}
	}
	return plan;
}

bool MemoPattern::IsFullySpecified() const {
	vector<reference<const MemoPattern>> pending {*this};
	while (!pending.empty()) {
		auto &current = pending.back().get();
		pending.pop_back();
		if (current.group_leaf || current.shared_aggregate || current.projection_target || current.aggregate_input ||
		    current.column_lifetime || current.filter_local) {
			return false;
		}
		for (auto &child : current.children) {
			pending.push_back(child);
		}
	}
	return true;
}

bool MemoPattern::MatchesSharedJoin(const LogicalOperator &op, idx_t child_count) {
	if (child_count != 2) {
		return false;
	}
	if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		const auto &join = op.Cast<LogicalComparisonJoin>();
		if (!join.duplicate_eliminated_columns.empty() || !join.mark_types.empty()) {
			return false;
		}
		if (join.join_type == JoinType::MARK) {
			// Sharing preserves the entire predicate, including every key of a row comparison.
			return join.mark_index.IsValid() && !join.delim_flipped && !join.conditions.empty();
		}
	} else if (op.type != LogicalOperatorType::LOGICAL_ANY_JOIN) {
		return op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
	}
	switch (op.Cast<LogicalJoin>().join_type) {
	case JoinType::INNER:
	case JoinType::LEFT:
	case JoinType::RIGHT:
	case JoinType::OUTER:
	case JoinType::SEMI:
	case JoinType::ANTI:
		return true;
	default:
		return false;
	}
}

bool MemoPattern::MatchesSharedRoot(const Memo &memo, GroupExpressionId expression) {
	const auto &op = memo.GetOperatorSnapshot(expression).GetOperator();
	const auto &inputs = memo.GetChildGroups(expression);
	if (MatchesSetOperation(op.type, inputs.size())) {
		const auto &set = op.Cast<LogicalSetOperation>();
		return set.setop_all && !set.correlated_column_count;
	}
	if (!MatchesSharedJoin(op, inputs.size())) {
		return false;
	}
	for (auto input : inputs) {
		if (!memo.IsOriginalSharingInput(input)) {
			return false;
		}
	}
	return true;
}

bool MemoPattern::MatchesRootSource(const Memo &memo, GroupExpressionId expression) const {
	// Both restricted patterns start at an original root. Only descendants may reuse a generated scan.
	if (input_origin != InputOrigin::ANY && memo.GetExpressionOrigin(expression)) {
		return false;
	}
	// An auxiliary scan is covered only by its complete certified root. Bind that group as a unit.
	if (!group_leaf && memo.GetAuxiliarySource(expression).IsValid()) {
		return false;
	}
	return !shared_aggregate || MatchesSharedRoot(memo, expression);
}

bool MemoPattern::CanMatchRoot(const Memo &memo, GroupExpressionId expression) const {
	return MatchesRootSource(memo, expression) &&
	       (shared_aggregate || CanMatchRoot(memo.GetOperatorSnapshot(expression).GetOperator().type,
	                                         memo.GetChildGroups(expression).size()));
}

bool MemoPattern::CanMatchRoot(LogicalOperatorType operator_type, idx_t child_count) const {
	if (group_leaf) {
		return true;
	}
	if (aggregate_input) {
		return true;
	}
	if (shared_aggregate) {
		return MatchesSetOperation(operator_type, child_count) ||
		       (child_count == 2 && (operator_type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT ||
		                             operator_type == LogicalOperatorType::LOGICAL_ANY_JOIN ||
		                             operator_type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN));
	}
	if (join_region) {
		if (allow_filters && operator_type == LogicalOperatorType::LOGICAL_FILTER) {
			return child_count == 1;
		}
		return (operator_type == LogicalOperatorType::LOGICAL_GET && allow_scan && !child_count) ||
		       (operator_type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN && child_count == 2);
	}
	if (fixed_key) {
		return (operator_type == LogicalOperatorType::LOGICAL_DUMMY_SCAN && !child_count) ||
		       (child_count == 1 && (operator_type == LogicalOperatorType::LOGICAL_PROJECTION ||
		                             operator_type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY ||
		                             operator_type == LogicalOperatorType::LOGICAL_EXPRESSION_GET));
	}
	if (empty_input) {
		if (operator_type == LogicalOperatorType::LOGICAL_EMPTY_RESULT) {
			return !child_count;
		}
		return child_count == 1 && (operator_type == LogicalOperatorType::LOGICAL_PROJECTION ||
		                            operator_type == LogicalOperatorType::LOGICAL_FILTER ||
		                            operator_type == LogicalOperatorType::LOGICAL_LIMIT ||
		                            operator_type == LogicalOperatorType::LOGICAL_ORDER_BY ||
		                            operator_type == LogicalOperatorType::LOGICAL_TOP_N);
	}
	if (partition_input) {
		return PartitionedExecution::CanTraceInput(operator_type, child_count);
	}
	if (delim_region && operator_type == LogicalOperatorType::LOGICAL_DELIM_GET) {
		return !child_count;
	}
	if (filter_region || column_lifetime || filter_local || delim_region) {
		switch (operator_type) {
		case LogicalOperatorType::LOGICAL_GET:
		case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
			return !child_count;
		case LogicalOperatorType::LOGICAL_PROJECTION:
		case LogicalOperatorType::LOGICAL_FILTER:
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
			return child_count == 1;
		case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		case LogicalOperatorType::LOGICAL_EXCEPT:
		case LogicalOperatorType::LOGICAL_INTERSECT:
			return child_count == 2;
		case LogicalOperatorType::LOGICAL_UNION:
			return child_count >= 2;
		default:
			return false;
		}
	}
	if (projection_target) {
		return child_count == 1 && (operator_type == LogicalOperatorType::LOGICAL_PROJECTION ||
		                            (allow_filters && operator_type == LogicalOperatorType::LOGICAL_FILTER) ||
		                            operator_type == *projection_target);
	}
	if (projected_join && (operator_type == LogicalOperatorType::LOGICAL_PROJECTION ||
	                       (allow_filters && operator_type == LogicalOperatorType::LOGICAL_FILTER))) {
		return child_count == 1;
	}
	if (operator_type != type) {
		return false;
	}
	if (repetition) {
		return child_count >= repetition->minimum_arity &&
		       (!repetition->maximum_arity.IsValid() || child_count <= repetition->maximum_arity.GetIndex());
	}
	return child_count == children.size();
}

bool MemoPattern::MatchesSetOperation(LogicalOperatorType type, idx_t child_count) {
	if (type == LogicalOperatorType::LOGICAL_UNION) {
		return child_count >= 2;
	}
	return child_count == 2 &&
	       (type == LogicalOperatorType::LOGICAL_EXCEPT || type == LogicalOperatorType::LOGICAL_INTERSECT);
}

MemoPattern MemoPattern::CreateSharedAggregatePattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.shared_aggregate = true;
	return result;
}

MemoPattern MemoPattern::CreateJoinRegionPattern(bool filters) {
	MemoPattern result;
	result.group_leaf = false;
	result.join_region = true;
	result.allow_filters = filters;
	result.type = LogicalOperatorType::LOGICAL_COMPARISON_JOIN;
	return result;
}

MemoPattern MemoPattern::CreateGroupPattern() {
	return MemoPattern();
}

MemoPattern MemoPattern::CreateProjectedJoinPattern(vector<MemoPattern> children, bool filters) {
	auto result = CreateOperatorPattern(LogicalOperatorType::LOGICAL_COMPARISON_JOIN, std::move(children));
	result.projected_join = true;
	result.allow_filters = filters;
	result.opaque_inputs = false;
	return result;
}

MemoPattern MemoPattern::CreateProjectionOrderPattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.projection_target = LogicalOperatorType::LOGICAL_ORDER_BY;
	return result;
}

MemoPattern MemoPattern::CreateFilterRegionPattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.filter_region = true;
	return result;
}

MemoPattern MemoPattern::CreateDelimRegionPattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.delim_region = true;
	return result;
}

MemoPattern MemoPattern::CreateFixedKeyPattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.fixed_key = true;
	return result;
}

MemoPattern MemoPattern::CreateEmptyInputPattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.empty_input = true;
	return result;
}

MemoPattern MemoPattern::CreatePartitionInputPattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.partition_input = true;
	return result;
}

MemoPattern MemoPattern::CreateFilterLocalPattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.filter_local = true;
	return result;
}

MemoPattern MemoPattern::CreateColumnLifetimePattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.column_lifetime = true;
	return result;
}

MemoPattern MemoPattern::CreateAggregateInputPattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.aggregate_input = true;
	return result;
}

MemoPattern MemoPattern::CreateProjectionAggregatePattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.projection_target = LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
	return result;
}

MemoPattern MemoPattern::CreateAggregateOutputPattern() {
	auto result = CreateProjectionAggregatePattern();
	result.allow_filters = true;
	return result;
}

MemoPattern MemoPattern::CreateOperatorPattern(LogicalOperatorType type, vector<MemoPattern> children) {
	if (type == LogicalOperatorType::LOGICAL_INVALID) {
		throw InvalidInputException("Native rule node pattern requires a logical type");
	}
	MemoPattern result;
	result.group_leaf = false;
	result.type = type;
	result.opaque_inputs =
	    std::all_of(children.begin(), children.end(), [](const MemoPattern &child) { return child.group_leaf; });
	result.children = std::move(children);
	return result;
}

MemoPattern MemoPattern::CreateVariadicPattern(LogicalOperatorType type, vector<MemoPattern> children,
                                               idx_t repeated_slot, idx_t minimum_arity, optional_idx maximum_arity) {
	if (repeated_slot >= children.size() || minimum_arity < children.size() - 1 ||
	    (maximum_arity.IsValid() && maximum_arity.GetIndex() < minimum_arity)) {
		throw InvalidInputException("Invalid variadic transform pattern");
	}
	auto result = CreateOperatorPattern(type, std::move(children));
	result.repetition = Repetition {repeated_slot, minimum_arity, maximum_arity};
	return result;
}

const MemoPattern &MemoPattern::Child(idx_t slot, idx_t arity) const {
	if (!repetition || slot < repetition->slot) {
		return children.at(slot);
	}
	const auto remaining = arity - slot;
	const auto suffix = children.size() - repetition->slot - 1;
	return children.at(remaining <= suffix ? children.size() - remaining : repetition->slot);
}

MemoBinding MemoBinding::BindGroupLeaves(const Memo &memo, GroupExpressionId expression) {
	MemoBinding binding;
	binding.expression = expression;
	binding.group = memo.ResolveGroup(memo.GetExpressionGroup(expression));
	binding.memo_version = memo.GetVersion();
	const auto &inputs = memo.GetChildGroups(expression);
	binding.children.resize(inputs.size());
	for (idx_t i = 0; i < inputs.size(); ++i) {
		binding.children[i].group = inputs[i];
		binding.children[i].memo_version = binding.memo_version;
	}
	return binding;
}

struct NativeBindingCursor::State {
	struct Frame {
		Frame(GroupId group, const MemoPattern &pattern, idx_t depth = 0)
		    : group(group), pattern(pattern), depth(depth) {
		}
		GroupId group;
		reference<const MemoPattern> pattern;
		idx_t depth;
		bool started = false;
		bool initialized = false;
		bool opaque_emitted = false;
		bool has_binding = false;
		idx_t next = 0;
		GroupExpressionId candidate;
		idx_t next_read_child = 0;
		optional_idx resume_child;
		bool enumerate_members = false;
		GroupExpressionId expression;
		optional_ptr<const MemoPattern> child_pattern;
		vector<unique_ptr<Frame>> children;
	};

	struct OutputFrame {
		reference<const Frame> input;
		reference<MemoBinding> output;
		bool initialized = false;
	};

	State(const Memo &memo, GroupId group, MemoPattern pattern, SearchBudget &budget, idx_t maximum_depth,
	      ReadCallback on_read)
	    : memo(memo), budget(budget), version(memo.GetVersion()), revision(memo.GetRevision()),
	      maximum_depth(maximum_depth), pattern(std::move(pattern)), on_read(std::move(on_read)) {
		if (!maximum_depth) {
			throw InvalidInputException("Native rule matching depth limit must be positive");
		}
		memo.ResolveGroup(group);
		join_child.allow_scan = true;
		root = make_uniq<Frame>(group, this->pattern);
	}

	const Memo &memo;
	SearchBudget &budget;
	idx_t version;
	idx_t revision;
	idx_t maximum_depth;
	MemoPattern pattern;
	MemoPattern join_child = MemoPattern::CreateJoinRegionPattern();
	const MemoPattern group_leaf = MemoPattern::CreateGroupPattern();
	ReadCallback on_read;
	unique_ptr<Frame> root;
	bool exhausted = false;
	bool failed = false;
	//! Retain a selected frame until its binding has been published.
	bool pending_binding = false;
	MemoBinding output;
	vector<OutputFrame> output_frames;

	bool mandatory = false;

	bool Step() {
		if (!mandatory) {
			return budget.TryConsumeWork(SearchWork::MATCH);
		}
		budget.RecordMandatoryWork();
		return true;
	}
	bool Stopped() const {
		return !mandatory && budget.IsExhausted();
	}
	bool ReadGroup(GroupId group, bool members) {
		D_ASSERT(on_read);
		if (budget.DeadlineReached()) {
			return false;
		}
		return InvokeNativeRuleCallback(memo, [&]() {
			on_read(group, members);
			return !Stopped();
		});
	}

	bool Match(Frame &frame, GroupExpressionId expression) {
		const auto &children = memo.GetChildGroups(expression);
		if (on_read) {
			for (; frame.next_read_child < children.size(); frame.next_read_child++) {
				if (!ReadGroup(children[frame.next_read_child], false)) {
					return false;
				}
			}
		}
		// Memo rejects indirect cycles. Only an explicit root bypasses NextLogicalGroupExpression's self-loop check.
		if (!frame.enumerate_members && memo.ContainsCircularDependencies(expression)) {
			return false;
		}
		const auto &pattern = frame.pattern.get();
		auto type = memo.GetOperatorSnapshot(expression).GetOperator().type;
		// A CTE reader can only participate as an opaque input, never as a copied scan.
		const bool reader = pattern.filter_local && frame.depth >= 2 && type == LogicalOperatorType::LOGICAL_CTE_REF &&
		                    children.empty() && !memo.GetAuxiliarySource(expression).IsValid();
		if (!reader && !pattern.CanMatchRoot(memo, expression)) {
			return false;
		}
		if (pattern.filter_local && frame.depth >= 2 && type != LogicalOperatorType::LOGICAL_FILTER &&
		    type != LogicalOperatorType::LOGICAL_GET && type != LogicalOperatorType::LOGICAL_DUMMY_SCAN &&
		    type != LogicalOperatorType::LOGICAL_EMPTY_RESULT) {
			if (frame.opaque_emitted) {
				return false;
			}
			frame.opaque_emitted = true;
			frame.expression = GroupExpressionId();
			return true;
		}
		if (pattern.column_lifetime && frame.depth &&
		    (type == LogicalOperatorType::LOGICAL_PROJECTION ||
		     type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY ||
		     type == LogicalOperatorType::LOGICAL_UNION || type == LogicalOperatorType::LOGICAL_EXCEPT ||
		     type == LogicalOperatorType::LOGICAL_INTERSECT)) {
			if (frame.opaque_emitted) {
				return false;
			}
			frame.opaque_emitted = true;
			frame.expression = GroupExpressionId();
			return true;
		}
		// Recursive children share the cursor's pattern. Only the match state belongs to each frame.
		if (pattern.shared_aggregate) {
			frame.child_pattern = group_leaf;
		} else if (pattern.join_region) {
			frame.child_pattern = join_child;
		} else if (pattern.delim_region || pattern.filter_region || pattern.column_lifetime || pattern.filter_local ||
		           pattern.fixed_key || pattern.empty_input || pattern.partition_input) {
			frame.child_pattern = pattern;
		} else if (pattern.projected_join && (type == LogicalOperatorType::LOGICAL_PROJECTION ||
		                                      (pattern.allow_filters && type == LogicalOperatorType::LOGICAL_FILTER))) {
			if (memo.GetOperatorSnapshot(expression).RequiresSeparateEvaluation()) {
				return false;
			}
			frame.child_pattern = pattern;
		} else if (pattern.projection_target) {
			const bool recurse = type == LogicalOperatorType::LOGICAL_PROJECTION ||
			                     (pattern.allow_filters && type == LogicalOperatorType::LOGICAL_FILTER);
			frame.child_pattern = recurse ? pattern : group_leaf;
		} else if (pattern.aggregate_input) {
			const auto &snapshot = memo.GetOperatorSnapshot(expression);
			if (children.size() == 1 && !snapshot.RequiresSeparateEvaluation() &&
			    (type == LogicalOperatorType::LOGICAL_PROJECTION || type == LogicalOperatorType::LOGICAL_FILTER ||
			     type == LogicalOperatorType::LOGICAL_ORDER_BY)) {
				frame.child_pattern = pattern;
			} else if (type != LogicalOperatorType::LOGICAL_GET || !children.empty()) {
				frame.expression = GroupExpressionId();
				return true;
			}
		}
		const auto origin = this->pattern.input_origin;
		if (frame.depth != 0 && origin != MemoPattern::InputOrigin::ANY &&
		    (origin == MemoPattern::InputOrigin::ORIGINAL || type != LogicalOperatorType::LOGICAL_GET) &&
		    memo.GetExpressionOrigin(expression)) {
			return false;
		}
		frame.expression = expression;
		return true;
	}

	bool AdvanceChildren(Frame &frame, idx_t index) {
		frame.resume_child = optional_idx();
		if (!frame.expression.IsValid()) {
			return true;
		}
		const auto &groups = memo.GetChildGroups(frame.expression);
		for (;;) {
			if (index == groups.size()) {
				return true;
			}
			if (frame.children.size() == index) {
				const auto &child =
				    frame.child_pattern ? *frame.child_pattern : frame.pattern.get().Child(index, groups.size());
				frame.children.push_back(make_uniq<Frame>(groups[index], child, frame.depth + 1));
			}
			if (Advance(*frame.children[index])) {
				frame.children.resize(++index);
				continue;
			}
			if (Stopped()) {
				frame.resume_child = optional_idx(index);
				return false;
			}
			// Before the first binding, an empty child rules out every combination of its siblings.
			if (!frame.has_binding || !index) {
				frame.children.clear();
				return false;
			}
			frame.children.resize(index);
			index--;
		}
	}

	bool Advance(Frame &frame) {
		if (frame.depth >= maximum_depth) {
			throw InvalidInputException("CBO native rule matching depth limit exceeded");
		}
		if (!frame.initialized) {
			if (!frame.started) {
				if (!Step()) {
					return false;
				}
				frame.started = true;
			}
			const bool read_members = !frame.pattern.get().group_leaf && !frame.candidate.IsValid();
			if (on_read && !ReadGroup(frame.group, read_members)) {
				return false;
			}
			frame.initialized = true;
			frame.enumerate_members = read_members;
		}
		if (frame.pattern.get().group_leaf) {
			if (frame.opaque_emitted) {
				return false;
			}
			frame.opaque_emitted = true;
			return true;
		}
		if (frame.has_binding || frame.resume_child.IsValid()) {
			if (!frame.children.empty()) {
				const auto child =
				    frame.resume_child.IsValid() ? frame.resume_child.GetIndex() : frame.children.size() - 1;
				if (AdvanceChildren(frame, child)) {
					frame.has_binding = true;
					return true;
				}
			}
			if (Stopped()) {
				return false;
			}
			frame.has_binding = false;
		}
		while (frame.candidate.IsValid() || frame.enumerate_members) {
			if (!frame.candidate.IsValid()) {
				auto member = memo.NextLogicalGroupExpression(
				    frame.group, frame.next, budget, mandatory ? nullopt : optional<SearchWork>(SearchWork::MATCH));
				if (!member) {
					return false;
				}
				frame.candidate = *member;
				frame.children.clear();
				frame.child_pattern = nullptr;
				frame.next_read_child = 0;
			}
			const bool matched = Match(frame, frame.candidate);
			if (!matched && Stopped()) {
				return false;
			}
			frame.candidate = GroupExpressionId();
			if (matched && AdvanceChildren(frame, 0)) {
				frame.has_binding = true;
				return true;
			}
			if (Stopped()) {
				return false;
			}
		}
		return false;
	}

	bool BuildBinding() {
		if (output_frames.empty()) {
			output_frames.push_back({*root, output});
		}
		while (!output_frames.empty()) {
			auto &frame = output_frames.back();
			const auto &input = frame.input.get();
			auto &binding = frame.output.get();
			if (!frame.initialized) {
				if (!Step()) {
					return false;
				}
				binding.group = input.group;
				binding.memo_version = version;
				binding.expression = input.expression;
				frame.initialized = true;
			}
			const auto next = binding.children.size();
			if (next == input.children.size()) {
				output_frames.pop_back();
				continue;
			}
			// The parent does not append another child while this output frame is active.
			auto &child = binding.children.emplace_back();
			output_frames.push_back({*input.children[next], child});
		}
		return true;
	}
};

NativeBindingCursor::NativeBindingCursor(const Memo &memo, GroupId group, MemoPattern pattern, SearchBudget &budget,
                                         idx_t maximum_depth, ReadCallback on_read)
    : state(make_uniq<State>(memo, group, std::move(pattern), budget, maximum_depth, std::move(on_read))) {
}

NativeBindingCursor::NativeBindingCursor(const Memo &memo, GroupExpressionId expression, MemoPattern pattern,
                                         SearchBudget &budget, idx_t maximum_depth, ReadCallback on_read,
                                         bool mandatory)
    : NativeBindingCursor(memo, memo.GetExpressionGroup(expression), std::move(pattern), budget, maximum_depth,
                          std::move(on_read)) {
	if (!memo.IsLogicalExpression(expression) || state->pattern.group_leaf) {
		throw InvalidInputException("Expression binding requires a logical operator root");
	}
	state->mandatory = mandatory;
	state->root->group = memo.ResolveGroup(memo.GetExpressionGroup(expression));
	// A scheduled expression enters matching directly, without enumerating its group.
	state->root->candidate = expression;
}

NativeBindingCursor::~NativeBindingCursor() = default;

MemoBindingResult NativeBindingCursor::Next(MemoBinding &binding) {
	if (state->failed) {
		throw InternalException("Cannot resume a failed native binding cursor");
	}
	try {
		if (state->memo.GetVersion() != state->version || state->memo.GetRevision() != state->revision) {
			throw InternalException("Memo changed during native rule matching");
		}
		// Finishing the previous binding can leave no more charged work before exhaustion.
		if (!state->mandatory && state->budget.DeadlineReached()) {
			return MemoBindingResult::BUDGET_EXHAUSTED;
		}
		if (state->exhausted) {
			return MemoBindingResult::EXHAUSTED;
		}
		if (state->Stopped()) {
			return MemoBindingResult::BUDGET_EXHAUSTED;
		}
		if (!state->pending_binding) {
			if (!state->Advance(*state->root)) {
				if (state->Stopped()) {
					return MemoBindingResult::BUDGET_EXHAUSTED;
				}
				state->exhausted = true;
				return MemoBindingResult::EXHAUSTED;
			}
			state->pending_binding = true;
		}
		if (!state->BuildBinding()) {
			return MemoBindingResult::BUDGET_EXHAUSTED;
		}
		binding = std::move(state->output);
		state->output = MemoBinding();
		state->pending_binding = false;
		return MemoBindingResult::MATCHED;
	} catch (...) {
		state->failed = true;
		throw;
	}
}

MemoMatchResult NativeRuleAdapter::EnumerateBindings(const Memo &memo, NativeBindingCursor &cursor,
                                                     SearchBudget &budget, optional<MemoBinding> &binding,
                                                     const std::function<bool(const MemoBinding &)> &emit) {
	if (!emit) {
		throw InternalException("Native rule matching requires a callback");
	}
	for (;;) {
		if (!binding) {
			MemoBinding next;
			auto result = cursor.Next(next);
			if (result != MemoBindingResult::MATCHED) {
				return result == MemoBindingResult::EXHAUSTED ? MemoMatchResult::COMPLETED
				                                              : MemoMatchResult::BUDGET_EXHAUSTED;
			}
			binding = std::move(next);
		}
		const bool proceed = InvokeNativeRuleCallback(memo, [&]() { return emit(*binding); });
		budget.CheckInterrupt();
		if (budget.IsExhausted()) {
			return MemoMatchResult::BUDGET_EXHAUSTED;
		}
		binding = nullopt;
		if (!proceed) {
			return MemoMatchResult::STOPPED;
		}
	}
}

MemoMatchResult NativeRuleAdapter::EnumerateBindings(const Memo &memo, GroupId group, const MemoPattern &pattern,
                                                     SearchBudget &budget,
                                                     const std::function<bool(const MemoBinding &)> &emit,
                                                     idx_t maximum_depth, NativeBindingCursor::ReadCallback on_read) {
	NativeBindingCursor cursor(memo, group, pattern, budget, maximum_depth, std::move(on_read));
	optional<MemoBinding> binding;
	return EnumerateBindings(memo, cursor, budget, binding, emit);
}

MemoMatchResult NativeRuleAdapter::EnumerateBindings(const Memo &memo, GroupExpressionId expression,
                                                     const MemoPattern &pattern, SearchBudget &budget,
                                                     const std::function<bool(const MemoBinding &)> &emit,
                                                     idx_t maximum_depth, NativeBindingCursor::ReadCallback on_read) {
	NativeBindingCursor cursor(memo, expression, pattern, budget, maximum_depth, std::move(on_read));
	optional<MemoBinding> binding;
	return EnumerateBindings(memo, cursor, budget, binding, emit);
}

bool NativeCandidateSink::PreparePublication(PublicationProgress &progress, idx_t nodes, idx_t width,
                                             vector<idx_t> &output_mapping) {
	while (progress.paid < nodes) {
		if (!budget.TryConsumeWork(SearchWork::INSERT)) {
			return false;
		}
		progress.paid++;
	}
	if (output_mapping.empty()) {
		progress.identity = true;
		output_mapping.reserve(width);
	}
	const auto count = progress.identity ? width : output_mapping.size();
	if (record_history) {
		progress.mapping.reserve(count);
	}
	for (auto slot = record_history ? progress.mapping.size() : output_mapping.size(); slot < count; ++slot) {
		if (slot % 64 == 0 && budget.DeadlineReached()) {
			return false;
		}
		if (progress.identity) {
			output_mapping.push_back(slot);
		}
		if (record_history) {
			progress.mapping.push_back(output_mapping[slot]);
		}
	}
	// Reserve before changing the Memo so recording a successful insertion cannot reallocate.
	if (record_history && records.size() == records.capacity()) {
		records.reserve(NextPowerOfTwo(records.size() + 1));
	}
	return !budget.DeadlineReached();
}

void NativeCandidateSink::RecordInsertion(RuleId rule, GroupExpressionId source, GroupId target,
                                          const MemoInsertion &insertion, PublicationProgress &progress,
                                          idx_t previous_version) {
	if (record_history) {
		const auto version = memo.GetVersion();
		records.push_back(
		    {rule, source, target, insertion, std::move(progress.mapping), version, previous_version != version});
	}
}

NativeCandidateSink::NativeCandidateSink(Memo &memo_p, SearchBudget &budget_p, NativeRuleHistory history)
    : memo(memo_p), budget(budget_p), record_history(history == NativeRuleHistory::KEEP) {
}

optional<MemoInsertion> NativeCandidateSink::InsertCandidate(RuleId rule, GroupExpressionId source, GroupId target,
                                                             unique_ptr<NativeOperatorSnapshot> snapshot,
                                                             vector<GroupId> children, vector<idx_t> output_mapping) {
	PublicationProgress progress;
	return TryInsertCandidate(rule, source, target, std::move(snapshot), std::move(children), std::move(output_mapping),
	                          progress);
}

optional<MemoInsertion> NativeCandidateSink::TryInsertCandidate(RuleId rule, GroupExpressionId source, GroupId target,
                                                                unique_ptr<NativeOperatorSnapshot> &&snapshot,
                                                                vector<GroupId> &&children,
                                                                vector<idx_t> &&output_mapping,
                                                                PublicationProgress &progress) {
	budget.CheckInterrupt();
	if (!rule.IsValid() || !snapshot) {
		throw InternalException("Native candidate requires a rule and snapshot");
	}
	if (memo.ResolveGroup(memo.GetExpressionGroup(source)) != memo.ResolveGroup(target)) {
		throw InternalException("Candidate source does not belong to target group");
	}
	if (!PreparePublication(progress, 1, snapshot->GetOutputBindings().size(), output_mapping)) {
		return nullopt;
	}
	auto previous_version = memo.GetVersion();
	auto insertion =
	    memo.InsertEquivalentExpression(target, std::move(snapshot), std::move(children), std::move(output_mapping),
	                                    ExpressionOrigin {rule, source, false}, [&]() { budget.CheckInterrupt(); });
	RecordInsertion(rule, source, target, insertion, progress, previous_version);
	return insertion;
}

optional<MemoInsertion> NativeCandidateSink::InsertPlanCandidate(RuleId rule, GroupExpressionId source, GroupId target,
                                                                 NativeCandidatePlan candidate,
                                                                 vector<idx_t> output_mapping) {
	PublicationProgress progress;
	return TryInsertPlanCandidate(rule, source, target, std::move(candidate), std::move(output_mapping), progress);
}

optional<MemoInsertion> NativeCandidateSink::TryInsertPlanCandidate(RuleId rule, GroupExpressionId source,
                                                                    GroupId target, NativeCandidatePlan &&candidate,
                                                                    vector<idx_t> &&output_mapping,
                                                                    PublicationProgress &progress) {
	budget.CheckInterrupt();
	if (!rule.IsValid() || memo.ResolveGroup(memo.GetExpressionGroup(source)) != memo.ResolveGroup(target)) {
		throw InternalException("Native plan candidate requires a rule and source in the target group");
	}
	auto &root_bindings = candidate.GetRootOutputBindings();
	if (!PreparePublication(progress, candidate.GetExpressionCount(), root_bindings.size(), output_mapping)) {
		return nullopt;
	}
	auto previous_version = memo.GetVersion();
	auto insertion = memo.InsertEquivalentPlan(
	    target, std::move(candidate), std::move(output_mapping), {}, [&]() { budget.CheckInterrupt(); },
	    ExpressionOrigin {rule, source, false});
	if (!insertion) {
		return nullopt;
	}
	RecordInsertion(rule, source, target, *insertion, progress, previous_version);
	return insertion;
}

const vector<NativeCandidateRecord> &NativeCandidateSink::GetCandidateRecords() const {
	return records;
}

} // namespace duckdb
