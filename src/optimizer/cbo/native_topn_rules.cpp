#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/optimizer/optimizer.hpp"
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
		reference<const MemoBinding> current(binding.children[0]);
		while (true) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			auto &op = context.memo.GetOperatorSnapshot(current.get().expression).GetOperator();
			if (op.type == LogicalOperatorType::LOGICAL_ORDER_BY) {
				if (op.Cast<LogicalOrder>().orders.empty()) {
					return false;
				}
				break;
			}
			for (auto &expression : op.expressions) {
				if (!context.budget.TryConsumeWork(SearchWork::GENERATE) || expression->IsVolatile() ||
				    expression->CanThrow()) {
					return false;
				}
			}
			current = current.get().children[0];
		}
		auto offset =
		    limit.offset_val.Type() == LimitNodeType::CONSTANT_VALUE ? limit.offset_val.GetConstantValue() : 0;
		return limit.limit_val.GetConstantValue() <= std::numeric_limits<idx_t>::max() - offset;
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
	registry.RegisterRule(std::move(rule));
	for (auto type : {LogicalOperatorType::LOGICAL_TOP_N, LogicalOperatorType::LOGICAL_LIMIT}) {
		NativeRuleDefinition top_key;
		top_key.name = type == LogicalOperatorType::LOGICAL_TOP_N ? "group_by_top_key" : "grouped_limit_to_top_key";
		top_key.dependency = NativeRuleDependency::BINDING_REGION;
		top_key.option = OptimizerType::GROUP_BY_TOP_KEY;
		top_key.pattern = MemoPattern::CreateOperatorPattern(type, {MemoPattern::CreateProjectionAggregatePattern()});
		top_key.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
			return !context.memo.GetOperatorSnapshot(binding.expression).RequiresSeparateEvaluation();
		};
		top_key.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
			vector<idx_t> mapping;
			auto candidate = NativeCandidatePlan::CreateTopKeyRewrite(context.memo, binding, context.budget,
			                                                          context.optimizer.binder, mapping);
			if (candidate) {
				emit.EmitPlanCandidate(std::move(*candidate), std::move(mapping));
			}
		};
		registry.RegisterRule(std::move(top_key));
	}
}

} // namespace duckdb
