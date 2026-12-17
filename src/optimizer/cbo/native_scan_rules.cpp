#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

namespace duckdb {

namespace {
struct ScanPushdownGeneration {
	NativeRuleFragment::CopyProgress copy;
	unique_ptr<NativeRuleFragment> fragment;
	optional<NativeCandidatePlan> candidate;
	vector<idx_t> mapping;

	void Run(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		if (!candidate) {
			if (!fragment) {
				fragment = NativeRuleFragment::ResumeBindingCopy(context.memo, binding, context.budget,
				                                                 context.optimizer.binder, copy, false, 64, 64, true);
				if (!fragment) {
					return;
				}
				mapping = fragment->GetOutputMapping();
				FilterPushdown pushdown(context.optimizer,
				                        FilterPushdown::ProjectionMode::PRESERVE_COMPUTED_EXPRESSIONS);
				auto &plan = fragment->GetPlan();
				plan = pushdown.Rewrite(std::move(plan));
				context.budget.CheckInterrupt();
				plan->ResolveOperatorTypes();
				if (plan->type == LogicalOperatorType::LOGICAL_EMPTY_RESULT) {
					auto snapshot = NativeOperatorSnapshot::CaptureOperator(std::move(plan)).snapshot;
					candidate.emplace();
					candidate->AddEmptyScanExpression(std::move(snapshot), binding.children[0].expression);
				}
			}
			if (!candidate) {
				candidate = fragment->ResumeScanPushdownCapture();
				if (!candidate) {
					return;
				}
			}
			fragment.reset();
		}
		emit.TryEmitPreparedPlan(*candidate, mapping);
	}
};
} // namespace

void RegisterNativeScanRules(NativeRuleRegistry &registry) {
	NativeRuleDefinition rule;
	rule.name = "scan_filter_pushdown";
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.option = OptimizerType::FILTER_PUSHDOWN;
	rule.pattern = MemoPattern::CreateOperatorPattern(
	    LogicalOperatorType::LOGICAL_FILTER, {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_GET)});
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		const auto &snapshot = context.memo.GetOperatorSnapshot(binding.expression);
		const auto &filter = snapshot.GetOperator().Cast<LogicalFilter>();
		const auto &get =
		    context.memo.GetOperatorSnapshot(binding.children[0].expression).GetOperator().Cast<LogicalGet>();
		return !filter.expressions.empty() && !filter.HasProjectionMap() &&
		       (get.function.filter_pushdown || get.function.pushdown_complex_filter) &&
		       snapshot.IsLocalRewriteSafe([&]() { return context.budget.TryConsumeWork(SearchWork::GENERATE); });
	};
	rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		ScanPushdownGeneration generation;
		generation.Run(binding, context, emit);
		if (context.budget.IsExhausted()) {
			auto saved = make_shared_ptr<ScanPushdownGeneration>(std::move(generation));
			emit.Suspend([saved](const MemoBinding &next, NativeRuleContext &ctx, NativeCandidateEmitter &out) {
				saved->Run(next, ctx, out);
			});
		}
	};
	registry.RegisterRule(std::move(rule));
}

} // namespace duckdb
