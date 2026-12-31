#include "duckdb/optimizer/duplicate_eliminated_domain_optimizer.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"

namespace duckdb {

DuplicateEliminatedDomainOptimizer::DuplicateEliminatedDomainOptimizer(Optimizer &optimizer_p)
    : optimizer(optimizer_p), analysis(optimizer_p.context) {
}

static bool IsDomainConsumer(const LogicalOperator &op) {
	if (op.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		return false;
	}
	switch (op.Cast<LogicalComparisonJoin>().join_type) {
	case JoinType::INNER:
	case JoinType::LEFT:
	case JoinType::SINGLE:
	case JoinType::MARK:
	case JoinType::SEMI:
	case JoinType::ANTI:
		return true;
	default:
		return false;
	}
}

bool DuplicateEliminatedDomainOptimizer::Eligibility::ObserveOperator(const LogicalOperator &op, bool under_consumer) {
	if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY && !op.Cast<LogicalAggregate>().groups.empty()) {
		groups = true;
		grouped_input |= under_consumer;
	}
	shared_input |= under_consumer && op.type == LogicalOperatorType::LOGICAL_CTE_REF;
	return under_consumer || IsDomainConsumer(op);
}

bool DuplicateEliminatedDomainOptimizer::Eligibility::CheckExpression(const Expression &expression) {
	optional_ptr<const BoundAggregateFunction> function;
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_AGGREGATE) {
		function = expression.Cast<BoundAggregateExpression>().Function();
	} else if (expression.GetExpressionClass() == ExpressionClass::BOUND_WINDOW) {
		function = expression.Cast<BoundWindowExpression>().AggregateFunction().get();
	}
	implicit_bounds |= function && function->GetName() == "bitstring_agg" && function->HasStatisticsCallback();
	return !implicit_bounds;
}

static bool CanOptimizeDomains(const LogicalOperator &op) {
	DuplicateEliminatedDomainOptimizer::Eligibility eligibility;
	struct WorkItem {
	public:
		//! A grouped input or CTE reader below a consumer can supply a domain.
		reference<const LogicalOperator> op;
		bool under_consumer;
	};
	vector<WorkItem> pending {{op, false}};
	vector<reference<const Expression>> expressions;
	while (!pending.empty()) {
		auto item = pending.back();
		pending.pop_back();
		auto &current = item.op.get();
		const auto under_consumer = eligibility.ObserveOperator(current, item.under_consumer);
		LogicalOperatorVisitor::EnumerateExpressions(
		    current, [&](const unique_ptr<Expression> *expression) { expressions.push_back(**expression); });
		while (!expressions.empty()) {
			auto &expression = expressions.back().get();
			expressions.pop_back();
			if (!eligibility.CheckExpression(expression)) {
				return false;
			}
			ExpressionIterator::EnumerateChildren(expression,
			                                      [&](const Expression &child) { expressions.push_back(child); });
		}
		for (auto child = current.children.rbegin(); child != current.children.rend(); ++child) {
			pending.push_back({**child, under_consumer});
		}
	}
	return eligibility.CanOptimize();
}

void DuplicateEliminatedDomainOptimizer::Optimize(unique_ptr<LogicalOperator> &op) {
	// Implicit bitstring bounds depend on statistics, including those propagated through CTE references.
	if (CanOptimizeDomains(*op)) {
		analysis.Initialize(*op);
		RewritePlan(op);
	}
}

bool DuplicateEliminatedDomainOptimizer::EnterOperator(LogicalOperator &op) {
	analysis.EnterOperator(op);
	return true;
}

void DuplicateEliminatedDomainOptimizer::EnterChild(LogicalOperator &op, idx_t child_index) {
	analysis.EnterChild(op, child_index);
}

bool DuplicateEliminatedDomainOptimizer::OptimizeConsumer(unique_ptr<LogicalOperator> &op,
                                                          BindingReplacementGraph &replacements) {
	if (op->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		return false;
	}
	auto &join = op->Cast<LogicalComparisonJoin>();
	switch (join.join_type) {
	case JoinType::MARK:
	case JoinType::SEMI:
	case JoinType::ANTI:
		return TryOptimizeExistence(op);
	case JoinType::INNER:
	case JoinType::LEFT:
	case JoinType::SINGLE:
		break;
	default:
		return false;
	}
	if (analysis.InRecursiveScope()) {
		return false;
	}
	if (TryPullUpOuterDomainJoin(op, replacements)) {
		return true;
	}
	bool safe_conditions = true;
	LogicalOperatorVisitor::EnumerateExpressions(join, [&](const unique_ptr<Expression> *expression) {
		safe_conditions &= !(*expression)->CanThrow() && !(*expression)->IsVolatile();
	});
	if (!safe_conditions || !join.expressions.empty() || !join.duplicate_eliminated_columns.empty()) {
		return false;
	}
	for (idx_t index = 0; index < join.conditions.size(); index++) {
		auto &condition = join.conditions[index];
		if (!condition.IsComparison() || (condition.GetComparisonType() != ExpressionType::COMPARE_EQUAL &&
		                                  condition.GetComparisonType() != ExpressionType::COMPARE_NOT_DISTINCT_FROM)) {
			continue;
		}
		if ((join.join_type == JoinType::INNER && TryOptimizeDomain(op, 0, index, replacements)) ||
		    TryOptimizeDomain(op, 1, index, replacements)) {
			return true;
		}
	}
	return false;
}

void DuplicateEliminatedDomainOptimizer::RewriteOperator(unique_ptr<LogicalOperator> &op,
                                                         BindingReplacementGraph &replacements) {
	analysis.Refresh(*op);
	// Consumer rewrites preserve this node, possibly below a new parent.
	auto &original = *op;
	if (OptimizeConsumer(op, replacements)) {
		analysis.Invalidate(original);
		analysis.Refresh(*op);
	}
	analysis.LeaveOperator(original);
}

} // namespace duckdb
