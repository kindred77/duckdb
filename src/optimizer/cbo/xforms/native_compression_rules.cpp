#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/optimizer/compressed_materialization.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"

namespace duckdb {
namespace {
bool CompressionBindingIsLegal(const MemoBinding &binding, NativeRuleContext &context) {
	if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
		return false;
	}
	// The snapshot resumes at the next unchecked root. Charge binding entry only once.
	auto check = [expression = binding.expression](NativeRuleContext &ctx) {
		const auto &snapshot = ctx.memo.GetOperatorSnapshot(expression);
		return snapshot.IsLocalRewriteSafe([&]() { return ctx.budget.TryConsumeWork(SearchWork::GENERATE); });
	};
	const bool legal = check(context);
	if (context.resume_legal && (legal || context.budget.IsExhausted())) {
		*context.resume_legal = std::move(check);
	}
	return legal;
}

struct CompressionGeneration {
	NativeRuleFragment::CopyProgress copy;
	unique_ptr<NativeRuleFragment> fragment;
	statistics_map_t statistics_map;
	optional<NativeStatisticsColumns> view;
	vector<ColumnBinding> bindings;
	idx_t input = 0;
	idx_t column = 0;
	idx_t group = 0;
	idx_t grouping_set = 0;
	bool group_started = false;
	bool prepared = false;
	optional<CompressedMaterialization::Progress> projection;
	bool compressed = false;
	optional<NativeCandidatePlan> candidate;
	vector<idx_t> output_mapping;

	bool PrepareInputs(const MemoBinding &binding, NativeRuleContext &context, LogicalOperator &plan) {
		auto &statistics = context.GetStatistics();
		for (; input < binding.children.size(); input++) {
			auto &child = *plan.children[input];
			if (!view) {
				view.emplace(statistics.GetGroupColumns(binding.children[input].group));
				bindings = child.GetColumnBindings();
				if (bindings.size() != view->GetColumnCount()) {
					throw InternalException("Native compression input statistics changed their group layout");
				}
			}
			for (; column < bindings.size(); column++) {
				if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				const auto &metadata = view->GetColumn(column);
				if (!metadata.type.EqualsIncludingCollation(child.types[column])) {
					throw InternalException("Native compression input statistics changed their group type");
				}
				if (metadata.statistics) {
					statistics_map[bindings[column]] = metadata.statistics->ToUnique();
				}
			}
			child.SetEstimatedCardinality(view->estimated_rows);
			view = nullopt;
			column = 0;
		}
		plan.SetEstimatedCardinality(
		    statistics.GetExpressionEstimate(context.memo.GetRepresentativeExpressionId(binding.group)).estimated_rows);
		return true;
	}

	optional<NativeStatisticsView> output;

	bool PrepareGroups(LogicalAggregate &aggregate, GroupExpressionId expression, NativeRuleContext &context) {
		auto &budget = context.budget;
		aggregate.group_stats.resize(aggregate.groups.size());
		for (; group < aggregate.groups.size(); group++) {
			auto &stats = aggregate.group_stats[group];
			if (!group_started) {
				if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				auto &key = *aggregate.groups[group];
				if (key.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
					if (key.GetReturnType().id() == LogicalTypeId::VARCHAR) {
						// A computed key has no input slot. Its bounds belong to this aggregate's output.
						if (!output) {
							output = context.GetStatistics().GetExpressionStatistics(expression);
						}
						auto &column_stats = output->columns.at(group).statistics;
						if (column_stats && column_stats->GetType().EqualsIncludingCollation(key.GetReturnType())) {
							stats = column_stats->ToUnique();
						}
					}
					continue;
				}
				auto found = statistics_map.find(key.Cast<BoundColumnRefExpression>().Binding());
				if (found == statistics_map.end()) {
					continue;
				}
				stats = found->second->ToUnique();
				group_started = true;
			}
			for (; grouping_set < aggregate.grouping_sets.size(); grouping_set++) {
				if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				if (!aggregate.grouping_sets[grouping_set].count(ProjectionIndex(group))) {
					stats->Set(StatsInfo::CAN_HAVE_NULL_VALUES);
					break;
				}
			}
			group_started = false;
			grouping_set = 0;
			if (aggregate.grouping_sets.size() > 1) {
				stats->ResetAdditiveStatistics();
			}
		}
		return true;
	}

	void operator()(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		if (!candidate) {
			if (!fragment) {
				fragment = NativeRuleFragment::ResumeBindingCopy(context.memo, binding, context.budget,
				                                                 context.optimizer.binder, copy, true, 64, 64);
				if (!fragment) {
					return;
				}
			}
			auto &plan = fragment->GetPlan();
			if (!prepared) {
				if ((!input && !view && !context.budget.TryConsumeWork(SearchWork::GENERATE)) ||
				    !PrepareInputs(binding, context, *plan)) {
					return;
				}
				prepared = true;
			}
			if (!compressed) {
				if (!projection) {
					if (plan->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY &&
					    !PrepareGroups(plan->Cast<LogicalAggregate>(), binding.expression, context)) {
						return;
					}
					projection.emplace();
				}
				optional_ptr<LogicalOperator> original = *plan;
				vector<reference<unique_ptr<LogicalOperator>>> ancestors {plan};
				CompressedMaterialization compression(context.optimizer, *plan, ancestors, statistics_map,
				                                      CompressedMaterializationMode::ALL_LEGAL);
				if (!compression.Resume(plan, *projection,
				                        [&]() { return context.budget.TryConsumeWork(SearchWork::GENERATE); })) {
					return;
				}
				projection = nullopt;
				context.budget.CheckInterrupt();
				if (original == optional_ptr<LogicalOperator>(*plan)) {
					return;
				}
				plan->ResolveOperatorTypes();
				output_mapping = fragment->GetOutputMapping();
				compressed = true;
			}
			candidate = fragment->ResumeCandidateCapture();
			if (!candidate) {
				return;
			}
			fragment.reset();
		}
		emit.TryEmitPreparedPlan(*candidate, output_mapping);
	}
};
} // namespace

void RegisterNativeCompressionRules(NativeRuleRegistry &registry) {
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
		if (type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			rule.root_predicate = [](const LogicalOperator &op) {
				return !op.Cast<LogicalAggregate>().groups.empty();
			};
		}
		rule.legal = CompressionBindingIsLegal;
		rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
			CompressionGeneration generation;
			generation(binding, context, emit);
			if (context.budget.IsExhausted()) {
				auto saved = make_shared_ptr<CompressionGeneration>(std::move(generation));
				emit.Suspend([saved](const MemoBinding &next, NativeRuleContext &ctx, NativeCandidateEmitter &out) {
					(*saved)(next, ctx, out);
				});
			}
		};
		registry.RegisterBuiltin(std::move(rule));
	}
}
} // namespace duckdb
