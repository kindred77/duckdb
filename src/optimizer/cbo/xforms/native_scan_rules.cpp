#include "duckdb/optimizer/expression_heuristics.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/function/table/table_scan.hpp"
#include "duckdb/common/multi_file/table_function_multi_file.hpp"
#include "duckdb/optimizer/partition_filter_statistics.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_helper.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

namespace duckdb {

namespace {
bool ProvesEmptyScan(const MemoBinding &binding, NativeRuleContext &context) {
	if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
		return false;
	}
	auto &statistics = context.GetStatistics();
	// An estimate can suppress a proof attempt, but cannot justify eliminating the scan.
	if (statistics.GetExpressionEstimate(binding.expression).estimated_rows != 0) {
		return false;
	}
	auto &get = context.memo.GetOperatorSnapshot(binding.expression).GetOperator().Cast<LogicalGet>();
	if (!TableScanFunction::SupportsBindDataCopy(get.function)) {
		if (!get.bind_data || get.bind_data->SupportStatementCache() || get.has_pushed_projection ||
		    get.extra_info.sample_options || !get.scan_partition_indices.empty() || get.row_group_order_options ||
		    context.memo.HasMergedScan(binding.expression) ||
		    !context.memo.GetChildGroups(binding.expression).empty() ||
		    !TableFunctionMultiFileWrapper::SupportsBindDataCopy(get.function, *get.bind_data)) {
			return false;
		}
		for (auto &entry : get.table_filters.ColumnFilters()) {
			auto &filter = ExpressionFilter::GetExpressionFilter(entry.Filter(), "ProvesEmptyScan");
			if ((!BoundComparisonExpression::IsComparison(*filter.expr) &&
			     filter.expr->GetExpressionType() != ExpressionType::COMPARE_BETWEEN) ||
			    filter.expr->HasParameter() || filter.expr->IsVolatile() || filter.expr->CanThrow()) {
				return false;
			}
		}
		// A bound below one requires exact counts and exclusion of every nonempty row group.
		auto &snapshot = context.memo.GetOperatorSnapshot(binding.expression);
		ScanStatisticsInput input {get, snapshot.GetOutputBindings(), get.bind_data.get(), nullptr};
		auto bound = PartitionFilterStatistics::EstimateScanBound(input, context.optimizer.context, 1, 1024,
		                                                          [&]() { context.budget.RecordMandatoryWork(); });
		return bound.IsValid() && bound.GetIndex() == 0;
	}
	const auto view = statistics.GetExpressionStatistics(binding.expression);
	for (auto &entry : get.table_filters.ColumnFilters()) {
		context.budget.CheckInterrupt();
		const auto &filter = ExpressionFilter::GetExpressionFilter(entry.Filter(), "ProvesEmptyScan");
		if (filter.expr->HasParameter() || ExpressionFilter::IsOptionalExpression(*filter.expr)) {
			continue;
		}
		auto column = view.relation.GetColumnStats(ColumnBinding(get.table_index, entry.GetIndex()));
		if (!column || !column->base_stats) {
			continue;
		}
		auto proof = ExpressionFilter::CheckRowStatistics(context.optimizer.context, *filter.expr, *column->base_stats);
		if (proof == FilterPropagateResult::FILTER_ALWAYS_FALSE ||
		    proof == FilterPropagateResult::FILTER_FALSE_OR_NULL) {
			return true;
		}
	}
	return false;
}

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
				if (plan->type == LogicalOperatorType::LOGICAL_FILTER &&
				    !context.OptimizerDisabled(OptimizerType::REORDER_FILTER)) {
					ExpressionHeuristics(context.optimizer).ReorderLocal(*plan);
				}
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
	registry.RegisterBuiltin(std::move(rule));

	NativeRuleDefinition empty;
	empty.name = "scan_statistics_empty";
	empty.dependency = NativeRuleDependency::BINDING_STATISTICS;
	empty.option = OptimizerType::STATISTICS_PROPAGATION;
	empty.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_GET);
	empty.root_predicate = [](const LogicalOperator &op) {
		auto &get = op.Cast<LogicalGet>();
		return !get.dynamic_filters && !get.at_clause && get.table_filters.ColumnFilterCount() != 0 &&
		       (TableScanFunction::SupportsBindDataCopy(get.function) ||
		        (get.function.get_partition_stats_bounded && get.table_filters.ColumnFilterCount() <= 2 &&
		         !get.table_filters.HasMultiColumnFilters()));
	};
	empty.legal = ProvesEmptyScan;
	empty.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		const auto &scan = context.memo.GetOperatorSnapshot(binding.expression);
		auto result = make_uniq<LogicalEmptyResult>(scan.GetOperator().types, scan.GetOutputBindings());
		result->ResolveOperatorTypes();
		NativeCandidatePlan candidate;
		candidate.AddEmptyScanExpression(NativeOperatorSnapshot::CaptureOperator(std::move(result)).snapshot,
		                                 binding.expression);
		auto mapping = context.memo.GetGroupSlotMapping(context.memo.GetExpressionGroup(binding.expression),
		                                                binding.group, [&]() { context.budget.CheckInterrupt(); });
		emit.EmitPlanCandidate(std::move(candidate), std::move(mapping));
	};
	registry.RegisterBuiltin(std::move(empty));
}

} // namespace duckdb
