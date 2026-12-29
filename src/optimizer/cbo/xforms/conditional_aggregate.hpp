#pragma once

#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"

namespace duckdb {

inline bool OrderSensitiveFloat(const BoundAggregateExpression &bound) {
	return bound.Function().GetOrderDependent() == AggregateOrderDependent::ORDER_DEPENDENT &&
	       !bound.GetChildren().empty() && bound.GetChildren().front()->GetReturnType().IsFloating();
}

inline bool HasCaseArgument(const BoundAggregateExpression &aggregate) {
	auto &args = aggregate.GetChildren();
	return args.size() == 1 && args.front()->GetExpressionClass() == ExpressionClass::BOUND_CASE;
}

// A FILTER would disqualify the original CASE argument from one-sided partial aggregation.
inline bool DeferJoinAggregate(const LogicalAggregate &aggregate) {
	if (aggregate.groups.empty() || aggregate.preserve_input_order || aggregate.children.size() != 1) {
		return false;
	}
	auto &input = *aggregate.children[0];
	return input.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN && input.children.size() == 2 &&
	       input.children[0]->type == LogicalOperatorType::LOGICAL_GET &&
	       input.children[1]->type == LogicalOperatorType::LOGICAL_GET;
}

} // namespace duckdb
