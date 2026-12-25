#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/operators/native_operator_view.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/limit_pushdown.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"

#include "duckdb/function/partition_stats.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/storage/storage_info.hpp"

#include <limits>

namespace duckdb {

namespace {
constexpr idx_t MAX_TOPN_PARTITIONS = 1024;

bool CanBoundTopN(const MemoBinding &binding, NativeRuleContext &context) {
	if (context.OptimizerDisabled(OptimizerType::STATISTICS_PROPAGATION) || context.GetStatistics().HasRecursiveCTE()) {
		return false;
	}
	auto &memo = context.memo;
	reference<const MemoBinding> current = binding;
	idx_t columns = 0;
	for (idx_t depth = 0; depth < 64; depth++) {
		context.budget.CheckInterrupt();
		auto id = current.get().expression;
		if (!id.IsValid() || memo.GetPartitionedSource(id).IsValid() || memo.GetAuxiliarySource(id).IsValid()) {
			return false;
		}
		auto &snapshot = memo.GetOperatorSnapshot(id);
		auto &op = snapshot.GetOperator();
		if (op.type == LogicalOperatorType::LOGICAL_GET) {
			auto &get = op.Cast<LogicalGet>();
			if (!memo.GetChildGroups(id).empty() || memo.HasMergedScan(id) ||
			    !get.function.get_partition_stats_bounded || !get.bind_data || get.bind_data->SupportStatementCache() ||
			    get.GetTable() || get.table_filters.HasMultiColumnFilters() || get.table_filters.ColumnFilterCount() ||
			    get.dynamic_filters || get.extra_info.sample_options || get.has_pushed_projection || get.at_clause ||
			    !get.scan_partition_indices.empty() || get.row_group_order_options) {
				return false;
			}
			// Charge the bounded metadata walk before entering the synchronous rewrite.
			auto pay = [remaining = 2 * MAX_TOPN_PARTITIONS](NativeRuleContext &ctx) mutable {
				while (remaining) {
					if (!ctx.budget.TryConsumeWork(SearchWork::GENERATE)) {
						return false;
					}
					remaining--;
				}
				return true;
			};
			auto ready = pay(context);
			if (context.resume_legal) {
				*context.resume_legal = std::move(pay);
			}
			return ready;
		}
		if (current.get().children.size() != 1 || snapshot.RequiresSeparateEvaluation()) {
			return false;
		}
		if (depth > 0) {
			columns += op.expressions.size();
			if (op.type != LogicalOperatorType::LOGICAL_PROJECTION || columns > 64) {
				return false;
			}
			for (auto &expr : op.expressions) {
				if (expr->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
					return false;
				}
			}
		}
		current = current.get().children.front();
	}
	return false;
}

// A single non-null partition with K rows certifies a conservative boundary for the first K.
// Inclusive comparisons preserve ties on the leading key, irrespective of secondary keys.
bool BoundTopNInput(ClientContext &context, LogicalTopN &top, const vector<PartitionStatistics> &parts) {
	auto &order = top.orders.front();
	auto &type = order.expression->GetReturnType();
	if (parts.size() < 2 || (!type.IsIntegral() && type.id() != LogicalTypeId::DATE) || type.HasAlias()) {
		return false;
	}
	auto binding = order.expression->Cast<BoundColumnRefExpression>().Binding();
	reference<unique_ptr<LogicalOperator>> slot = top.children.front();
	while (slot.get()->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		auto &project = slot.get()->Cast<LogicalProjection>();
		auto index = binding.column_index.GetIndex();
		if (project.table_index != binding.table_index || index >= project.expressions.size()) {
			return false;
		}
		binding = project.expressions[index]->Cast<BoundColumnRefExpression>().Binding();
		slot = project.children.front();
	}
	auto &scan = slot.get()->Cast<LogicalGet>();
	StorageIndex storage;
	if (scan.table_index != binding.table_index || binding.column_index.GetIndex() >= scan.GetColumnIds().size() ||
	    !scan.TryGetStorageIndex(scan.GetColumnIndex(binding), storage)) {
		return false;
	}
	const bool ascending = order.type == OrderType::ASCENDING;
	Value bound, opposite;
	for (auto &part : parts) {
		context.InterruptCheck();
		auto &group = part.partition_row_group;
		if (!group || group->HasPendingWrites()) {
			return false;
		}
		auto stats = group->GetColumnStatistics(storage);
		if (!stats || stats->GetType() != type || stats->CanHaveNull() ||
		    stats->GetStatsType() != StatisticsType::NUMERIC_STATS || !NumericStats::HasMinMax(*stats)) {
			return false;
		}
		auto lower = NumericStats::Min(*stats);
		auto upper = NumericStats::Max(*stats);
		if (part.count >= top.limit + top.offset && (bound.IsNull() || (ascending ? upper < bound : lower > bound))) {
			bound = ascending ? upper : lower;
		}
		if (opposite.IsNull() || (ascending ? lower > opposite : upper < opposite)) {
			opposite = ascending ? lower : upper;
		}
	}
	// Require proof that the predicate excludes at least one whole partition.
	if (bound.IsNull() || !(ascending ? bound < opposite : bound > opposite)) {
		return false;
	}
	auto comparison =
	    ascending ? ExpressionType::COMPARE_LESSTHANOREQUALTO : ExpressionType::COMPARE_GREATERTHANOREQUALTO;
	auto filter = make_uniq<LogicalFilter>(BoundComparisonExpression::Create(
	    comparison, make_uniq<BoundColumnRefExpression>(type, binding), make_uniq<BoundConstantExpression>(bound)));
	filter->children.push_back(std::move(slot.get()));
	slot.get() = std::move(filter);
	return true;
}

template <bool reverse>
bool MatchesPartitionTopN(const LogicalOperator &op) {
	auto &top = op.Cast<LogicalTopN>();
	if (!top.limit || top.unpruned_offset.IsValid() || top.warn_unordered_offset || top.dynamic_filter ||
	    top.orders.empty() || top.orders.size() > 64) {
		return false;
	}
	return reverse ? top.offset > STANDARD_VECTOR_SIZE
	               : top.offset <= STANDARD_VECTOR_SIZE && top.limit <= DEFAULT_ROW_GROUP_SIZE - top.offset;
}

template <bool reverse>
bool RewritePartitionTopN(Optimizer &optimizer, unique_ptr<LogicalOperator> &plan) {
	auto &top = plan->Cast<LogicalTopN>();
	reference<LogicalOperator> input = *top.children.front();
	while (input.get().type == LogicalOperatorType::LOGICAL_PROJECTION) {
		input = *input.get().children.front();
	}
	auto &get = input.get().Cast<LogicalGet>();
	GetPartitionStatsInput stats(get.function, get.bind_data.get());
	auto partitions = get.function.get_partition_stats_bounded(optimizer.context, stats, MAX_TOPN_PARTITIONS,
	                                                           [&]() { optimizer.context.InterruptCheck(); });
	if (!partitions || partitions->size() > MAX_TOPN_PARTITIONS) {
		return false;
	}
	idx_t rows = 0;
	for (auto &part : *partitions) {
		if (part.count_type != CountType::COUNT_EXACT || part.count > std::numeric_limits<idx_t>::max() - rows) {
			return false;
		}
		rows += part.count;
	}
	for (auto &key : top.orders) {
		if (key.expression->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
		    (key.type != OrderType::ASCENDING && key.type != OrderType::DESCENDING) ||
		    (key.null_order != OrderByNullType::NULLS_FIRST && key.null_order != OrderByNullType::NULLS_LAST)) {
			return false;
		}
	}
	if (!reverse) {
		if (!BoundTopNInput(optimizer.context, top, *partitions)) {
			return false;
		}
		plan->ResolveOperatorTypes();
		return true;
	}
	if (rows <= top.offset || rows - top.offset > STANDARD_VECTOR_SIZE) {
		return false;
	}
	vector<BoundOrderByNode> reversed;
	for (auto &key : top.orders) {
		auto copy = key.Copy();
		copy.type = key.type == OrderType::ASCENDING ? OrderType::DESCENDING : OrderType::ASCENDING;
		copy.null_order =
		    key.null_order == OrderByNullType::NULLS_FIRST ? OrderByNullType::NULLS_LAST : OrderByNullType::NULLS_FIRST;
		reversed.push_back(std::move(copy));
	}
	// [offset, offset + take) becomes [tail - take, tail) in reverse order.
	const auto tail = rows - top.offset;
	auto restore = make_uniq<LogicalOrder>(std::move(top.orders));
	top.orders = std::move(reversed);
	top.limit = MinValue(top.limit, tail);
	top.offset = tail - top.limit;
	BoundTopNInput(optimizer.context, top, *partitions);
	restore->children.push_back(std::move(plan));
	plan = std::move(restore);
	plan->ResolveOperatorTypes();
	return true;
}
} // namespace

void RegisterNativeTopNRules(NativeRuleRegistry &registry) {
	NativeRuleDefinition rule;
	rule.name = "limit_order_to_top_n";
	rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	rule.option = OptimizerType::TOP_N;
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_LIMIT,
	                                                  {MemoPattern::CreateProjectionOrderPattern()});
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		auto &limit = context.memo.GetOperatorSnapshot(binding.expression).GetOperator().Cast<LogicalLimit>();
		if (limit.limit_val.Type() != LimitNodeType::CONSTANT_VALUE ||
		    (limit.offset_val.Type() != LimitNodeType::UNSET &&
		     limit.offset_val.Type() != LimitNodeType::CONSTANT_VALUE)) {
			return false;
		}
		auto offset =
		    limit.offset_val.Type() == LimitNodeType::CONSTANT_VALUE ? limit.offset_val.GetConstantValue() : 0;
		if (limit.limit_val.GetConstantValue() > std::numeric_limits<idx_t>::max() - offset) {
			return false;
		}
		// The binding lives until dispatch completes. The snapshot owns the partially derived scalar properties.
		auto check = [next = optional_ptr<const MemoBinding>(binding.children[0]),
		              entered = false](NativeRuleContext &ctx) mutable {
			while (next) {
				if (!entered && !ctx.budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				entered = true;
				const auto &snapshot = ctx.memo.GetOperatorSnapshot(next->expression);
				const auto &op = snapshot.GetOperator();
				if (op.type == LogicalOperatorType::LOGICAL_ORDER_BY) {
					next = nullptr;
					return !op.Cast<LogicalOrder>().orders.empty();
				}
				try {
					const auto &scalar = snapshot.GetScalarProperties([&]() {
						if (!ctx.budget.TryConsumeWork(SearchWork::GENERATE)) {
							throw NativeCandidateBudgetExhausted();
						}
					});
					if (!scalar.can_push_order || scalar.has_expression_barrier) {
						return false;
					}
				} catch (const NativeCandidateBudgetExhausted &) {
					return false;
				}
				next = next->children[0];
				entered = false;
			}
			return true;
		};
		const bool legal = check(context);
		if (context.resume_legal && (legal || context.budget.IsExhausted())) {
			*context.resume_legal = std::move(check);
		}
		return legal;
	};
	rule.generate = CreateFrozenFragmentGenerator(
	    [](Optimizer &, unique_ptr<LogicalOperator> &plan) {
		    auto &limit = plan->Cast<LogicalLimit>();
		    auto child = std::move(limit.children[0]);
		    reference<unique_ptr<LogicalOperator>> slot(child);
		    while (slot.get()->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			    slot = slot.get()->children[0];
		    }
		    auto &order = slot.get()->Cast<LogicalOrder>();
		    auto offset =
		        limit.offset_val.Type() == LimitNodeType::CONSTANT_VALUE ? limit.offset_val.GetConstantValue() : 0;
		    auto topn = make_uniq<LogicalTopN>(std::move(order.orders), limit.limit_val.GetConstantValue(), offset);
		    topn->unpruned_offset = limit.unpruned_offset;
		    topn->children.push_back(std::move(order.children[0]));
		    unique_ptr<LogicalOperator> result = std::move(topn);
		    if (!order.projection_map.empty()) {
			    // The native filter's projection-map path restores ORDER's pruned output without new bindings.
			    auto projection = make_uniq<LogicalFilter>();
			    projection->projection_map = std::move(order.projection_map);
			    projection->children.push_back(std::move(result));
			    result = std::move(projection);
		    }
		    slot.get() = std::move(result);
		    plan = std::move(child);
		    plan->ResolveOperatorTypes();
		    return true;
	    },
	    100000, 1000);
	registry.RegisterBuiltin(std::move(rule));
	for (auto type : {LogicalOperatorType::LOGICAL_TOP_N, LogicalOperatorType::LOGICAL_LIMIT}) {
		NativeRuleDefinition top_key;
		top_key.name = type == LogicalOperatorType::LOGICAL_TOP_N ? "group_by_top_key" : "grouped_limit_to_top_key";
		top_key.dependency = NativeRuleDependency::BINDING_REGION;
		top_key.option = OptimizerType::GROUP_BY_TOP_KEY;
		top_key.pattern = MemoPattern::CreateOperatorPattern(type, {MemoPattern::CreateProjectionAggregatePattern()});
		top_key.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
			return !context.memo.GetOperatorSnapshot(binding.expression).RequiresSeparateEvaluation();
		};
		top_key.generate = NativeCandidatePlan::GenerateTopKey;
		registry.RegisterBuiltin(std::move(top_key));
	}
	for (bool reverse : {false, true}) {
		NativeRuleDefinition partition;
		partition.name = reverse ? "reverse_top_n" : "bound_top_n";
		partition.option = OptimizerType::TOP_N;
		partition.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
		partition.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_TOP_N,
		                                                       {MemoPattern::CreatePartitionInputPattern()});
		partition.root_predicate = reverse ? MatchesPartitionTopN<true> : MatchesPartitionTopN<false>;
		partition.legal = CanBoundTopN;
		partition.generate =
		    CreateFrozenFragmentGenerator(reverse ? RewritePartitionTopN<true> : RewritePartitionTopN<false>, 64, 64);
		registry.RegisterBuiltin(std::move(partition));
	}
}

void RegisterNativeLimitRules(NativeRuleRegistry &registry) {
	NativeRuleDefinition push;
	push.name = "limit_through_projection";
	push.option = OptimizerType::LIMIT_PUSHDOWN;
	push.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	auto project = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                  {MemoPattern::CreateGroupPattern()});
	push.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_LIMIT, {project});
	push.root_predicate = [](const LogicalOperator &op) {
		return op.Cast<LogicalLimit>().limit_val.Type() == LimitNodeType::CONSTANT_VALUE;
	};
	push.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		auto &projection = context.memo.GetOperatorSnapshot(binding.children.front().expression);
		return !projection.RequiresSeparateEvaluation() &&
		       !context.memo.GetOperatorSnapshot(binding.expression).RequiresSeparateEvaluation();
	};
	push.generate = CreateFrozenFragmentGenerator(
	    [](Optimizer &, unique_ptr<LogicalOperator> &plan) {
		    if (!LimitPushdown::CanOptimize(*plan)) {
			    return false;
		    }
		    for (auto &expr : plan->children.front()->expressions) {
			    if (expr->CanThrow()) {
				    return false;
			    }
		    }
		    LimitPushdown pushdown;
		    plan = pushdown.Optimize(std::move(plan));
		    plan->ResolveOperatorTypes();
		    return true;
	    },
	    64, 64);
	registry.RegisterBuiltin(std::move(push));
	registry.RegisterBuiltin(CreateLateMaterializationRule(LogicalOperatorType::LOGICAL_TOP_N));
	registry.RegisterBuiltin(CreateLateMaterializationRule(LogicalOperatorType::LOGICAL_LIMIT));
}

} // namespace duckdb
