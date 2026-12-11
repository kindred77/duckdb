#include "profile.hpp"
#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/statistics_provider.hpp"
#include "duckdb/optimizer/compressed_materialization.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"

namespace duckdb {
namespace {
bool CompressionBindingIsLegal(const MemoBinding &binding, NativeRuleContext &context) {
	if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
		return false;
	}
	auto &op = context.memo.GetOperatorSnapshot(binding.expression).GetOperator();
	if (op.HasVolatileExpressions() || op.HasSideEffects()) {
		return false;
	}
	bool parameters = false;
	LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *expression) {
		parameters =
		    parameters || !context.budget.TryConsumeWork(SearchWork::GENERATE) || (*expression)->HasParameter();
	});
	return !parameters;
}
} // namespace

void RegisterProfileCompressionRules(NativeRuleRegistry &registry) {
	for (auto type : {LogicalOperatorType::LOGICAL_ORDER_BY, LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
	                  LogicalOperatorType::LOGICAL_COMPARISON_JOIN}) {
		NativeRuleDefinition rule;
		rule.name = "compressed_materialization_" + LogicalOperatorToString(type);
		rule.dependency = NativeRuleDependency::BINDING_STATISTICS;
		rule.option = OptimizerType::COMPRESSED_MATERIALIZATION;
		vector<MemoPattern> children {MemoPattern::CreateGroupPattern()};
		if (type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			children.push_back(MemoPattern::CreateGroupPattern());
		}
		rule.pattern = MemoPattern::CreateOperatorPattern(type, std::move(children));
		rule.legal = CompressionBindingIsLegal;
		rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
			statistics_map_t statistics_map;
			NativeStatisticsProvider statistics(context.optimizer.context, context.memo, context.budget);
			auto fragment = NativeRuleFragment::CopyBinding(context.memo, binding, context.budget,
			                                                context.optimizer.binder, 64, 64, false, {}, true);
			if (!fragment || !context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return;
			}
			auto &plan = fragment->GetPlan();
			for (idx_t child_idx = 0; child_idx < binding.children.size(); child_idx++) {
				auto view = statistics.GetGroupStatistics(binding.children[child_idx].group);
				auto &child = *plan->children[child_idx];
				auto bindings = child.GetColumnBindings();
				if (bindings.size() != view.columns.size()) {
					throw InternalException("Native compression input statistics changed their group layout");
				}
				for (idx_t i = 0; i < bindings.size(); i++) {
					if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
						return;
					}
					auto &column = view.columns[i];
					if (!column.type.EqualsIncludingCollation(child.types[i])) {
						throw InternalException("Native compression input statistics changed their group type");
					}
					if (column.statistics) {
						statistics_map[bindings[i]] = column.statistics->ToUnique();
					}
				}
				child.SetEstimatedCardinality(view.GetEstimatedRows());
			}
			plan->SetEstimatedCardinality(statistics.GetGroupStatistics(binding.group).GetEstimatedRows());
			if (plan->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				auto &aggregate = plan->Cast<LogicalAggregate>();
				aggregate.group_stats.resize(aggregate.groups.size());
				for (idx_t i = 0; i < aggregate.groups.size(); i++) {
					if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
						return;
					}
					auto &key = *aggregate.groups[i];
					if (key.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
						continue;
					}
					auto found = statistics_map.find(key.Cast<BoundColumnRefExpression>().Binding());
					if (found == statistics_map.end()) {
						continue;
					}
					aggregate.group_stats[i] = found->second->ToUnique();
					for (auto &set : aggregate.grouping_sets) {
						if (!set.count(ProjectionIndex(i))) {
							aggregate.group_stats[i]->Set(StatsInfo::CAN_HAVE_NULL_VALUES);
						}
					}
					if (aggregate.grouping_sets.size() > 1) {
						aggregate.group_stats[i]->ResetAdditiveStatistics();
					}
				}
			}
			optional_ptr<LogicalOperator> original = *plan;
			vector<reference<unique_ptr<LogicalOperator>>> ancestors {plan};
			CompressedMaterialization compression(context.optimizer, *plan, ancestors, statistics_map,
			                                      CompressedMaterializationMode::ALL_LEGAL);
			compression.Compress(plan);
			context.budget.CheckInterrupt();
			if (original == optional_ptr<LogicalOperator>(*plan)) {
				return;
			}
			plan->ResolveOperatorTypes();
			auto candidate = fragment->CreateCandidatePlan();
			if (candidate) {
				emit.EmitPlanCandidate(std::move(*candidate), fragment->GetOutputMapping());
			}
		};
		RegisterProfiledRule(registry, std::move(rule));
	}
}
} // namespace duckdb
