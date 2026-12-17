#include "duckdb/optimizer/statistics_propagator.hpp"

#include "duckdb/main/client_context.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/optimizer/compressed_materialization.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/expression/list.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_copy_to_file.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_join.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_positional_join.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_unnest.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"

namespace duckdb {

StatisticsPropagator::StatisticsPropagator(Optimizer &optimizer_p, unique_ptr<LogicalOperator> &root_p,
                                           StatisticsPropagationMode mode_p,
                                           std::function<void()> expression_checkpoint_p)
    : optimizer(optimizer_p), context(optimizer_p.context), mode(mode_p), root(root_p),
      expression_checkpoint(std::move(expression_checkpoint_p)) {
	root_p->ResolveOperatorTypes();
}

StatisticsPropagator::StatisticsPropagator(ClientContext &context_p, std::function<void()> expression_checkpoint_p)
    : context(context_p), mode(StatisticsPropagationMode::FULL),
      expression_checkpoint(std::move(expression_checkpoint_p)) {
}

unique_ptr<BaseStatistics>
StatisticsPropagator::PropagateExpressionStatistics(unique_ptr<Expression> &expr,
                                                    column_binding_map_t<unique_ptr<BaseStatistics>> column_statistics,
                                                    optional_ptr<ExpressionProgress> progress_p) {
	statistics_map = std::move(column_statistics);
	if (!progress_p) {
		return PropagateExpression(expr);
	}
	progress = progress_p;
	expression_depth = 0;
	try {
		auto result = PropagateExpression(expr);
		progress = nullptr;
		return result;
	} catch (...) {
		progress = nullptr;
		throw;
	}
}

void StatisticsPropagator::PropagateOperatorExpressions(
    LogicalOperator &node, const vector<ColumnBinding> &bindings, const vector<LogicalType> &types,
    column_binding_map_t<unique_ptr<BaseStatistics>> column_statistics, unique_ptr<NodeStatistics> child_statistics,
    optional_ptr<vector<bool>> group_key_nullable, optional_ptr<OperatorProgress> cursor) {
	if (cursor && cursor->owner) {
		throw InvalidInputException("Resumable local statistics require fresh progress");
	}
	if (node.type != LogicalOperatorType::LOGICAL_WINDOW &&
	    node.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		throw NotImplementedException("Local function statistics require an aggregate or Window node");
	}
	if (bindings.size() != types.size()) {
		throw InvalidInputException("Local function statistics have an invalid input layout");
	}
	column_binding_map_t<LogicalType> allowed;
	for (idx_t i = 0; i < bindings.size(); i++) {
		context.InterruptCheck();
		auto inserted = allowed.emplace(bindings[i], types[i]);
		if (!inserted.second && !inserted.first->second.EqualsIncludingCollation(types[i])) {
			throw InvalidInputException("Local function statistics have conflicting input binding types");
		}
	}
	for (auto &entry : column_statistics) {
		context.InterruptCheck();
		auto found = allowed.find(entry.first);
		if (found == allowed.end() || !entry.second ||
		    !entry.second->GetType().EqualsIncludingCollation(found->second)) {
			throw InvalidInputException("Local function statistics refer to a foreign or invalid input binding");
		}
	}
	statistics_map = std::move(column_statistics);
	node_stats = std::move(child_statistics);
	if (!cursor) {
		PropagateLocalExpressions(node, group_key_nullable, nullptr);
		return;
	}
	cursor->owner = *this;
	cursor->node = node;
	cursor->nullable = group_key_nullable;
	ResumeOperatorExpressions(*cursor);
}

void StatisticsPropagator::ResumeOperatorExpressions(OperatorProgress &cursor) {
	if (cursor.owner.get() != this || !cursor.node) {
		throw InvalidInputException("Invalid local statistics continuation");
	}
	progress = cursor.expression;
	expression_depth = 0;
	try {
		PropagateLocalExpressions(*cursor.node, cursor.nullable, cursor);
		cursor.node = nullptr;
	} catch (...) {
		progress = nullptr;
		expression_depth = 0;
		throw;
	}
	progress = nullptr;
}

void StatisticsPropagator::PropagateLocalExpressions(LogicalOperator &node,
                                                     optional_ptr<vector<bool>> group_key_nullable,
                                                     optional_ptr<OperatorProgress> cursor) {
	if (node.type == LogicalOperatorType::LOGICAL_WINDOW) {
		PropagateWindowExpressions(node.Cast<LogicalWindow>(), cursor);
		return;
	}
	PropagateAggregateGroups(node.Cast<LogicalAggregate>(), group_key_nullable, cursor ? &cursor->group : nullptr);
	idx_t first = 0;
	for (auto &i = cursor ? cursor->output : first; i < node.expressions.size(); i++) {
		context.InterruptCheck();
		PropagateExpression(node.expressions[i]);
	}
}

void StatisticsPropagator::ReplaceWithEmptyResult(unique_ptr<LogicalOperator> &node) {
	node = make_uniq<LogicalEmptyResult>(std::move(node));
	// A parent may retain this replacement as an already propagated child.
	node->ResolveOperatorTypesFromChildren();
}

unique_ptr<NodeStatistics> StatisticsPropagator::PropagateChildren(LogicalOperator &node,
                                                                   unique_ptr<LogicalOperator> &node_ptr) {
	for (idx_t child_idx = 0; child_idx < node.children.size(); child_idx++) {
		PropagateStatistics(node.children[child_idx]);
	}
	return nullptr;
}

void StatisticsPropagator::ResetAdditiveStatistics(const vector<ColumnBinding> &bindings) {
	// additive statistics (e.g. total_string_length) describe a fixed row population - an operator that can emit an
	// input row more than once invalidates them for all pass-through columns
	for (auto &binding : bindings) {
		auto entry = statistics_map.find(binding);
		if (entry != statistics_map.end() && entry->second) {
			entry->second->ResetAdditiveStatistics();
		}
	}
}

void StatisticsPropagator::RelaxJoinConditionVerificationStats(Expression &expr) {
	auto &stats = expr.GetVerificationStats();
	if (stats) {
		stats->ResetAdditiveStatistics();
		// the candidate pairs still hold the NULLs that the comparison rejects
		stats->Set(StatsInfo::CAN_HAVE_NULL_VALUES);
	}
	ExpressionIterator::EnumerateChildren(expr, [&](Expression &child) { RelaxJoinConditionVerificationStats(child); });
}

unique_ptr<NodeStatistics> StatisticsPropagator::PropagateStatistics(LogicalOperator &node,
                                                                     unique_ptr<LogicalOperator> &node_ptr) {
	propagation_path.emplace_back(node_ptr);
	unique_ptr<NodeStatistics> result;
	switch (node.type) {
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		result = PropagateStatistics(node.Cast<LogicalAggregate>(), node_ptr);
		break;
	case LogicalOperatorType::LOGICAL_COPY_TO_FILE:
		result = PropagateStatistics(node.Cast<LogicalCopyToFile>(), node_ptr);
		break;
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		result = PropagateStatistics(node.Cast<LogicalCrossProduct>(), node_ptr);
		break;
	case LogicalOperatorType::LOGICAL_CTE_REF:
		result = PropagateStatistics(node.Cast<LogicalCTERef>(), node_ptr);
		break;
	case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
		result = PropagateStatistics(node.Cast<LogicalMaterializedCTE>(), node_ptr);
		break;
	case LogicalOperatorType::LOGICAL_FILTER:
		result = PropagateStatistics(node.Cast<LogicalFilter>(), node_ptr);
		break;
	case LogicalOperatorType::LOGICAL_GET:
		result = PropagateStatistics(node.Cast<LogicalGet>(), node_ptr);
		break;
	case LogicalOperatorType::LOGICAL_PROJECTION:
		result = PropagateStatistics(node.Cast<LogicalProjection>(), node_ptr);
		break;
	case LogicalOperatorType::LOGICAL_SECURE_VIEW:
		result = PropagateStatistics(node.Cast<LogicalSecureView>(), node_ptr);
		break;
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
	case LogicalOperatorType::LOGICAL_JOIN:
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
		result = PropagateStatistics(node.Cast<LogicalJoin>(), node_ptr);
		break;
	case LogicalOperatorType::LOGICAL_LIMIT:
		result = PropagateStatistics(node.Cast<LogicalLimit>(), node_ptr);
		break;
	case LogicalOperatorType::LOGICAL_POSITIONAL_JOIN:
		result = PropagateStatistics(node.Cast<LogicalPositionalJoin>(), node_ptr);
		break;
	case LogicalOperatorType::LOGICAL_UNION:
	case LogicalOperatorType::LOGICAL_EXCEPT:
	case LogicalOperatorType::LOGICAL_INTERSECT:
		result = PropagateStatistics(node.Cast<LogicalSetOperation>(), node_ptr);
		break;
	case LogicalOperatorType::LOGICAL_ORDER_BY:
		result = PropagateStatistics(node.Cast<LogicalOrder>(), node_ptr);
		break;
	case LogicalOperatorType::LOGICAL_WINDOW:
		result = PropagateStatistics(node.Cast<LogicalWindow>(), node_ptr);
		break;
	case LogicalOperatorType::LOGICAL_UNNEST:
		result = PropagateStatistics(node.Cast<LogicalUnnest>(), node_ptr);
		break;
	default:
		result = PropagateChildren(node, node_ptr);
	}

	// Children have been propagated; only this operator's output types need refreshing.
	node_ptr->ResolveOperatorTypesFromChildren();
	if (mode == StatisticsPropagationMode::FULL &&
	    !optimizer->OptimizerDisabled(OptimizerType::COMPRESSED_MATERIALIZATION)) {
		// compress data based on statistics for materializing operators
		CompressedMaterialization compressed_materialization(*optimizer, **root, propagation_path, statistics_map);
		compressed_materialization.Compress(node_ptr);
	}

	propagation_path.pop_back();
	return result;
}

unique_ptr<NodeStatistics> StatisticsPropagator::PropagateStatistics(unique_ptr<LogicalOperator> &node_ptr) {
	if (!optimizer || !root) {
		throw InternalException("Tree statistics propagation requires an optimizer and root owner");
	}
	auto result = PropagateStatistics(*node_ptr, node_ptr);
	if (propagation_path.empty() && Settings::Get<DebugVerifyColumnBindingsSetting>(context)) {
		// Check our bottom-up invariant before the ordinary plan verifier can repair stale types.
		node_ptr->VerifyOperatorTypes();
	}
	return result;
}

unique_ptr<NodeStatistics> StatisticsPropagator::PropagateStatistics(LogicalCopyToFile &op,
                                                                     unique_ptr<LogicalOperator> &node_ptr) {
	auto stats = PropagateChildren(op, node_ptr);
	if (op.children.empty()) {
		return stats;
	}
	auto bindings = op.children[0]->GetColumnBindings();
	if (op.partition_output) {
		// the partition column statistics let the partitioned write pick its partitioning scheme
		op.partition_stats.clear();
		for (auto &col : op.partition_columns) {
			unique_ptr<BaseStatistics> partition_stats;
			if (col < bindings.size()) {
				auto entry = statistics_map.find(bindings[col]);
				if (entry != statistics_map.end() && entry->second) {
					partition_stats = entry->second->ToUnique();
				}
			}
			op.partition_stats.push_back(std::move(partition_stats));
		}
	}
	if (!op.function.copy_to_propagate_statistics || !op.bind_data) {
		return stats;
	}
	vector<optional_ptr<BaseStatistics>> column_stats(bindings.size());
	for (idx_t i = 0; i < bindings.size(); i++) {
		auto entry = statistics_map.find(bindings[i]);
		if (entry != statistics_map.end()) {
			column_stats[i] = entry->second.get();
		}
	}
	CopyToPropagateStatsInput input {context, op.bind_data, column_stats};
	op.function.copy_to_propagate_statistics(input);
	return stats;
}

unique_ptr<BaseStatistics> StatisticsPropagator::PropagateExpression(Expression &expr,
                                                                     unique_ptr<Expression> &expr_ptr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_AGGREGATE:
		return PropagateExpression(expr.Cast<BoundAggregateExpression>(), expr_ptr);
	case ExpressionClass::BOUND_CASE:
		return PropagateExpression(expr.Cast<BoundCaseExpression>(), expr_ptr);
	case ExpressionClass::BOUND_CONJUNCTION:
		return PropagateExpression(expr.Cast<BoundConjunctionExpression>(), expr_ptr);
	case ExpressionClass::BOUND_FUNCTION:
		return PropagateExpression(expr.Cast<BoundFunctionExpression>(), expr_ptr);
	case ExpressionClass::BOUND_CONSTANT:
		return PropagateExpression(expr.Cast<BoundConstantExpression>(), expr_ptr);
	case ExpressionClass::BOUND_COLUMN_REF:
		return PropagateExpression(expr.Cast<BoundColumnRefExpression>(), expr_ptr);
	case ExpressionClass::BOUND_OPERATOR:
		return PropagateExpression(expr.Cast<BoundOperatorExpression>(), expr_ptr);
	default:
		break;
	}
	auto frame = CurrentFrame();
	idx_t index = 0;
	ExpressionIterator::EnumerateChildren(expr, [&](unique_ptr<Expression> &child) {
		if (!frame || index++ == frame->next) {
			PropagateExpression(child);
			if (frame) {
				frame->next++;
			}
		}
	});
	return nullptr;
}

optional_ptr<StatisticsPropagator::ExpressionProgress::Frame> StatisticsPropagator::CurrentFrame() {
	if (!progress) {
		return nullptr;
	}
	return progress->frames.at(expression_depth - 1);
}

unique_ptr<BaseStatistics> StatisticsPropagator::PropagateExpression(unique_ptr<Expression> &expr) {
	if (progress) {
		auto &frames = progress->frames;
		// A simplification can replace its own node before visiting the replacement constant.
		if (expression_depth < frames.size() && expr->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			frames.resize(expression_depth);
		}
		if (expression_depth == frames.size()) {
			if (expression_checkpoint) {
				expression_checkpoint();
			}
			frames.emplace_back();
		}
		expression_depth++;
	} else if (expression_checkpoint) {
		expression_checkpoint();
	}
#ifdef D_ASSERT_IS_ENABLED
	auto return_type = expr->GetReturnType();
#endif
	auto stats = PropagateExpression(*expr, expr);
	if (progress) {
		progress->frames.pop_back();
		expression_depth--;
	}
	D_ASSERT(expr->GetReturnType() != return_type || expr->GetReturnType().EqualsIncludingCollation(return_type));
	if (attach_verification_stats && stats && Settings::Get<DebugVerifyStatsSetting>(context)) {
		expr->SetVerificationStats(stats->ToUnique());
	}
	return stats;
}

} // namespace duckdb
