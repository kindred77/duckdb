//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/aggregate_function_rewriter.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/expression_nullability.hpp"
#include "duckdb/common/enums/optimizer_type.hpp"

namespace duckdb {

class Optimizer;
class LogicalAggregate;
class BoundAggregateExpression;

//! Rewrites aggregate functions. Currently registered rules:
//! AVG(x) -> SUM(x) / COUNT(x)
//! SUM(x + C) -> SUM(x) + C * COUNT(x)
//! LIST(x ORDER BY x) -> LIST_SORT(LIST(x))
//! F(CASE WHEN c THEN x END) -> F(x) FILTER (WHERE c), as a separate pass (RewriteCaseToFilter)
class AggregateFunctionRewriter {
public:
	explicit AggregateFunctionRewriter(Optimizer &optimizer);
	~AggregateFunctionRewriter();

	//! Only for a single aggregate over a fixed unary input. Keep the same plan across retries.
	struct UnaryProgress {
		struct State;
		shared_ptr<State> state;
	};
	void Optimize(unique_ptr<LogicalOperator> &op, const std::function<void()> &checkpoint = {},
	              const std::function<bool(OptimizerType)> &disabled = {},
	              NotNullExpressionAnalyzer::InputProof input_proof = {},
	              optional_ptr<UnaryProgress> progress = nullptr);
	//! Rewrites f(CASE WHEN c THEN x END) -> f(x) FILTER (WHERE c). The table statistics are only consulted if
	//! use_statistics is set: they have to describe the rows that the plan scans
	//! Preserve DISTINCT arguments when a later grouped alternative still needs their original expression.
	//! Defer selected groups when another rewrite needs their original arguments.
	bool RewriteCaseToFilter(unique_ptr<LogicalOperator> &op, bool use_statistics, bool preserve_distinct = false,
	                         bool (*defer)(const LogicalAggregate &) = nullptr, bool before_grouping_sets = false,
	                         const std::function<void()> &checkpoint = {});

	//! The input's shared filters were checked before CASE conversion changed their expressions.
	static constexpr const char *REQUIRES_CLUSTERED_UPDATE = "requires_clustered_update";
	static bool CanPropagateFilter(const Expression &predicate, const std::function<void()> &checkpoint,
	                               const std::function<bool(const BoundColumnRefExpression &)> &bind = {});

	//! Whether the deferred CASE rewrite has only a filtered update for a nonempty grouping key.
	//! For an all-true condition, expose the scalar inputs of a combined filter for sharing analysis only.
	static bool AnalyzeCaseUpdate(const Expression &original, const BoundAggregateExpression &prepared,
	                              optional_ptr<unique_ptr<Expression>> sharing_input);

private:
	Optimizer &optimizer;
};

} // namespace duckdb
