#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/optimizer/partial_aggregate_pushdown.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"

namespace duckdb {

void RegisterNativeAggregateRules(NativeRuleRegistry &registry) {
	NativeRuleDefinition rule;
	rule.name = "single_side_aggregate_pushdown";
	rule.category = NativeRuleClass::EXPLORE;
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.option = OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN;
	auto scan = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_GET);
	auto join = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_COMPARISON_JOIN, {scan, scan});
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY, {join});
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		auto &op = context.memo.GetOperatorSnapshot(binding.expression).GetOperator();
		auto &aggregate = op.Cast<LogicalAggregate>();
		return !aggregate.preserve_input_order && !aggregate.groups.empty() && !aggregate.expressions.empty() &&
		       !op.HasVolatileExpressions();
	};
	rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto fragment = NativeRuleFragment::CopyBinding(context.memo, binding, context.budget);
		if (!fragment) {
			return;
		}
		PartialAggregatePushdown generator(context.optimizer);
		if (!generator.TryGenerateSingleSideCandidate(fragment->GetPlan())) {
			return;
		}
		auto plan = fragment->CreateCandidatePlan();
		if (plan) {
			emit.EmitPlanCandidate(std::move(*plan), fragment->GetOutputMapping());
		}
	};
	registry.RegisterRule(std::move(rule));
}

} // namespace duckdb
