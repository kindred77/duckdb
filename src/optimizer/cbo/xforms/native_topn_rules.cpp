#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/operators/native_operator_view.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/limit_pushdown.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"

#include <limits>

namespace duckdb {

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
