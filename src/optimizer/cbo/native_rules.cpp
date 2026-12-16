#include "duckdb/optimizer/row_number_rewriter.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/cbo/statistics_provider.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/memo_expression_handle.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/column_binding_map.hpp"

#include <algorithm>
#include <iterator>
#include "duckdb/optimizer/partial_aggregate_pushdown.hpp"
#include "duckdb/optimizer/aggregate_function_rewriter.hpp"
#include "duckdb/optimizer/common_aggregate_optimizer.hpp"
#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/planner/expression_nullability.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/optimizer/remove_redundant_order.hpp"
#include "duckdb/optimizer/remove_unused_columns.hpp"
#include "duckdb/optimizer/multi_stage_aggregate_rewriter.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/optimizer/set_operation_aggregate.hpp"

namespace duckdb {

namespace {
struct RowNumberGenerationExhausted {};
struct AggregateGenerationExhausted {};

void ValidateAggregateShape(const LogicalOperator &root, NativeRuleContext &context,
                            const std::function<void()> &checkpoint) {
	vector<pair<reference<const LogicalOperator>, idx_t>> pending {{root, 0}};
	idx_t nodes = 0;
	while (!pending.empty()) {
		checkpoint();
		auto entry = pending.back();
		pending.pop_back();
		if (entry.second >= context.memo.GetMaximumDepth() || ++nodes > context.memo.GetMaximumNodes()) {
			throw AggregateGenerationExhausted();
		}
		for (auto &child : entry.first.get().children) {
			pending.emplace_back(*child, entry.second + 1);
		}
	}
}

bool AggregateMatchPreservesEvaluation(const MemoBinding &binding, NativeRuleContext &context) {
	vector<reference<const MemoBinding>> pending {binding};
	while (!pending.empty()) {
		if (!context.budget.TryConsumeWork(SearchWork::MATCH)) {
			return false;
		}
		auto &node = pending.back().get();
		pending.pop_back();
		if (node.expression.IsValid() &&
		    context.memo.GetOperatorSnapshot(node.expression).RequiresSeparateEvaluation()) {
			return false;
		}
		for (auto &child : node.children) {
			pending.push_back(child);
		}
	}
	return true;
}

idx_t CountAggregateOutputSlots(const LogicalOperator &root, const std::function<void()> &checkpoint) {
	idx_t result = 0;
	vector<reference<const LogicalOperator>> pending {root};
	while (!pending.empty()) {
		checkpoint();
		auto &node = pending.back().get();
		pending.pop_back();
		if (node.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY ||
		    node.type == LogicalOperatorType::LOGICAL_PROJECTION) {
			result += node.expressions.size();
		}
		for (auto &child : node.children) {
			pending.push_back(*child);
		}
	}
	return result;
}

NotNullExpressionAnalyzer::InputProof AggregateInputProof(NativeRuleContext &context, NativeRuleFragment &fragment,
                                                          const std::function<void()> &checkpoint) {
	return [&context, &fragment, checkpoint](const LogicalOperator &input, const BoundColumnRefExpression &column) {
		auto boundary = fragment.GetInputGroup(input);
		if (!boundary) {
			return false;
		}
		auto &memo = context.memo;
		auto group = *boundary;
		auto expression = memo.GetRepresentativeExpressionId(group);
		if (memo.GetOperatorSnapshot(expression).GetOperator().type != LogicalOperatorType::LOGICAL_CTE_REF) {
			return false;
		}
		auto &bindings = memo.GetOriginalOutputBindings(group);
		idx_t slot = 0;
		while (slot < bindings.size() && bindings[slot] != column.Binding()) {
			checkpoint();
			slot++;
		}
		if (slot == bindings.size()) {
			return false;
		}
		// Follow only direct aliases. A join, computed value or unknown producer cannot prove non-nullability.
		for (idx_t depth = 0; depth < memo.GetMaximumDepth(); depth++) {
			checkpoint();
			expression = memo.GetRepresentativeExpressionId(group);
			auto &snapshot = memo.GetOperatorSnapshot(expression);
			auto &op = snapshot.GetOperator();
			auto mapping = memo.GetSlotMapping(group, memo.GetExpressionGroup(expression), checkpoint);
			if (slot >= mapping.GetColumnCount()) {
				return false;
			}
			slot = mapping.GetTarget(slot);
			if (!op.types.at(slot).EqualsIncludingCollation(column.GetReturnType())) {
				return false;
			}
			if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
				auto &ref = op.Cast<LogicalCTERef>();
				if (ref.is_recurring || ref.correlated_columns) {
					return false;
				}
				group = context.GetStatistics().GetCTEProducerGroup(expression);
				continue;
			}
			if (op.type == LogicalOperatorType::LOGICAL_GET) {
				BoundColumnRefExpression source(op.types[slot], snapshot.GetOutputBindings().at(slot));
				return NotNullExpressionAnalyzer::IsScanColumnNotNull(context.optimizer.context, op.Cast<LogicalGet>(),
				                                                      source, false);
			}
			if (op.type != LogicalOperatorType::LOGICAL_PROJECTION) {
				return false;
			}
			auto &value = *op.expressions.at(slot);
			if (value.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				return false;
			}
			auto &alias = value.Cast<BoundColumnRefExpression>();
			if (alias.Depth()) {
				return false;
			}
			auto &child = snapshot.GetChildOutputBindings().at(0);
			slot = 0;
			while (slot < child.size() && child[slot] != alias.Binding()) {
				checkpoint();
				slot++;
			}
			if (slot == child.size()) {
				return false;
			}
			group = memo.GetChildGroups(expression).at(0);
		}
		return false;
	};
}

void GenerateAggregateFunctions(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit,
                                bool input_context) {
	auto fragment = NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder,
	                                                context.memo.GetMaximumNodes(), context.memo.GetMaximumDepth());
	if (!fragment) {
		return;
	}
	auto checkpoint = [&]() {
		if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
			throw AggregateGenerationExhausted();
		}
	};
	try {
		AggregateFunctionRewriter generator(context.optimizer);
		NotNullExpressionAnalyzer::InputProof proof;
		if (input_context && !context.OptimizerDisabled(OptimizerType::STATISTICS_PROPAGATION)) {
			proof = AggregateInputProof(context, *fragment, checkpoint);
		}
		generator.Optimize(
		    fragment->GetPlan(), checkpoint, [&](OptimizerType type) { return context.OptimizerDisabled(type); },
		    std::move(proof));
		ValidateAggregateShape(*fragment->GetPlan(), context, checkpoint);
		if (input_context && !context.OptimizerDisabled(OptimizerType::REDUNDANT_ORDER)) {
			RemoveRedundantOrder order;
			order.Optimize(fragment->GetPlan());
		}
		context.budget.CheckInterrupt();
		fragment->GetPlan()->ResolveOperatorTypes();
		auto plan = fragment->CreateCandidatePlan();
		if (plan) {
			emit.EmitPlanCandidate(std::move(*plan), fragment->GetOutputMapping());
		}
	} catch (const AggregateGenerationExhausted &) {
	}
}
} // namespace

void RegisterNativeRowNumberRules(NativeRuleRegistry &registry) {
	NativeRuleDefinition rule;
	rule.name = "native_row_number_scan";
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.option = OptimizerType::ROW_NUMBER_REWRITER;
	rule.pattern = MemoPattern::CreateOperatorPattern(
	    LogicalOperatorType::LOGICAL_WINDOW, {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_GET)});
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		return RowNumberRewriter::CanRewrite(
		    context.memo.GetOperatorSnapshot(binding.expression).GetOperator().Cast<LogicalWindow>(),
		    context.memo.GetOperatorSnapshot(binding.children[0].expression).GetOperator().Cast<LogicalGet>());
	};
	rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto checkpoint = [&]() {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				throw RowNumberGenerationExhausted();
			}
		};
		try {
			auto candidate = NativeCandidatePlan::CreateRowNumberScan(
			    context.memo, binding.expression, binding.children[0].expression,
			    context.optimizer.binder.GenerateTableIndex(), checkpoint);
			if (candidate) {
				auto mapping = context.memo.GetGroupSlotMapping(context.memo.GetExpressionGroup(binding.expression),
				                                                binding.group, checkpoint);
				emit.EmitPlanCandidate(std::move(*candidate), std::move(mapping));
			}
		} catch (const RowNumberGenerationExhausted &) {
		}
	};
	registry.RegisterRule(std::move(rule));
}

namespace {

struct CommonSubExpressionGenerationStopped {};

void ChargeCommonExpressionCopy(const Expression &expression, const std::function<void()> &checkpoint) {
	checkpoint();
	ExpressionIterator::EnumerateChildren(
	    expression, [&](const Expression &child) { ChargeCommonExpressionCopy(child, checkpoint); });
}

//! Keep selected occurrence paths disjoint so each shared slot can be evaluated against the original input.
map<vector<idx_t>, idx_t> SelectSharedOccurrences(const vector<CommonSubExpression> &expressions,
                                                  const std::function<void()> &checkpoint) {
	// A budget stop during sorting or selection must leave the completed analysis intact.
	vector<idx_t> order;
	for (idx_t i = 0; i < expressions.size(); i++) {
		checkpoint();
		order.push_back(i);
	}
	std::sort(order.begin(), order.end(), [&](idx_t left, idx_t right) {
		const auto &a = expressions[left];
		const auto &b = expressions[right];
		checkpoint();
		if (a.node_count != b.node_count) {
			return a.node_count > b.node_count;
		}
		return a.occurrences.front() < b.occurrences.front();
	});
	map<vector<idx_t>, idx_t> selected;
	auto covered = [&](const vector<idx_t> &path) {
		auto previous = selected.upper_bound(path);
		if (previous == selected.begin()) {
			return false;
		}
		const auto &prefix = std::prev(previous)->first;
		return prefix.size() <= path.size() && std::equal(prefix.begin(), prefix.end(), path.begin());
	};
	for (auto i : order) {
		const auto &occurrences = expressions[i].occurrences;
		const auto &conditional = expressions[i].conditional_occurrences;
		checkpoint();
		optional_idx first;
		if (!covered(occurrences.front())) {
			first = 0;
		} else if (occurrences.size() == 2) {
			continue;
		}
		bool shared = false;
		for (idx_t j = 1; j < occurrences.size(); j++) {
			checkpoint();
			if (covered(occurrences[j])) {
				continue;
			}
			if (!first.IsValid()) {
				// A covered occurrence cannot justify moving a short-circuited expression into an eager slot.
				if (!std::binary_search(conditional.begin(), conditional.end(), j)) {
					first = j;
				}
				continue;
			}
			if (!shared) {
				checkpoint();
				selected.emplace(occurrences[first.GetIndex()], i);
				shared = true;
			}
			checkpoint();
			selected.emplace(occurrences[j], i);
		}
	}
	return selected;
}

struct CommonProjectionState {
	TableIndex index;
	vector<ProjectionIndex> class_slots;
	column_binding_map_t<ProjectionIndex> passthrough;
	vector<unique_ptr<Expression>> expressions;
	vector<unique_ptr<Expression>> rewritten;
	idx_t checked_inputs = 0;
};

class CommonExpressionProjection {
public:
	CommonExpressionProjection(CommonProjectionState &state, const vector<ColumnBinding> &bindings,
	                           const vector<LogicalType> &types, const map<vector<idx_t>, idx_t> &occurrences,
	                           const CommonSubExpressionAnalysis &analysis, const std::function<void()> &checkpoint)
	    : index(state.index), input_types(types), occurrences(occurrences), class_slots(state.class_slots),
	      filter_sources(analysis.inline_filter_sources), checkpoint(checkpoint), input_slots(analysis.input_slots),
	      passthrough(state.passthrough), expressions(state.expressions) {
		for (const auto &filter : filter_sources) {
			checkpoint();
			rewritten_filters.emplace(filter.second, nullptr);
		}
		if (input_slots.size() == bindings.size()) {
			return;
		}
		for (auto &i = state.checked_inputs; i < bindings.size(); i++) {
			checkpoint();
			const auto first = input_slots.at(bindings[i]);
			if (i != first && !types[i].EqualsIncludingCollation(types[first])) {
				throw CommonSubExpressionGenerationStopped();
			}
		}
	}

	void RewriteRoot(unique_ptr<Expression> &expression, idx_t root_index) {
		path = {root_index};
		const auto name = expression->GetName();
		RewriteExpression(expression);
		if (expression->GetName() != name) {
			expression->SetAlias(name);
		}
	}

	unique_ptr<LogicalProjection> Finish() {
		auto projection = make_uniq<LogicalProjection>(index, std::move(expressions));
		projection->ResolveOperatorTypesFromChildren();
		return projection;
	}

private:
	void RewriteExpression(unique_ptr<Expression> &expression) {
		checkpoint();
		auto source = filter_sources.find(path);
		if (source != filter_sources.end()) {
			auto rewritten = rewritten_filters.at(source->second);
			if (!rewritten) {
				throw InternalException("Missing rewritten source for a shared aggregate filter");
			}
			ChargeCommonExpressionCopy(*rewritten, checkpoint);
			expression = rewritten->Copy();
			return;
		}
		RewriteValue(expression);
		auto filter = rewritten_filters.find(path);
		if (filter != rewritten_filters.end()) {
			filter->second = *expression;
		}
	}

	void RewriteValue(unique_ptr<Expression> &expression) {
		auto selected = occurrences.find(path);
		if (selected != occurrences.end()) {
			auto &slot = class_slots.at(selected->second);
			const auto alias = expression->GetAlias();
			const auto type = expression->GetReturnType();
			if (!slot.IsValid()) {
				slot = ColumnBinding::PushExpression(expressions, std::move(expression));
			}
			expression = make_uniq<BoundColumnRefExpression>(alias, type, ColumnBinding(index, slot));
			return;
		}
		if (expression->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
			auto &column = expression->Cast<BoundColumnRefExpression>();
			auto input = input_slots.find(column.Binding());
			if (column.Depth() || input == input_slots.end()) {
				throw CommonSubExpressionGenerationStopped();
			}
			auto slot = passthrough.find(column.Binding());
			if (slot == passthrough.end()) {
				auto ref = make_uniq<BoundColumnRefExpression>(input_types.at(input->second), column.Binding());
				auto column_index = ColumnBinding::PushExpression(expressions, std::move(ref));
				slot = passthrough.emplace(column.Binding(), column_index).first;
			}
			expression = column.WithBinding(ColumnBinding(index, slot->second));
			return;
		}
		idx_t child_index = 0;
		ExpressionIterator::EnumerateChildren(*expression, [&](unique_ptr<Expression> &child) {
			path.push_back(child_index++);
			RewriteExpression(child);
			path.pop_back();
		});
	}

	TableIndex index;
	const vector<LogicalType> &input_types;
	const map<vector<idx_t>, idx_t> &occurrences;
	vector<ProjectionIndex> &class_slots;
	const map<vector<idx_t>, vector<idx_t>> &filter_sources;
	map<vector<idx_t>, optional_ptr<const Expression>> rewritten_filters;
	const std::function<void()> &checkpoint;
	const column_binding_map_t<idx_t> &input_slots;
	column_binding_map_t<ProjectionIndex> &passthrough;
	vector<idx_t> path;
	vector<unique_ptr<Expression>> &expressions;
};

struct CommonExpressionGeneration {
	MemoExpressionHandle::InputProgress inputs;
	CommonSubExpressionAnalysis analysis;
	map<vector<idx_t>, idx_t> occurrences;

	CommonProjectionState projection_state;
	Memo::SlotMappingProgress walk;
	optional<MemoSlotMapping> slots;
	vector<idx_t> output_mapping;
	optional<NativeCandidatePlan> prepared;

	void Build(const MemoBinding &binding, NativeRuleContext &context, const MemoExpressionHandle &handle,
	           const std::function<void()> &checkpoint) {
		const auto &memo = context.memo;
		const auto version = memo.GetVersion();
		const auto &snapshot = memo.GetOperatorSnapshot(binding.expression);
		const auto &op = handle.GetOperator();
		const bool projection_root = op.type == LogicalOperatorType::LOGICAL_PROJECTION;
		// Aggregate filter references are local to one attempt. Projection slots own their expressions.
		CommonProjectionState aggregate_state;
		auto &state = projection_root ? projection_state : aggregate_state;
		if (!state.index.IsValid()) {
			state.index = context.optimizer.binder.GenerateTableIndex();
			state.class_slots.resize(analysis.expressions.size());
		}
		CommonExpressionProjection builder(state, handle.GetChildBindings().at(0), snapshot.GetChildOutputTypes().at(0),
		                                   occurrences, analysis, checkpoint);
		unique_ptr<LogicalOperator> parent;
		if (projection_root) {
			while (state.rewritten.size() < op.expressions.size()) {
				const auto root = state.rewritten.size();
				const auto &source = *op.expressions[root];
				ChargeCommonExpressionCopy(source, checkpoint);
				auto expression = source.Copy();
				// On interruption existing slots can be reused when recopying this root.
				builder.RewriteRoot(expression, root);
				state.rewritten.push_back(std::move(expression));
			}
			parent = snapshot.CopyOperatorWithExpressions(std::move(state.rewritten));
		} else {
			LogicalOperatorVisitor::EnumerateExpressions(
			    op, [&](const unique_ptr<Expression> *expr) { ChargeCommonExpressionCopy(**expr, checkpoint); });
			parent = snapshot.CopyOperatorWithoutChildren();
			idx_t root = 0;
			LogicalOperatorVisitor::EnumerateExpressions(
			    *parent, [&](unique_ptr<Expression> *expr) { builder.RewriteRoot(*expr, root++); });
		}
		auto projection = builder.Finish();
		auto bindings = projection->GetColumnBindings();
		auto types = projection->types;
		NativeCandidatePlan plan;
		auto child = plan.AddExpression(
		    NativeOperatorSnapshot::CaptureColumnLifetimeOperator(
		        std::move(projection), bindings, snapshot.GetChildOutputBindings(), snapshot.GetChildOutputTypes()),
		    {NativeCandidateInput::ExistingGroup(handle.GetChildGroup(0))});
		plan.AddExpression(
		    NativeOperatorSnapshot::CaptureColumnLifetimeOperator(std::move(parent), snapshot.GetOutputBindings(),
		                                                          {std::move(bindings)}, {std::move(types)}),
		    {NativeCandidateInput::NewExpression(child)});
		plan.InheritRootPartitionEstimate(memo, binding.expression);
		if (memo.GetVersion() != version) {
			throw InternalException("Memo changed during common expression candidate preparation");
		}
		prepared = std::move(plan);
	}

	void operator()(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		const auto handle =
		    MemoExpressionHandle::Attach(context.memo, binding.group, binding.expression, context.budget, inputs);
		if (!handle) {
			return;
		}
		const std::function<void()> checkpoint = [&]() {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				throw CommonSubExpressionGenerationStopped();
			}
		};
		try {
			if (analysis.expressions.empty()) {
				auto result = handle->AnalyzeCommonSubExpressions(inputs);
				if (!result || result->expressions.empty() ||
				    context.memo.GetOperatorSnapshot(binding.expression).RequiresSeparateEvaluation()) {
					return;
				}
				analysis = std::move(*result);
			}
			if (occurrences.empty()) {
				occurrences = SelectSharedOccurrences(analysis.expressions, checkpoint);
				if (occurrences.empty()) {
					return;
				}
			}
			if (!prepared) {
				Build(binding, context, *handle, checkpoint);
			}
			if (!slots) {
				const auto &memo = context.memo;
				const auto owner = memo.GetExpressionGroup(binding.expression);
				slots = memo.GetSlotMapping(owner, memo.ResolveGroup(owner), checkpoint, walk);
			}
			while (output_mapping.size() < slots->GetColumnCount()) {
				checkpoint();
				output_mapping.push_back(slots->GetTarget(output_mapping.size()));
			}
			emit.TryEmitPreparedPlan(*prepared, output_mapping);
		} catch (const CommonSubExpressionGenerationStopped &) {
		}
	}
};

void GenerateCommonExpressionProjection(const MemoBinding &binding, NativeRuleContext &context,
                                        NativeCandidateEmitter &emit) {
	CommonExpressionGeneration generation;
	generation(binding, context, emit);
	if (context.budget.IsExhausted()) {
		auto saved = make_shared_ptr<CommonExpressionGeneration>(std::move(generation));
		emit.Suspend([saved](const MemoBinding &next, NativeRuleContext &ctx, NativeCandidateEmitter &out) {
			(*saved)(next, ctx, out);
		});
	}
}

} // namespace

void RegisterNativeCommonSubExpressionRules(NativeRuleRegistry &registry) {
	for (const auto type :
	     {LogicalOperatorType::LOGICAL_PROJECTION, LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY}) {
		NativeRuleDefinition rule;
		rule.name = "native_cse_" + LogicalOperatorToString(type);
		rule.option = OptimizerType::COMMON_SUBEXPRESSIONS;
		rule.root_predicate = CommonSubExpressionOptimizer::MayHaveCommonSubExpressions;
		rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
		rule.pattern = MemoPattern::CreateOperatorPattern(type, {MemoPattern::CreateGroupPattern()});
		rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
			return !context.memo.GetPartitionedSource(binding.expression).IsValid() &&
			       !context.memo.GetTopKeySource(binding.expression).IsValid();
		};
		rule.generate = GenerateCommonExpressionProjection;
		registry.RegisterRule(std::move(rule));
	}

	for (auto layout : {SharedAggregateLayout::BRANCH_OUTPUT, SharedAggregateLayout::AGGREGATE_OUTPUT}) {
		NativeRuleDefinition shared;
		shared.name = layout == SharedAggregateLayout::BRANCH_OUTPUT ? "common_subplan_aggregate"
		                                                             : "common_subplan_aggregate_inputs";
		shared.option = OptimizerType::COMMON_SUBPLAN;
		shared.dependency = NativeRuleDependency::BINDING_REGION;
		shared.pattern = MemoPattern::CreateOperatorPattern(
		    LogicalOperatorType::LOGICAL_UNION, {MemoPattern::CreateGroupPattern(), MemoPattern::CreateGroupPattern()});
		shared.root_predicate = [](const LogicalOperator &op) {
			return op.Cast<LogicalSetOperation>().setop_all;
		};
		shared.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
			return !context.memo.GetExpressionOrigin(binding.expression);
		};
		shared.generate = [layout](const MemoBinding &binding, NativeRuleContext &context,
		                           NativeCandidateEmitter &emit) {
			auto candidate = NativeCandidatePlan::CreateSharedAggregate(
			    context.memo, binding.expression, context.budget, context.optimizer.binder, layout);
			if (candidate) {
				emit.EmitPlanCandidate(std::move(*candidate));
			}
		};
		registry.RegisterRule(std::move(shared));
	}
}

void RegisterNativeAggregateRules(NativeRuleRegistry &registry) {
	NativeRuleDefinition rule;
	rule.name = "single_side_aggregate_pushdown";
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.option = OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN;
	auto scan = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_GET);
	auto join = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_COMPARISON_JOIN, {scan, scan});
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY, {join});
	rule.root_predicate = [](const LogicalOperator &op) {
		auto &aggregate = op.Cast<LogicalAggregate>();
		return !aggregate.preserve_input_order && !aggregate.groups.empty() && !aggregate.expressions.empty() &&
		       !op.HasVolatileExpressions();
	};
	rule.legal = [](const MemoBinding &, NativeRuleContext &) {
		return true;
	};
	rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto fragment =
		    NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder);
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

	NativeRuleDefinition functions;
	functions.name = "native_aggregate_functions";
	functions.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	functions.option = OptimizerType::AGGREGATE_FUNCTION_REWRITER;
	functions.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
	                                                       {MemoPattern::CreateGroupPattern()});
	functions.root_predicate = [](const LogicalOperator &op) {
		if (op.HasVolatileExpressions() || op.HasLocalSideEffects()) {
			return false;
		}
		for (auto &expr : op.expressions) {
			auto &aggregate = expr->Cast<BoundAggregateExpression>();
			auto &function = aggregate.Function();
			if (function.HasDirectRewriteCallback() || function.GetName() == "avg" ||
			    (function.GetName() == "list" && aggregate.GetOrderBys())) {
				return true;
			}
			if (function.GetName() == "sum" && aggregate.GetChildren().size() == 1 &&
			    aggregate.GetChildren()[0]->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
				return true;
			}
		}
		return false;
	};
	functions.legal = [](const MemoBinding &, NativeRuleContext &) {
		return true;
	};
	functions.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		GenerateAggregateFunctions(binding, context, emit, false);
	};
	NativeRuleDefinition input_functions = functions;
	input_functions.name = "native_aggregate_input_functions";
	input_functions.dependency = NativeRuleDependency::BINDING_STATISTICS;
	input_functions.statistics_boundary_type = LogicalOperatorType::LOGICAL_CTE_REF;
	input_functions.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
	                                                             {MemoPattern::CreateAggregateInputPattern()});
	input_functions.generate = [](const MemoBinding &binding, NativeRuleContext &context,
	                              NativeCandidateEmitter &emit) {
		GenerateAggregateFunctions(binding, context, emit, true);
	};
	registry.RegisterRule(std::move(functions));

	NativeRuleDefinition distinct;
	distinct.name = "native_distinct_aggregate_stages";
	distinct.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	distinct.option = OptimizerType::DISTINCT_AGGREGATE_REWRITE;
	distinct.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
	                                                      {MemoPattern::CreateGroupPattern()});
	distinct.root_predicate = [](const LogicalOperator &op) {
		if (op.HasVolatileExpressions() || op.HasLocalSideEffects()) {
			return false;
		}
		for (auto &expr : op.expressions) {
			if (expr->Cast<BoundAggregateExpression>().IsDistinct()) {
				return true;
			}
		}
		return false;
	};
	distinct.legal = [](const MemoBinding &, NativeRuleContext &) {
		return true;
	};
	distinct.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto fragment = NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder,
		                                                context.memo.GetMaximumNodes(), context.memo.GetMaximumDepth());
		if (!fragment) {
			return;
		}
		auto checkpoint = [&]() {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				throw AggregateGenerationExhausted();
			}
		};
		auto validate = [&](const LogicalOperator &root) {
			ValidateAggregateShape(root, context, checkpoint);
		};
		try {
			MultiStageAggregateRewriter generator(context.optimizer, AggregateRewritePolicy::UNCONDITIONAL, true,
			                                      nullptr, checkpoint, validate);
			generator.VisitOperator(fragment->GetPlan());
			context.budget.CheckInterrupt();
			if (!generator.WasChanged()) {
				return;
			}
			auto plan = fragment->CreateCandidatePlan();
			if (plan) {
				emit.EmitPlanCandidate(std::move(*plan), fragment->GetOutputMapping());
			}
		} catch (const AggregateGenerationExhausted &) {
		}
	};
	registry.RegisterRule(std::move(distinct));
	registry.RegisterRule(std::move(input_functions));

	NativeRuleDefinition common;
	common.name = "native_common_aggregate";
	common.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	common.option = OptimizerType::COMMON_AGGREGATE;
	common.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                    {MemoPattern::CreateProjectionAggregatePattern()});
	common.legal = AggregateMatchPreservesEvaluation;
	common.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto fragment = NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder,
		                                                context.memo.GetMaximumNodes(), context.memo.GetMaximumDepth());
		if (!fragment) {
			return;
		}
		auto checkpoint = [&]() {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				throw AggregateGenerationExhausted();
			}
		};
		try {
			CommonAggregateOptimizer generator(checkpoint);
			generator.VisitOperator(*fragment->GetPlan());
			if (!generator.WasChanged()) {
				return;
			}
			ValidateAggregateShape(*fragment->GetPlan(), context, checkpoint);
			fragment->GetPlan()->ResolveOperatorTypes();
			auto plan = fragment->CreateCandidatePlan();
			if (plan) {
				emit.EmitPlanCandidate(std::move(*plan), fragment->GetOutputMapping());
			}
		} catch (const AggregateGenerationExhausted &) {
		}
	};
	registry.RegisterRule(std::move(common));

	NativeRuleDefinition statistics;
	statistics.name = "native_aggregate_statistics";
	statistics.dependency = NativeRuleDependency::BINDING_STATISTICS;
	statistics.statistics_boundary_type = LogicalOperatorType::LOGICAL_CTE_REF;
	statistics.option = OptimizerType::STATISTICS_PROPAGATION;
	statistics.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
	                                                        {MemoPattern::CreateAggregateInputPattern()});
	statistics.root_predicate = [](const LogicalOperator &op) {
		if (op.HasVolatileExpressions() || op.HasLocalSideEffects()) {
			return false;
		}
		for (auto &expr : op.expressions) {
			if (expr->Cast<BoundAggregateExpression>().Function().GetCallbacks().HasStatisticsCallback()) {
				return true;
			}
		}
		return false;
	};
	statistics.legal = [](const MemoBinding &, NativeRuleContext &) {
		return true;
	};
	statistics.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto fragment = NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder,
		                                                context.memo.GetMaximumNodes(), context.memo.GetMaximumDepth());
		if (!fragment) {
			return;
		}
		auto checkpoint = [&]() {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				throw AggregateGenerationExhausted();
			}
		};
		try {
			auto &plan = fragment->GetPlan();
			auto &input = *plan->children[0];
			auto bindings = input.GetColumnBindings();
			NotNullExpressionAnalyzer nonnull(context.optimizer.context, *plan,
			                                  AggregateInputProof(context, *fragment, checkpoint));
			StatisticsPropagator propagator(context.optimizer.context, checkpoint);
			column_binding_map_t<unique_ptr<BaseStatistics>> columns;
			for (idx_t i = 0; i < bindings.size(); i++) {
				checkpoint();
				auto stats = BaseStatistics::CreateUnknown(input.types[i]).ToUnique();
				BoundColumnRefExpression column(input.types[i], bindings[i]);
				if (nonnull.IsNotNull(input, column)) {
					stats->Set(StatsInfo::CANNOT_HAVE_NULL_VALUES);
				}
				columns.emplace(bindings[i], std::move(stats));
			}
			bool changed = false;
			for (auto &expr : plan->expressions) {
				checkpoint();
				auto before = expr->Copy();
				propagator.PropagateExpressionStatistics(expr, std::move(columns));
				// Scalar propagation reads copies of the input statistics. Reuse the same map for all calls.
				columns = propagator.GetStatisticsMap();
				changed |= !Expression::Equals(*before, *expr);
			}
			if (!changed || !propagator.HasRemovedExpressions()) {
				return;
			}
			ValidateAggregateShape(*plan, context, checkpoint);
			plan->ResolveOperatorTypes();
			auto candidate = fragment->CreateCandidatePlan();
			if (candidate) {
				emit.EmitPlanCandidate(std::move(*candidate), fragment->GetOutputMapping());
			}
		} catch (const AggregateGenerationExhausted &) {
		}
	};
	registry.RegisterRule(std::move(statistics));

	NativeRuleDefinition unused;
	unused.name = "native_unused_aggregate";
	unused.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	unused.option = OptimizerType::UNUSED_COLUMNS;
	unused.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                    {MemoPattern::CreateAggregateOutputPattern()});
	unused.legal = AggregateMatchPreservesEvaluation;
	unused.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto fragment = NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder,
		                                                context.memo.GetMaximumNodes(), context.memo.GetMaximumDepth());
		if (!fragment) {
			return;
		}
		auto checkpoint = [&]() {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				throw AggregateGenerationExhausted();
			}
		};
		try {
			auto &plan = fragment->GetPlan();
			auto before = CountAggregateOutputSlots(*plan, checkpoint);
			RemoveUnusedColumns generator(context.optimizer, checkpoint);
			generator.VisitOperator(plan);
			if (CountAggregateOutputSlots(*plan, checkpoint) >= before) {
				return;
			}
			ValidateAggregateShape(*plan, context, checkpoint);
			plan->ResolveOperatorTypes();
			auto candidate = fragment->CreateCandidatePlan();
			if (candidate) {
				emit.EmitPlanCandidate(std::move(*candidate), fragment->GetOutputMapping());
			}
		} catch (const AggregateGenerationExhausted &) {
		}
	};
	registry.RegisterRule(std::move(unused));
}

void RegisterNativeSetOperationRules(NativeRuleRegistry &registry) {
	for (auto type : {LogicalOperatorType::LOGICAL_EXCEPT, LogicalOperatorType::LOGICAL_INTERSECT}) {
		NativeRuleDefinition bag;
		bag.name =
		    type == LogicalOperatorType::LOGICAL_EXCEPT ? "except_all_to_aggregate" : "intersect_all_to_aggregate";
		bag.dependency = NativeRuleDependency::BINDING_LAYOUTS;
		bag.option = OptimizerType::SET_OPERATION_AGGREGATE;
		bag.pattern = MemoPattern::CreateOperatorPattern(
		    type, {MemoPattern::CreateGroupPattern(), MemoPattern::CreateGroupPattern()});
		bag.root_predicate = [](const LogicalOperator &op) {
			return op.Cast<LogicalSetOperation>().setop_all;
		};
		bag.legal = [](const MemoBinding &, NativeRuleContext &) {
			return true;
		};
		bag.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
			auto fragment =
			    NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder);
			if (!fragment) {
				return;
			}
			SetOperationAggregate generator(context.optimizer, true);
			auto alternative = generator.CreateAggregateAlternative(fragment->GetPlan()->Cast<LogicalSetOperation>());
			context.budget.CheckInterrupt();
			if (!alternative) {
				return;
			}
			fragment->GetPlan() = std::move(alternative);
			auto plan = fragment->CreateCandidatePlan();
			if (plan) {
				emit.EmitPlanCandidate(std::move(*plan), fragment->GetOutputMapping());
			}
		};
		registry.RegisterRule(std::move(bag));
	}
}

} // namespace duckdb
