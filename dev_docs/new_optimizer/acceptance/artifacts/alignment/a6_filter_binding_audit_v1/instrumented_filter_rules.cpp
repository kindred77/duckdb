#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/optimizer/filter_pullup.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/column_lifetime_analyzer.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

namespace duckdb {

struct FilterAudit {
	idx_t legal_calls = 0;
	idx_t generate_calls = 0;
	idx_t legal_work = 0;
	idx_t generate_work = 0;
};
static FilterAudit filter_audit[2];
static void AuditFilterRule(NativeRuleDefinition &rule, idx_t index) {
	auto legal = rule.legal;
	auto generate = rule.generate;
	rule.legal = [legal, index](const MemoBinding &binding, NativeRuleContext &context) {
		auto &audit = filter_audit[index];
		audit.legal_calls++;
		auto before = context.budget.GetConsumedWork();
		auto result = legal(binding, context);
		audit.legal_work += context.budget.GetConsumedWork() - before;
		return result;
	};
	rule.generate = [generate, index](const MemoBinding &binding, NativeRuleContext &context,
	                                  NativeCandidateEmitter &emit) {
		auto &audit = filter_audit[index];
		audit.generate_calls++;
		auto before = context.budget.GetConsumedWork();
		try {
			generate(binding, context, emit);
		} catch (...) {
			audit.generate_work += context.budget.GetConsumedWork() - before;
			throw;
		}
		audit.generate_work += context.budget.GetConsumedWork() - before;
	};
}

namespace {
struct FilterRegionLeaf {
	optional_ptr<LogicalOperator> node;
	LogicalOperatorType type;
	unique_ptr<TableFilterSet> filters;
	string file_filters;
	optional_idx total_files;
	optional_idx filtered_files;
};

bool IsFilterRegionLegal(const MemoBinding &binding, NativeRuleContext &context) {
	vector<pair<reference<const MemoBinding>, idx_t>> pending {{binding, 0}};
	bool has_filter = false;
	bool has_relation = false;
	idx_t nodes = 0;
	while (!pending.empty()) {
		if (!context.budget.TryConsumeWork(SearchWork::GENERATE) || ++nodes > 64) {
			return false;
		}
		auto entry = pending.back();
		pending.pop_back();
		if (!entry.first.get().expression.IsValid() || entry.second >= 48) {
			return false;
		}
		auto &op = context.memo.GetOperatorSnapshot(entry.first.get().expression).GetOperator();
		if (op.HasVolatileExpressions() || op.HasSideEffects()) {
			return false;
		}
		bool parameters = false;
		LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *expression) {
			parameters =
			    parameters || !context.budget.TryConsumeWork(SearchWork::GENERATE) || (*expression)->HasParameter();
		});
		if (parameters) {
			return false;
		}
		has_filter = has_filter || op.type == LogicalOperatorType::LOGICAL_FILTER;
		has_relation =
		    has_relation || op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
		    op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT ||
		    op.type == LogicalOperatorType::LOGICAL_PROJECTION || op.type == LogicalOperatorType::LOGICAL_EXCEPT ||
		    op.type == LogicalOperatorType::LOGICAL_INTERSECT || op.type == LogicalOperatorType::LOGICAL_UNION;
		for (auto &child : entry.first.get().children) {
			pending.emplace_back(child, entry.second + 1);
		}
	}
	return has_filter && has_relation;
}
} // namespace

void RegisterAuditedFilterRules(NativeRuleRegistry &registry) {
	NativeRuleDefinition rule;
	rule.name = "native_relation_filter_pushdown";
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.option = OptimizerType::FILTER_PUSHDOWN;
	rule.pattern = MemoPattern::CreateFilterRegionPattern();
	rule.legal = IsFilterRegionLegal;
	rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto fragment = NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder,
		                                                64, 64, true);
		if (!fragment) {
			return;
		}
		vector<FilterRegionLeaf> leaves;
		idx_t original_cross_products = 0;
		vector<reference<LogicalOperator>> pending {*fragment->GetPlan()};
		while (!pending.empty()) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return;
			}
			auto &op = pending.back().get();
			pending.pop_back();
			original_cross_products += op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
			for (auto &child : op.children) {
				pending.push_back(*child);
			}
			if (!op.children.empty()) {
				continue;
			}
			FilterRegionLeaf leaf;
			leaf.node = op;
			leaf.type = op.type;
			if (op.type == LogicalOperatorType::LOGICAL_GET) {
				auto &get = op.Cast<LogicalGet>();
				leaf.filters = get.table_filters.Copy();
				leaf.file_filters = get.extra_info.file_filters;
				leaf.total_files = get.extra_info.total_files;
				leaf.filtered_files = get.extra_info.filtered_files;
			}
			leaves.push_back(std::move(leaf));
		}
		if (!context.OptimizerDisabled(OptimizerType::FILTER_PULLUP)) {
			FilterPullup pullup(context.optimizer.context);
			fragment->GetPlan() = pullup.Rewrite(std::move(fragment->GetPlan()));
		}
		context.budget.CheckInterrupt();
		FilterPushdown pushdown(context.optimizer, FilterPushdown::ProjectionMode::PRESERVE_COMPUTED_EXPRESSIONS);
		fragment->GetPlan() = pushdown.Rewrite(std::move(fragment->GetPlan()));
		context.budget.CheckInterrupt();
		bool changed = false;
		idx_t remaining_cross_products = 0;
		vector<bool> seen(leaves.size(), false);
		pending = {*fragment->GetPlan()};
		while (!pending.empty()) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return;
			}
			auto &op = pending.back().get();
			pending.pop_back();
			remaining_cross_products += op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
			try {
				NativeOperatorSnapshot::ValidateSupportedOperator(op);
			} catch (NotImplementedException &) {
				return;
			}
			for (auto &child : op.children) {
				pending.push_back(*child);
			}
			if (!op.children.empty()) {
				continue;
			}
			bool found = false;
			for (idx_t i = 0; i < leaves.size(); i++) {
				if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
					return;
				}
				auto &leaf = leaves[i];
				if (leaf.node != optional_ptr<LogicalOperator>(op) || leaf.type != op.type) {
					continue;
				}
				if (seen[i]) {
					return;
				}
				seen[i] = found = true;
				if (leaf.filters) {
					auto &get = op.Cast<LogicalGet>();
					changed = changed || !get.table_filters.Equals(*leaf.filters) ||
					          get.extra_info.file_filters != leaf.file_filters ||
					          get.extra_info.total_files != leaf.total_files ||
					          get.extra_info.filtered_files != leaf.filtered_files;
				}
				break;
			}
			if (!found) {
				return;
			}
		}
		for (auto retained : seen) {
			if (!retained) {
				return;
			}
		}
		changed = changed || remaining_cross_products != original_cross_products;
		if (!changed) {
			return;
		}
		fragment->GetPlan()->ResolveOperatorTypes();
		auto candidate = fragment->CreateCandidatePlan();
		if (candidate) {
			emit.EmitPlanCandidate(std::move(*candidate), fragment->GetOutputMapping());
		}
	};
	AuditFilterRule(rule, 0);
	registry.RegisterRule(std::move(rule));

	NativeRuleDefinition columns;
	columns.name = "native_filter_output_columns";
	columns.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	columns.option = OptimizerType::COLUMN_LIFETIME;
	columns.pattern = MemoPattern::CreateFilterRegionPattern();
	columns.legal = IsFilterRegionLegal;
	columns.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto fragment = NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder,
		                                                64, 64, true);
		if (!fragment) {
			return;
		}
		vector<pair<reference<LogicalFilter>, pair<vector<ProjectionIndex>, bool>>> filters;
		vector<reference<LogicalOperator>> pending {*fragment->GetPlan()};
		while (!pending.empty()) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return;
			}
			auto &op = pending.back().get();
			pending.pop_back();
			if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
				auto &filter = op.Cast<LogicalFilter>();
				filters.emplace_back(filter, make_pair(filter.projection_map, filter.project_none));
			}
			for (auto &child : op.children) {
				pending.emplace_back(*child);
			}
		}
		ColumnLifetimeAnalyzer analyzer(context.optimizer, *fragment->GetPlan(), true, true);
		analyzer.VisitOperator(*fragment->GetPlan());
		context.budget.CheckInterrupt();
		bool changed = false;
		for (auto &filter : filters) {
			changed = changed || filter.first.get().projection_map != filter.second.first ||
			          filter.first.get().project_none != filter.second.second;
		}
		if (!changed) {
			return;
		}
		fragment->GetPlan()->ResolveOperatorTypes();
		auto candidate = fragment->CreateCandidatePlan();
		if (candidate) {
			emit.EmitPlanCandidate(std::move(*candidate), fragment->GetOutputMapping());
		}
	};
	AuditFilterRule(columns, 1);
	registry.RegisterRule(std::move(columns));
}
} // namespace duckdb
