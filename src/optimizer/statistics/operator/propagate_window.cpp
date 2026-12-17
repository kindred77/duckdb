#include "duckdb/main/client_context.hpp"
#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"

namespace duckdb {

unique_ptr<NodeStatistics> StatisticsPropagator::PropagateStatistics(LogicalWindow &window,
                                                                     unique_ptr<LogicalOperator> &node_ptr) {
	// first propagate to the child
	node_stats = PropagateStatistics(window.children[0]);

	PropagateWindowExpressions(window);
	return std::move(node_stats);
}

void StatisticsPropagator::PropagateWindowExpressions(LogicalWindow &window, optional_ptr<OperatorProgress> cursor) {
	idx_t first = 0;
	for (auto &i = cursor ? cursor->output : first; i < window.expressions.size(); i++) {
		context.InterruptCheck();
		auto &over_expr = window.expressions[i]->Cast<BoundWindowExpression>();
		auto &partitions = over_expr.PartitionsStatsMutable();
		auto &bounds = over_expr.ExprStatsMutable();
		if (!cursor || !cursor->window_started) {
			partitions.clear();
			bounds.clear();
			if (cursor) {
				cursor->window_started = true;
			}
		}
		while (partitions.size() < over_expr.Partitions().size()) {
			partitions.push_back(PropagateExpression(over_expr.PartitionsMutable()[partitions.size()]));
		}
		idx_t order = 0;
		for (auto &j = cursor ? cursor->order : order; j < over_expr.OrderBy().size(); j++) {
			auto &bound_order = over_expr.OrderByMutable()[j];
			bound_order.stats = PropagateExpression(bound_order.expression);
		}
		if (bounds.empty()) {
			bounds.push_back(over_expr.StartExpr() ? PropagateExpression(over_expr.StartExprMutable()) : nullptr);
		}
		if (bounds.size() == 1) {
			bounds.push_back(over_expr.EndExpr() ? PropagateExpression(over_expr.EndExprMutable()) : nullptr);
		}
		idx_t argument_order = 0;
		for (auto &j = cursor ? cursor->argument_order : argument_order; j < over_expr.ArgOrders().size(); j++) {
			auto &bound_order = over_expr.ArgOrdersMutable()[j];
			bound_order.stats = PropagateExpression(bound_order.expression);
		}
		if (over_expr.AggregateFunction()) {
			auto &agg_children = over_expr.GetChildrenMutable();
			vector<BaseStatistics> local;
			auto &child_stats = cursor ? cursor->arguments : local;
			child_stats.reserve(agg_children.size());
			while (child_stats.size() < agg_children.size()) {
				auto &child = agg_children[child_stats.size()];
				auto stat = PropagateExpression(child);
				if (!stat) {
					child_stats.push_back(BaseStatistics::CreateUnknown(child->GetReturnType()));
				} else {
					child_stats.push_back(stat->Copy());
				}
			}
			auto &aggregate = *over_expr.AggregateFunctionMutable();
			if (aggregate.GetCallbacks().HasStatisticsCallback()) {
				AggregateStatisticsInput input(over_expr.BindInfoMutable(), child_stats, node_stats.get());
				const idx_t child_count = agg_children.size();
				// The callback takes a BoundAggregateExpression; a window aggregate has none, so
				// synthesise one over the same function and children. Callbacks may rewrite both
				// (count replaces itself with count_star and drops its children), so write both back.
				BoundAggregateExpression synthetic(aggregate, std::move(agg_children), nullptr, nullptr,
				                                   over_expr.Distinct() ? AggregateType::DISTINCT
				                                                        : AggregateType::NON_DISTINCT);
				aggregate.GetCallbacks().GetStatisticsCallback()(context, synthetic, input);
				agg_children = std::move(synthetic.GetChildrenMutable());
				aggregate = synthetic.Function();
				removed_expressions |= agg_children.size() < child_count;
			}
		}
		if (cursor) {
			cursor->window_started = false;
			cursor->order = 0;
			cursor->argument_order = 0;
			cursor->arguments.clear();
		}
	}
}

} // namespace duckdb
