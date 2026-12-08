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
	vector<reference<const MemoBinding>> pending {binding};
	idx_t nodes = 0;
	while (!pending.empty()) {
		if (!context.budget.TryConsumeWork(SearchWork::GENERATE) || ++nodes > 48) {
			return false;
		}
		auto &current = pending.back().get();
		pending.pop_back();
		if (!current.expression.IsValid()) {
			return false;
		}
		auto &op = context.memo.GetOperatorSnapshot(current.expression).GetOperator();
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
		for (auto &child : current.children) {
			pending.push_back(child);
		}
	}
	return true;
}
} // namespace

void RegisterNativeCompressionRules(NativeRuleRegistry &registry) {
	for (auto type : {LogicalOperatorType::LOGICAL_ORDER_BY, LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
	                  LogicalOperatorType::LOGICAL_COMPARISON_JOIN}) {
		NativeRuleDefinition rule;
		rule.name = "compressed_materialization_" + LogicalOperatorToString(type);
		rule.category = NativeRuleClass::EXPLORE;
		rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
		rule.option = OptimizerType::COMPRESSED_MATERIALIZATION;
		vector<MemoPattern> children {MemoPattern::CreateFilterRegionPattern()};
		if (type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			children.push_back(MemoPattern::CreateFilterRegionPattern());
		}
		rule.pattern = MemoPattern::CreateOperatorPattern(type, std::move(children));
		rule.legal = CompressionBindingIsLegal;
		rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
			statistics_map_t statistics_map;
			NativeStatisticsProvider statistics(context.optimizer.context, context.memo, context.budget);
			auto fragment = NativeRuleFragment::CopyBinding(
			    context.memo, binding, context.budget, context.optimizer.binder, 64, 64, false,
			    [&](const MemoBinding &node, unique_ptr<LogicalOperator> &logical, const vector<idx_t> &positions) {
				    auto view = statistics.GetGroupStatistics(node.group);
				    auto bindings = logical->GetColumnBindings();
				    for (idx_t i = 0; i < positions.size(); i++) {
					    if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
						    return;
					    }
					    auto position = positions[i];
					    auto &column = view.columns[i];
					    if (column.statistics && column.type.EqualsIncludingCollation(logical->types[position])) {
						    statistics_map[bindings[position]] = column.statistics->ToUnique();
					    }
				    }
				    logical->SetEstimatedCardinality(view.GetEstimatedRows());
			    },
			    true);
			if (!fragment || !context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return;
			}
			auto &plan = fragment->GetPlan();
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
		registry.RegisterRule(std::move(rule));
	}
}
} // namespace duckdb
