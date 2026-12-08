#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

namespace duckdb {

void RegisterNativeScanRules(NativeRuleRegistry &registry) {
	NativeRuleDefinition rule;
	rule.name = "scan_filter_pushdown";
	rule.category = NativeRuleClass::EXPLORE;
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.option = OptimizerType::FILTER_PUSHDOWN;
	rule.pattern = MemoPattern::CreateOperatorPattern(
	    LogicalOperatorType::LOGICAL_FILTER, {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_GET)});
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		const auto &filter = context.memo.GetOperatorSnapshot(binding.expression).GetOperator().Cast<LogicalFilter>();
		const auto &get =
		    context.memo.GetOperatorSnapshot(binding.children[0].expression).GetOperator().Cast<LogicalGet>();
		if (filter.expressions.empty() || filter.HasProjectionMap() || filter.HasVolatileExpressions() ||
		    (!get.function.filter_pushdown && !get.function.pushdown_complex_filter)) {
			return false;
		}
		for (auto &expression : filter.expressions) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE) || expression->HasParameter()) {
				return false;
			}
		}
		return true;
	};
	rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto fragment = NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder,
		                                                64, 64, true);
		if (!fragment) {
			return;
		}
		auto &get = fragment->GetPlan()->children[0]->Cast<LogicalGet>();
		optional_ptr<LogicalOperator> source_scan = get;
		auto filters = get.table_filters.Copy();
		auto file_filters = get.extra_info.file_filters;
		auto total_files = get.extra_info.total_files;
		auto filtered_files = get.extra_info.filtered_files;
		FilterPushdown pushdown(context.optimizer, FilterPushdown::ProjectionMode::PRESERVE_COMPUTED_EXPRESSIONS);
		fragment->GetPlan() = pushdown.Rewrite(std::move(fragment->GetPlan()));
		context.budget.CheckInterrupt();
		fragment->GetPlan()->ResolveOperatorTypes();
		if (fragment->GetPlan()->type == LogicalOperatorType::LOGICAL_EMPTY_RESULT) {
			NativeCandidatePlan candidate;
			auto snapshot = NativeOperatorSnapshot::CaptureOperator(std::move(fragment->GetPlan())).snapshot;
			candidate.AddEmptyScanExpression(std::move(snapshot), binding.children[0].expression);
			emit.EmitPlanCandidate(std::move(candidate), fragment->GetOutputMapping());
			return;
		}
		optional_ptr<LogicalOperator> current = *fragment->GetPlan();
		while (current != source_scan) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE) || current->children.size() != 1) {
				return;
			}
			current = *current->children[0];
		}
		if (get.table_filters.Equals(*filters) && get.extra_info.file_filters == file_filters &&
		    get.extra_info.total_files == total_files && get.extra_info.filtered_files == filtered_files) {
			return;
		}
		fragment->GetPlan()->ResolveOperatorTypes();
		auto candidate = fragment->CreateCandidatePlan();
		if (candidate) {
			emit.EmitPlanCandidate(std::move(*candidate), fragment->GetOutputMapping());
		}
	};
	registry.RegisterRule(std::move(rule));
}

} // namespace duckdb
