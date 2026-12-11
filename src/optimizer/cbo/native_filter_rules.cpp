#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/native_filter_properties.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/optimizer/filter_pullup.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/column_lifetime_analyzer.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

namespace duckdb {
namespace {
struct FilterRegionLeaf {
	optional_ptr<LogicalOperator> node;
	LogicalOperatorType type;
	unique_ptr<TableFilterSet> filters;
	string file_filters;
	optional_idx total_files;
	optional_idx filtered_files;
};

bool IsRegionLegal(const MemoBinding &binding, NativeRuleContext &context) {
	vector<pair<reference<const MemoBinding>, idx_t>> pending {{binding, 0}};
	idx_t nodes = 0;
	while (!pending.empty()) {
		if (!context.budget.TryConsumeWork(SearchWork::GENERATE) || ++nodes > 64) {
			return false;
		}
		auto entry = pending.back();
		pending.pop_back();
		if (entry.second >= 48) {
			return false;
		}
		if (!entry.first.get().expression.IsValid()) {
			if (context.filter_properties && !context.filter_properties->IsRewriteSafe(entry.first.get().group)) {
				return false;
			}
			continue;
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
		for (auto &child : entry.first.get().children) {
			pending.emplace_back(child, entry.second + 1);
		}
	}
	return true;
}
} // namespace

void RegisterNativeFilterRules(NativeRuleRegistry &registry) {
	NativeRuleDefinition rule;
	rule.name = "native_relation_filter_pushdown";
	rule.dependency = NativeRuleDependency::BINDING_FILTER_PROPERTIES;
	rule.option = OptimizerType::FILTER_PUSHDOWN;
	rule.pattern = MemoPattern::CreateFilterLocalPattern();
	rule.filter_inputs = [](const MemoBinding &binding, const Memo &memo) {
		if (memo.GetOperatorSnapshot(binding.expression).GetOperator().type == LogicalOperatorType::LOGICAL_FILTER) {
			return memo.GetChildGroups(binding.expression);
		}
		return vector<GroupId> {};
	};
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		return IsRegionLegal(binding, context);
	};
	rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto fragment = NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder,
		                                                64, 64, true);
		if (!fragment) {
			return;
		}
		bool removed_implied = false;
		auto &original_root = context.memo.GetOperatorSnapshot(binding.expression).GetOperator();
		if (original_root.type == LogicalOperatorType::LOGICAL_FILTER) {
			auto &copied_root = *fragment->GetPlan();
			D_ASSERT(copied_root.type == LogicalOperatorType::LOGICAL_FILTER);
			D_ASSERT(original_root.expressions.size() == copied_root.expressions.size());
			auto input = context.memo.GetChildGroups(binding.expression)[0];
			vector<unique_ptr<Expression>> retained;
			for (idx_t i = 0; i < original_root.expressions.size(); i++) {
				if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
					return;
				}
				auto &predicate = original_root.expressions[i];
				if (!predicate->CanThrow() && !predicate->IsVolatile() && !ExpressionBarrier::Contains(*predicate) &&
				    context.filter_properties->IsFilterImplied(input, *predicate)) {
					removed_implied = true;
				} else {
					retained.push_back(std::move(copied_root.expressions[i]));
				}
			}
			copied_root.expressions = std::move(retained);
		}
		struct OriginalNode {
			optional_ptr<LogicalOperator> node;
			LogicalOperatorType type;
			vector<optional_ptr<LogicalOperator>> children;
			vector<unique_ptr<Expression>> expressions;
			optional<JoinType> join_type;
		};
		vector<OriginalNode> original_nodes;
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
			OriginalNode original;
			original.node = op;
			original.type = op.type;
			for (auto &child : op.children) {
				original.children.emplace_back(*child);
			}
			LogicalOperatorVisitor::EnumerateExpressions(
			    op, [&](const unique_ptr<Expression> *value) { original.expressions.push_back((*value)->Copy()); });
			if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
				original.join_type = op.Cast<LogicalComparisonJoin>().join_type;
			}
			original_nodes.push_back(std::move(original));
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
			vector<reference<unique_ptr<LogicalOperator>>> inputs {fragment->GetPlan()};
			while (!inputs.empty()) {
				if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
					return;
				}
				auto &input = inputs.back().get();
				inputs.pop_back();
				auto group = fragment->GetInputGroup(*input);
				if (group && input->type == LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR) {
					vector<unique_ptr<Expression>> constraints;
					auto bindings = input->GetColumnBindings();
					for (idx_t i = 0; i < bindings.size(); i++) {
						BoundColumnRefExpression column(input->types[i], bindings[i]);
						if (!context.filter_properties->CollectGuaranteedFilters(*group, column, constraints)) {
							return;
						}
					}
					FilterCombiner::DeduplicateFilters(constraints);
					if (!constraints.empty()) {
						auto filter = make_uniq<LogicalFilter>();
						filter->expressions = std::move(constraints);
						filter->children.push_back(std::move(input));
						filter->ResolveOperatorTypes();
						input = std::move(filter);
					}
					continue;
				}
				for (auto &child : input->children) {
					inputs.emplace_back(child);
				}
			}
			FilterPullup pullup(context.optimizer.context);
			fragment->GetPlan() = pullup.Rewrite(std::move(fragment->GetPlan()));
		}
		context.budget.CheckInterrupt();
		FilterPushdown pushdown(context.optimizer, FilterPushdown::ProjectionMode::PRESERVE_COMPUTED_EXPRESSIONS);
		bool properties_complete = true;
		fragment->GetPlan() = pushdown.RewriteWithProperties(
		    std::move(fragment->GetPlan()),
		    [&](LogicalOperator &op, const BoundColumnRefExpression &column, vector<unique_ptr<Expression>> &filters) {
			    auto input = fragment->GetInputGroup(op);
			    if (!input || op.type != LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR) {
				    return false;
			    }
			    properties_complete =
			        context.filter_properties->CollectGuaranteedFilters(*input, column, filters) && properties_complete;
			    return true;
		    },
		    [&](const LogicalOperator &op) -> optional<bool> {
			    auto input = fragment->GetInputGroup(op);
			    if (!input || op.type != LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR) {
				    return nullopt;
			    }
			    return !context.filter_properties->IsRewriteSafe(*input);
		    });
		if (!properties_complete || context.budget.IsExhausted()) {
			return;
		}
		vector<reference<unique_ptr<LogicalOperator>>> cleanup {fragment->GetPlan()};
		while (!cleanup.empty()) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return;
			}
			auto &node = cleanup.back().get();
			cleanup.pop_back();
			if (node->type == LogicalOperatorType::LOGICAL_FILTER && node->children.size() == 1 &&
			    node->children[0]->type == LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR &&
			    !node->Cast<LogicalFilter>().HasProjectionMap()) {
				auto group = fragment->GetInputGroup(*node->children[0]);
				if (group) {
					vector<unique_ptr<Expression>> retained;
					for (auto &filter : node->expressions) {
						if (!context.filter_properties->IsFilterImplied(*group, *filter) &&
						    !context.filter_properties->HasAppliedOptionalFilter(*group, *filter)) {
							retained.push_back(std::move(filter));
						}
					}
					node->expressions = std::move(retained);
					if (node->expressions.empty()) {
						auto input = std::move(node->children[0]);
						node = std::move(input);
					}
				}
			}
			for (auto &child : node->children) {
				cleanup.emplace_back(child);
			}
		}
		context.budget.CheckInterrupt();
		bool changed = removed_implied;
		bool changed_scan = false;
		idx_t remaining_cross_products = 0;
		idx_t remaining_nodes = 0;
		vector<bool> seen(leaves.size(), false);
		pending = {*fragment->GetPlan()};
		while (!pending.empty()) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return;
			}
			auto &op = pending.back().get();
			pending.pop_back();
			remaining_cross_products += op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
			remaining_nodes++;
			optional_ptr<const OriginalNode> original;
			for (auto &entry : original_nodes) {
				if (entry.node.get() == &op) {
					original = entry;
					break;
				}
			}
			if (!original || original->type != op.type || original->children.size() != op.children.size()) {
				changed = true;
			} else {
				for (idx_t i = 0; i < op.children.size(); i++) {
					changed = changed || original->children[i].get() != op.children[i].get();
				}
				idx_t index = 0;
				LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *value) {
					changed = changed || index >= original->expressions.size() ||
					          !original->expressions[index]->Equals(**value);
					index++;
				});
				changed = changed || index != original->expressions.size();
				if (original->join_type && op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
					changed = changed || *original->join_type != op.Cast<LogicalComparisonJoin>().join_type;
				}
			}
			try {
				if (!fragment->GetInputGroup(op) || op.type != LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR) {
					NativeOperatorSnapshot::ValidateSupportedOperator(op);
				}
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
					const bool scan_changed = !get.table_filters.Equals(*leaf.filters) ||
					                          get.extra_info.file_filters != leaf.file_filters ||
					                          get.extra_info.total_files != leaf.total_files ||
					                          get.extra_info.filtered_files != leaf.filtered_files;
					changed_scan = changed_scan || scan_changed;
					changed = changed || scan_changed;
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
		changed =
		    changed || remaining_cross_products != original_cross_products || remaining_nodes != original_nodes.size();
		if (!changed ||
		    (fragment->GetPlan()->children.empty() && fragment->GetInputGroup(*fragment->GetPlan()) && !changed_scan)) {
			return;
		}
		fragment->GetPlan()->ResolveOperatorTypes();
		auto candidate = fragment->CreateCandidatePlan();
		if (candidate) {
			emit.EmitPlanCandidate(std::move(*candidate), fragment->GetOutputMapping());
		}
	};
	registry.RegisterRule(std::move(rule));

	NativeRuleDefinition columns;
	columns.name = "native_filter_output_columns";
	columns.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	columns.option = OptimizerType::COLUMN_LIFETIME;
	columns.pattern = MemoPattern::CreateColumnLifetimePattern();
	columns.promise = [](GroupExpressionId expression, NativeRuleContext &context) {
		auto type = context.memo.GetOperatorSnapshot(expression).GetOperator().type;
		return type == LogicalOperatorType::LOGICAL_PROJECTION ||
		       type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
	};
	columns.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		return IsRegionLegal(binding, context);
	};
	columns.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto fragment = NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder,
		                                                64, 64, true);
		if (!fragment) {
			return;
		}
		vector<pair<reference<LogicalFilter>, bool>> filters;
		vector<pair<reference<vector<ProjectionIndex>>, vector<ProjectionIndex>>> maps;
		vector<reference<LogicalOperator>> pending {*fragment->GetPlan()};
		while (!pending.empty()) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return;
			}
			auto &op = pending.back().get();
			pending.pop_back();
			if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
				auto &filter = op.Cast<LogicalFilter>();
				filters.emplace_back(filter, filter.project_none);
			}
			for (idx_t i = 0; i < op.children.size(); i++) {
				auto projection = LogicalOperatorVisitor::GetProjectionMap(op, i);
				if (projection) {
					maps.emplace_back(*projection, *projection);
				}
				pending.emplace_back(*op.children[i]);
			}
		}
		ColumnLifetimeAnalyzer analyzer(context.optimizer, *fragment->GetPlan(), true, true);
		analyzer.VisitOperator(*fragment->GetPlan());
		context.budget.CheckInterrupt();
		bool changed = false;
		for (auto &filter : filters) {
			changed = changed || filter.first.get().project_none != filter.second;
		}
		for (auto &map : maps) {
			changed = changed || map.first.get() != map.second;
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
	registry.RegisterRule(std::move(columns));
}
} // namespace duckdb
