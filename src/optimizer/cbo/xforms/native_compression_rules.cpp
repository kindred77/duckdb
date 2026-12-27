#include "compression_rules.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/optimizer/compressed_materialization.hpp"
#include "duckdb/function/scalar/compressed_materialization_utils.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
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

// A single outer encoder defines the representation for all branches, including NULL.
bool EncodeCaseConstants(ClientContext &context, unique_ptr<Expression> &key,
                         optional_ptr<LogicalProjection> projection = nullptr) {
	if (key->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION || !CMUtils::CompressesInput(*key)) {
		return false;
	}
	auto &encoder = key->Cast<BoundFunctionExpression>();
	auto &args = encoder.GetChildrenMutable();
	if (args.size() != 1) {
		return false;
	}
	if (projection && (args[0]->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
	                   args[0]->Cast<BoundColumnRefExpression>().Binding() !=
	                       ColumnBinding(projection->table_index, ProjectionIndex(0)))) {
		return false;
	}
	auto &input = projection ? projection->expressions.front() : args[0];
	if (input->GetExpressionClass() != ExpressionClass::BOUND_CASE ||
	    input->GetReturnType().id() != LogicalTypeId::VARCHAR) {
		return false;
	}
	auto &branch = input->Cast<BoundCaseExpression>();
	if (branch.CaseChecks().size() > 16 || branch.Else().GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		return false;
	}
	for (auto &check : branch.CaseChecks()) {
		if (check.then_expr->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			return false;
		}
	}
	auto result = std::move(input);
	auto encode = [&](unique_ptr<Expression> &value) {
		args[0] = std::move(value);
		value = make_uniq<BoundConstantExpression>(ExpressionExecutor::EvaluateScalar(context, encoder));
	};
	for (auto &check : branch.CaseChecksMutable()) {
		encode(check.then_expr);
	}
	encode(branch.ElseMutable());
	result->SetReturnType(encoder.GetReturnType());
	key = std::move(result);
	return true;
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
	idx_t encoded = 0;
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
			if (plan->type == LogicalOperatorType::LOGICAL_PROJECTION &&
			    plan->children[0]->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				auto &keys = plan->children[0]->Cast<LogicalAggregate>().groups;
				for (; encoded < keys.size(); encoded++) {
					if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
						return;
					}
					EncodeCaseConstants(context.optimizer.context, keys[encoded]);
				}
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

bool FoldProjectedCaseEncoding(ClientContext &context, LogicalOperator &op) {
	if (op.type != LogicalOperatorType::LOGICAL_PROJECTION || op.expressions.size() != 1 || op.children.size() != 1 ||
	    op.children.front()->type != LogicalOperatorType::LOGICAL_PROJECTION) {
		return false;
	}
	// Both projections have one output, so no other consumer needs the original string.
	auto &child = op.children.front()->Cast<LogicalProjection>();
	if (child.expressions.size() == 1 && child.children.size() == 1 &&
	    EncodeCaseConstants(context, op.expressions.front(), child)) {
		auto input = std::move(child.children.front());
		op.children.front() = std::move(input);
		return true;
	}
	return false;
}

void RegisterNativeCompressionRules(NativeRuleRegistry &registry) {
	for (auto type : {LogicalOperatorType::LOGICAL_ORDER_BY, LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
	                  LogicalOperatorType::LOGICAL_COMPARISON_JOIN}) {
		NativeRuleDefinition rule;
		rule.name = "compressed_materialization_" + LogicalOperatorToString(type);
		rule.dependency = NativeRuleDependency::BINDING_STATISTICS;
		rule.stage_independent = true;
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

	NativeRuleDefinition fold;
	fold.name = "fold_projected_case_encoding";
	fold.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	fold.option = OptimizerType::COMPRESSED_MATERIALIZATION;
	const auto project = LogicalOperatorType::LOGICAL_PROJECTION;
	fold.pattern = MemoPattern::CreateOperatorPattern(
	    project, {MemoPattern::CreateOperatorPattern(project, {MemoPattern::CreateGroupPattern()})});
	fold.root_predicate = [](const LogicalOperator &op) {
		return op.expressions.size() == 1 && CMUtils::CompressesInput(*op.expressions.front());
	};
	fold.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		auto &input = binding.children.front();
		auto &child = context.memo.GetOperatorSnapshot(input.expression).GetOperator();
		return child.expressions.size() == 1 &&
		       child.expressions.front()->GetExpressionClass() == ExpressionClass::BOUND_CASE &&
		       CompressionBindingIsLegal(input, context);
	};
	fold.generate = CreateFrozenFragmentGenerator(
	    [](Optimizer &optimizer, unique_ptr<LogicalOperator> &plan) {
		    if (!FoldProjectedCaseEncoding(optimizer.context, *plan)) {
			    return false;
		    }
		    plan->ResolveOperatorTypes();
		    return true;
	    },
	    3, 3);
	registry.RegisterBuiltin(std::move(fold));
}
} // namespace duckdb
