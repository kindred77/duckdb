#include "duckdb/optimizer/partitioned_execution.hpp"
#include "duckdb/optimizer/cbo/native_rule_adapter.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/constant_or_null_simplification.hpp"
#include "duckdb/optimizer/remove_redundant_order.hpp"
#include "duckdb/optimizer/aggregate_rewrite_helper.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_plan_cardinality.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/main/settings.hpp"

namespace duckdb {

namespace {
void PrepareOperatorInputs(Optimizer &optimizer, LogicalOperator &root, SearchBudget &budget, bool prepare_values) {
	const bool prepare_aggregates = !optimizer.OptimizerDisabled(OptimizerType::AGGREGATE_FUNCTION_REWRITER) ||
	                                !optimizer.OptimizerDisabled(OptimizerType::DISTINCT_AGGREGATE_REWRITE);
	if (!prepare_aggregates && !prepare_values) {
		return;
	}
	vector<pair<reference<LogicalOperator>, idx_t>> pending {{root, 0}};
	idx_t nodes = 0;
	bool changed = false;
	while (!pending.empty()) {
		auto entry = pending.back();
		pending.pop_back();
		budget.RecordMandatoryWork();
		if (entry.second >= 1000 || ++nodes > 100000) {
			throw InvalidInputException("CBO operator input preparation traversal limit exceeded");
		}
		auto &op = entry.first.get();
		if (prepare_aggregates && op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			auto &aggregate = op.Cast<LogicalAggregate>();
			bool volatile_inputs = false;
			for (auto &group : aggregate.groups) {
				volatile_inputs |= group->IsVolatile();
			}
			for (auto &expr : aggregate.expressions) {
				ExpressionIterator::EnumerateChildren(
				    *expr, [&](const Expression &child) { volatile_inputs |= child.IsVolatile(); });
			}
			if (volatile_inputs) {
				if (op.children.size() != 1) {
					throw InternalException("Native aggregate input preparation requires one child");
				}
				AggregateRewriteHelper::StageVolatileAggregateInputs(optimizer, aggregate, op.children[0]);
				changed = true;
			}
		} else if (prepare_values && op.type == LogicalOperatorType::LOGICAL_EXPRESSION_GET) {
			auto &values = op.Cast<LogicalExpressionGet>();
			if (values.children.size() == 1 && values.children[0]->type != LogicalOperatorType::LOGICAL_DUMMY_SCAN &&
			    values.IsFoldable() &&
			    PlanReturnsExactlyOneRow(*values.children[0], [&]() { budget.RecordMandatoryWork(); })) {
				// Scalar rewriting can remove a reference to a subquery in an unreachable branch.
				values.children[0] = make_uniq<LogicalDummyScan>(optimizer.binder.GenerateTableIndex());
				changed = true;
			}
		}
		for (auto &child : op.children) {
			pending.emplace_back(*child, entry.second + 1);
		}
	}
	if (changed) {
		root.ResolveOperatorTypes();
	}
}
} // namespace

unique_ptr<LogicalOperator> NativeRuleAdapter::NormalizeInput(Optimizer &optimizer, unique_ptr<LogicalOperator> plan,
                                                              SearchBudget &budget) {
	budget.CheckInterrupt();
	if (!plan) {
		throw InternalException("CBO scalar preparation requires a logical plan");
	}
	if (!Settings::Get<EnableOptimizerSetting>(optimizer.context)) {
		return plan;
	}
	vector<pair<reference<LogicalOperator>, idx_t>> pending;
	pending.emplace_back(*plan, 0);
	idx_t nodes = 0;
	bool prepare_values = false;
	while (!pending.empty()) {
		auto entry = pending.back();
		pending.pop_back();
		budget.RecordMandatoryWork();
		if (entry.second >= 1000 || ++nodes > 100000) {
			throw InvalidInputException("CBO scalar preparation traversal limit exceeded");
		}
		auto &op = entry.first.get();
		prepare_values =
		    prepare_values || (op.type == LogicalOperatorType::LOGICAL_EXPRESSION_GET && op.children.size() == 1 &&
		                       op.children[0]->type != LogicalOperatorType::LOGICAL_DUMMY_SCAN);
		for (auto &child : op.children) {
			pending.emplace_back(*child, entry.second + 1);
		}
	}
	LogicalSecureView::AnalyzeStatistics(*plan);
	if (!optimizer.OptimizerDisabled(OptimizerType::EXPRESSION_REWRITER)) {
		optimizer.rewriter.VisitOperator(*plan);
		ConstantOrNullSimplification simplifier(optimizer.context);
		plan = simplifier.Optimize(std::move(plan));
	}
	PrepareOperatorInputs(optimizer, *plan, budget, prepare_values);
	budget.CheckInterrupt();
	if (!optimizer.OptimizerDisabled(OptimizerType::REDUNDANT_ORDER)) {
		RemoveRedundantOrder remove_redundant_order;
		remove_redundant_order.Optimize(plan);
	}
	budget.CheckInterrupt();
	return plan;
}

bool MemoPattern::IsFullySpecified() const {
	vector<reference<const MemoPattern>> pending {*this};
	while (!pending.empty()) {
		auto &current = pending.back().get();
		pending.pop_back();
		if (current.group_leaf || current.projection_order || current.projection_aggregate || current.aggregate_input ||
		    current.column_lifetime || current.filter_local) {
			return false;
		}
		for (auto &child : current.children) {
			pending.push_back(child);
		}
	}
	return true;
}

bool MemoPattern::CanMatchRoot(LogicalOperatorType operator_type, idx_t child_count) const {
	if (group_leaf) {
		return true;
	}
	if (aggregate_input) {
		return true;
	}
	if (join_region) {
		return (operator_type == LogicalOperatorType::LOGICAL_GET && allow_scan && !child_count) ||
		       (operator_type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN && child_count == 2);
	}
	if (partition_input) {
		return PartitionedExecution::CanTraceInput(operator_type, child_count);
	}
	if (filter_region || column_lifetime || filter_local) {
		switch (operator_type) {
		case LogicalOperatorType::LOGICAL_GET:
		case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
			return !child_count;
		case LogicalOperatorType::LOGICAL_PROJECTION:
		case LogicalOperatorType::LOGICAL_FILTER:
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
			return child_count == 1;
		case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		case LogicalOperatorType::LOGICAL_EXCEPT:
		case LogicalOperatorType::LOGICAL_INTERSECT:
			return child_count == 2;
		case LogicalOperatorType::LOGICAL_UNION:
			return child_count >= 2;
		default:
			return false;
		}
	}
	if (projection_order || projection_aggregate) {
		return child_count == 1 &&
		       (operator_type == LogicalOperatorType::LOGICAL_PROJECTION ||
		        (aggregate_output_filters && operator_type == LogicalOperatorType::LOGICAL_FILTER) ||
		        operator_type == (projection_aggregate ? LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY
		                                               : LogicalOperatorType::LOGICAL_ORDER_BY));
	}
	return operator_type == type && child_count == children.size();
}

MemoPattern MemoPattern::CreateJoinRegionPattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.join_region = true;
	result.type = LogicalOperatorType::LOGICAL_COMPARISON_JOIN;
	return result;
}

MemoPattern MemoPattern::CreateGroupPattern() {
	return MemoPattern();
}

MemoPattern MemoPattern::CreateProjectionOrderPattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.projection_order = true;
	return result;
}

MemoPattern MemoPattern::CreateFilterRegionPattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.filter_region = true;
	return result;
}

MemoPattern MemoPattern::CreatePartitionInputPattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.partition_input = true;
	return result;
}

MemoPattern MemoPattern::CreateFilterLocalPattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.filter_local = true;
	return result;
}

MemoPattern MemoPattern::CreateColumnLifetimePattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.column_lifetime = true;
	return result;
}

MemoPattern MemoPattern::CreateAggregateInputPattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.aggregate_input = true;
	return result;
}

MemoPattern MemoPattern::CreateProjectionAggregatePattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.projection_aggregate = true;
	return result;
}

MemoPattern MemoPattern::CreateAggregateOutputPattern() {
	auto result = CreateProjectionAggregatePattern();
	result.aggregate_output_filters = true;
	return result;
}

MemoPattern MemoPattern::CreateOperatorPattern(LogicalOperatorType type, vector<MemoPattern> children) {
	if (type == LogicalOperatorType::LOGICAL_INVALID) {
		throw InvalidInputException("Native rule node pattern requires a logical type");
	}
	MemoPattern result;
	result.group_leaf = false;
	result.type = type;
	result.children = std::move(children);
	return result;
}

struct NativeBindingCursor::State {
	struct Frame {
		Frame(GroupId group, const MemoPattern &pattern, idx_t depth) : group(group), pattern(pattern), depth(depth) {
		}
		GroupId group;
		reference<const MemoPattern> pattern;
		idx_t depth;
		bool started = false;
		bool initialized = false;
		bool opaque_emitted = false;
		bool current = false;
		idx_t next = 0;
		GroupExpressionId candidate;
		idx_t next_read_child = 0;
		idx_t next_child_pattern = 0;
		optional_idx resume_child;
		vector<GroupExpressionId> alternatives;
		GroupExpressionId expression;
		GroupExpressionId fixed_expression;
		optional<MemoPattern> expanded;
		vector<unique_ptr<Frame>> children;
	};

	struct OutputFrame {
		reference<const Frame> input;
		reference<MemoBinding> output;
		bool initialized = false;
	};

	State(const Memo &memo, GroupId group, MemoPattern pattern, SearchBudget &budget, idx_t maximum_depth,
	      ReadCallback on_read)
	    : memo(memo), budget(budget), version(memo.GetVersion()), revision(memo.GetRevision()),
	      maximum_depth(maximum_depth), pattern(std::move(pattern)), on_read(std::move(on_read)) {
		if (!maximum_depth) {
			throw InvalidInputException("Native rule matching depth limit must be positive");
		}
		memo.ResolveGroup(group);
		root = make_uniq<Frame>(group, this->pattern, 0);
	}

	const Memo &memo;
	SearchBudget &budget;
	idx_t version;
	idx_t revision;
	idx_t maximum_depth;
	MemoPattern pattern;
	ReadCallback on_read;
	unique_ptr<Frame> root;
	bool exhausted = false;
	bool failed = false;
	//! Retain a selected frame until its binding has been published.
	bool pending_binding = false;
	MemoBinding output;
	vector<OutputFrame> output_frames;

	bool ReadGroup(GroupId group, bool members) {
		D_ASSERT(on_read);
		auto count = memo.GetExpressionCount();
		auto verify = [&]() {
			if (memo.GetVersion() != version || memo.GetRevision() != revision || memo.GetExpressionCount() != count) {
				throw InternalException("Memo changed during native rule matching");
			}
		};
		try {
			on_read(group, members);
		} catch (const SearchBudget::WorkLimitReached &) {
			verify();
			throw;
		}
		verify();
		return !budget.IsExhausted();
	}

	bool Match(Frame &frame, GroupExpressionId expression) {
		const auto &children = memo.GetChildGroups(expression);
		if (on_read) {
			for (; frame.next_read_child < children.size(); frame.next_read_child++) {
				if (!ReadGroup(children[frame.next_read_child], false)) {
					return false;
				}
			}
		}
		if (memo.ContainsCircularDependencies(expression)) {
			return false;
		}
		const auto &pattern = frame.pattern.get();
		auto type = memo.GetOperatorSnapshot(expression).GetOperator().type;
		if (!pattern.CanMatchRoot(type, children.size())) {
			return false;
		}
		MemoPattern expanded;
		optional_ptr<const MemoPattern> matched = pattern;
		if (pattern.join_region) {
			if (type == LogicalOperatorType::LOGICAL_GET) {
				expanded = MemoPattern::CreateOperatorPattern(type);
			} else {
				auto child = MemoPattern::CreateJoinRegionPattern();
				child.allow_scan = true;
				expanded = MemoPattern::CreateOperatorPattern(type, {child, child});
			}
			matched = expanded;
		}
		if (pattern.filter_local && frame.depth >= 2 && type != LogicalOperatorType::LOGICAL_FILTER &&
		    type != LogicalOperatorType::LOGICAL_GET && type != LogicalOperatorType::LOGICAL_DUMMY_SCAN &&
		    type != LogicalOperatorType::LOGICAL_EMPTY_RESULT) {
			if (frame.opaque_emitted) {
				return false;
			}
			frame.opaque_emitted = true;
			frame.expanded = MemoPattern::CreateGroupPattern();
			frame.expression = GroupExpressionId();
			return true;
		}
		if (pattern.column_lifetime && frame.depth &&
		    (type == LogicalOperatorType::LOGICAL_PROJECTION ||
		     type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY ||
		     type == LogicalOperatorType::LOGICAL_UNION || type == LogicalOperatorType::LOGICAL_EXCEPT ||
		     type == LogicalOperatorType::LOGICAL_INTERSECT)) {
			if (frame.opaque_emitted) {
				return false;
			}
			frame.opaque_emitted = true;
			frame.expanded = MemoPattern::CreateGroupPattern();
			frame.expression = GroupExpressionId();
			return true;
		}
		if (pattern.filter_region || pattern.column_lifetime || pattern.filter_local || pattern.partition_input) {
			for (; frame.next_child_pattern < children.size(); frame.next_child_pattern++) {
				if (!budget.TryConsumeWork(SearchWork::MATCH)) {
					return false;
				}
			}
			vector<MemoPattern> child_patterns;
			child_patterns.reserve(children.size());
			for (idx_t i = 0; i < children.size(); i++) {
				child_patterns.push_back(pattern.partition_input   ? MemoPattern::CreatePartitionInputPattern()
				                         : pattern.filter_local    ? MemoPattern::CreateFilterLocalPattern()
				                         : pattern.column_lifetime ? MemoPattern::CreateColumnLifetimePattern()
				                                                   : MemoPattern::CreateFilterRegionPattern());
			}
			expanded = MemoPattern::CreateOperatorPattern(type, std::move(child_patterns));
			matched = expanded;
		}
		if (pattern.projection_order || pattern.projection_aggregate) {
			if (type == LogicalOperatorType::LOGICAL_PROJECTION ||
			    (pattern.aggregate_output_filters && type == LogicalOperatorType::LOGICAL_FILTER)) {
				auto next = MemoPattern::CreateProjectionAggregatePattern();
				if (pattern.projection_order) {
					next = MemoPattern::CreateProjectionOrderPattern();
				} else if (pattern.aggregate_output_filters) {
					next = MemoPattern::CreateAggregateOutputPattern();
				}
				expanded = MemoPattern::CreateOperatorPattern(type, {next});
			} else {
				expanded = MemoPattern::CreateOperatorPattern(type, {MemoPattern::CreateGroupPattern()});
			}
			matched = expanded;
		}
		if (pattern.aggregate_input) {
			const auto &snapshot = memo.GetOperatorSnapshot(expression);
			if (type == LogicalOperatorType::LOGICAL_GET && children.empty()) {
				expanded = MemoPattern::CreateOperatorPattern(type);
			} else if (children.size() == 1 && !snapshot.RequiresSeparateEvaluation() &&
			           (type == LogicalOperatorType::LOGICAL_PROJECTION ||
			            type == LogicalOperatorType::LOGICAL_FILTER || type == LogicalOperatorType::LOGICAL_ORDER_BY)) {
				expanded = MemoPattern::CreateOperatorPattern(type, {MemoPattern::CreateAggregateInputPattern()});
			} else {
				frame.expanded = MemoPattern::CreateGroupPattern();
				frame.expression = GroupExpressionId();
				return true;
			}
			matched = expanded;
		}
		if (type != matched->type || children.size() != matched->children.size()) {
			return false;
		}
		if (pattern.join_region || pattern.filter_region || pattern.projection_order || pattern.projection_aggregate ||
		    pattern.aggregate_input || pattern.column_lifetime || pattern.filter_local || pattern.partition_input) {
			frame.expanded = std::move(expanded);
		}
		frame.expression = expression;
		return true;
	}

	bool AdvanceChildren(Frame &frame, idx_t index) {
		frame.resume_child = optional_idx();
		if (frame.expanded && frame.expanded->group_leaf) {
			return true;
		}
		const auto &groups = memo.GetChildGroups(frame.expression);
		const auto &matched = frame.expanded ? *frame.expanded : frame.pattern.get();
		for (;;) {
			if (index == groups.size()) {
				return true;
			}
			if (frame.children.size() == index) {
				frame.children.push_back(make_uniq<Frame>(groups[index], matched.children[index], frame.depth + 1));
			}
			if (Advance(*frame.children[index])) {
				frame.children.resize(++index);
				continue;
			}
			if (budget.IsExhausted()) {
				frame.resume_child = optional_idx(index);
				return false;
			}
			frame.children.resize(index);
			if (!index) {
				return false;
			}
			index--;
		}
	}

	bool Advance(Frame &frame) {
		if (frame.depth >= maximum_depth) {
			throw InvalidInputException("CBO native rule matching depth limit exceeded");
		}
		if (!frame.initialized) {
			if (!frame.started) {
				memo.ResolveGroup(frame.group);
				if (!budget.TryConsumeWork(SearchWork::MATCH)) {
					return false;
				}
				frame.started = true;
			}
			if (on_read &&
			    !ReadGroup(frame.group, !frame.pattern.get().group_leaf && !frame.fixed_expression.IsValid())) {
				return false;
			}
			frame.initialized = true;
			if (!frame.pattern.get().group_leaf) {
				frame.alternatives = frame.fixed_expression.IsValid()
				                         ? vector<GroupExpressionId> {frame.fixed_expression}
				                         : memo.GetLogicalGroupExpressions(frame.group);
			}
		}
		if (frame.pattern.get().group_leaf) {
			if (frame.opaque_emitted) {
				return false;
			}
			frame.opaque_emitted = true;
			return true;
		}
		if (frame.current || frame.resume_child.IsValid()) {
			frame.current = false;
			if (!frame.children.empty()) {
				const auto child =
				    frame.resume_child.IsValid() ? frame.resume_child.GetIndex() : frame.children.size() - 1;
				if (AdvanceChildren(frame, child)) {
					frame.current = true;
					return true;
				}
			}
			if (budget.IsExhausted()) {
				return false;
			}
		}
		while (frame.candidate.IsValid() || frame.next < frame.alternatives.size()) {
			if (!frame.candidate.IsValid()) {
				if (!budget.TryConsumeWork(SearchWork::MATCH)) {
					return false;
				}
				frame.candidate = frame.alternatives[frame.next++];
				frame.children.clear();
				frame.expanded.reset();
				frame.next_read_child = 0;
				frame.next_child_pattern = 0;
			}
			const bool matched = Match(frame, frame.candidate);
			if (!matched && budget.IsExhausted()) {
				return false;
			}
			frame.candidate = GroupExpressionId();
			if (matched && AdvanceChildren(frame, 0)) {
				frame.current = true;
				return true;
			}
			if (budget.IsExhausted()) {
				return false;
			}
		}
		return false;
	}

	bool BuildBinding() {
		if (output_frames.empty()) {
			output_frames.push_back({*root, output});
		}
		while (!output_frames.empty()) {
			auto &frame = output_frames.back();
			const auto &input = frame.input.get();
			auto &binding = frame.output.get();
			if (!frame.initialized) {
				if (!budget.TryConsumeWork(SearchWork::MATCH)) {
					return false;
				}
				binding.group = input.group;
				binding.memo_version = version;
				binding.expression = input.expression;
				frame.initialized = true;
			}
			const auto next = binding.children.size();
			if (next == input.children.size()) {
				output_frames.pop_back();
				continue;
			}
			// The parent does not append another child while this output frame is active.
			auto &child = binding.children.emplace_back();
			output_frames.push_back({*input.children[next], child});
		}
		return true;
	}
};

NativeBindingCursor::NativeBindingCursor(const Memo &memo, GroupId group, MemoPattern pattern, SearchBudget &budget,
                                         idx_t maximum_depth, ReadCallback on_read)
    : state(make_uniq<State>(memo, group, std::move(pattern), budget, maximum_depth, std::move(on_read))) {
}

NativeBindingCursor::NativeBindingCursor(const Memo &memo, GroupExpressionId expression, MemoPattern pattern,
                                         SearchBudget &budget, idx_t maximum_depth, ReadCallback on_read)
    : NativeBindingCursor(memo, memo.GetExpressionGroup(expression), std::move(pattern), budget, maximum_depth,
                          std::move(on_read)) {
	if (!memo.IsLogicalExpression(expression) || state->pattern.group_leaf) {
		throw InvalidInputException("Expression binding requires a logical operator root");
	}
	state->root->group = memo.ResolveGroup(memo.GetExpressionGroup(expression));
	state->root->fixed_expression = expression;
}

NativeBindingCursor::~NativeBindingCursor() = default;

MemoBindingResult NativeBindingCursor::Next(MemoBinding &binding) {
	if (state->failed) {
		throw InternalException("Cannot resume a failed native binding cursor");
	}
	try {
		if (state->memo.GetVersion() != state->version || state->memo.GetRevision() != state->revision) {
			throw InternalException("Memo changed during native rule matching");
		}
		state->budget.CheckInterrupt();
		if (state->exhausted) {
			return MemoBindingResult::EXHAUSTED;
		}
		if (state->budget.IsExhausted()) {
			return MemoBindingResult::BUDGET_EXHAUSTED;
		}
		if (!state->pending_binding) {
			if (!state->Advance(*state->root)) {
				if (state->budget.IsExhausted()) {
					return MemoBindingResult::BUDGET_EXHAUSTED;
				}
				state->exhausted = true;
				return MemoBindingResult::EXHAUSTED;
			}
			state->pending_binding = true;
		}
		if (!state->BuildBinding()) {
			return MemoBindingResult::BUDGET_EXHAUSTED;
		}
		binding = std::move(state->output);
		state->output = MemoBinding();
		state->pending_binding = false;
		return MemoBindingResult::MATCHED;
	} catch (...) {
		state->failed = true;
		throw;
	}
}

MemoMatchResult NativeRuleAdapter::EnumerateBindings(const Memo &memo, NativeBindingCursor &cursor,
                                                     SearchBudget &budget, optional<MemoBinding> &binding,
                                                     const std::function<bool(const MemoBinding &)> &emit) {
	if (!emit) {
		throw InternalException("Native rule matching requires a callback");
	}
	for (;;) {
		if (!binding) {
			MemoBinding next;
			auto result = cursor.Next(next);
			if (result != MemoBindingResult::MATCHED) {
				return result == MemoBindingResult::EXHAUSTED ? MemoMatchResult::COMPLETED
				                                              : MemoMatchResult::BUDGET_EXHAUSTED;
			}
			binding = std::move(next);
		}
		auto version = memo.GetVersion();
		auto count = memo.GetExpressionCount();
		auto revision = memo.GetRevision();
		auto verify_memo = [&]() {
			if (memo.GetVersion() != version || memo.GetExpressionCount() != count || memo.GetRevision() != revision) {
				throw InternalException("Memo changed during native rule matching");
			}
		};
		bool proceed = false;
		try {
			proceed = emit(*binding);
		} catch (const SearchBudget::WorkLimitReached &) {
			verify_memo();
			throw;
		}
		verify_memo();
		budget.CheckInterrupt();
		if (budget.IsExhausted()) {
			return MemoMatchResult::BUDGET_EXHAUSTED;
		}
		binding = nullopt;
		if (!proceed) {
			return MemoMatchResult::STOPPED;
		}
	}
}

MemoMatchResult NativeRuleAdapter::EnumerateBindings(const Memo &memo, GroupId group, const MemoPattern &pattern,
                                                     SearchBudget &budget,
                                                     const std::function<bool(const MemoBinding &)> &emit,
                                                     idx_t maximum_depth, NativeBindingCursor::ReadCallback on_read) {
	NativeBindingCursor cursor(memo, group, pattern, budget, maximum_depth, std::move(on_read));
	optional<MemoBinding> binding;
	return EnumerateBindings(memo, cursor, budget, binding, emit);
}

MemoMatchResult NativeRuleAdapter::EnumerateBindings(const Memo &memo, GroupExpressionId expression,
                                                     const MemoPattern &pattern, SearchBudget &budget,
                                                     const std::function<bool(const MemoBinding &)> &emit,
                                                     idx_t maximum_depth, NativeBindingCursor::ReadCallback on_read) {
	NativeBindingCursor cursor(memo, expression, pattern, budget, maximum_depth, std::move(on_read));
	optional<MemoBinding> binding;
	return EnumerateBindings(memo, cursor, budget, binding, emit);
}

NativeCandidateSink::NativeCandidateSink(Memo &memo_p, SearchBudget &budget_p) : memo(memo_p), budget(budget_p) {
}

optional<MemoInsertion> NativeCandidateSink::InsertCandidate(RuleId rule, GroupExpressionId source, GroupId target,
                                                             unique_ptr<NativeOperatorSnapshot> snapshot,
                                                             vector<GroupId> children, vector<idx_t> output_mapping) {
	return TryInsertCandidate(rule, source, target, std::move(snapshot), std::move(children),
	                          std::move(output_mapping));
}

optional<MemoInsertion> NativeCandidateSink::TryInsertCandidate(RuleId rule, GroupExpressionId source, GroupId target,
                                                                unique_ptr<NativeOperatorSnapshot> &&snapshot,
                                                                vector<GroupId> &&children,
                                                                vector<idx_t> &&output_mapping) {
	budget.CheckInterrupt();
	if (!rule.IsValid() || !snapshot) {
		throw InternalException("Native candidate requires a rule and snapshot");
	}
	if (memo.ResolveGroup(memo.GetExpressionGroup(source)) != memo.ResolveGroup(target)) {
		throw InternalException("Candidate source does not belong to target group");
	}
	if (!budget.TryConsumeWork(SearchWork::INSERT)) {
		return nullopt;
	}
	if (output_mapping.empty()) {
		for (idx_t i = 0; i < snapshot->GetOutputBindings().size(); i++) {
			output_mapping.push_back(i);
		}
	}
	NativeCandidateRecord record;
	record.rule = rule;
	record.source = source;
	record.target = target;
	record.output_mapping = output_mapping;
	records.reserve(records.size() + 1);
	auto previous_version = memo.GetVersion();
	auto insertion = memo.InsertEquivalentExpression(target, std::move(snapshot), std::move(children),
	                                                 std::move(output_mapping), ExpressionOrigin {rule, source, false});
	record.insertion = insertion;
	record.memo_version = memo.GetVersion();
	record.invalidates_all = previous_version != record.memo_version;
	records.push_back(std::move(record));
	return insertion;
}

optional<MemoInsertion> NativeCandidateSink::InsertPlanCandidate(RuleId rule, GroupExpressionId source, GroupId target,
                                                                 NativeCandidatePlan candidate,
                                                                 vector<idx_t> output_mapping) {
	return TryInsertPlanCandidate(rule, source, target, std::move(candidate), std::move(output_mapping), nullptr);
}

optional<MemoInsertion> NativeCandidateSink::TryInsertPlanCandidate(RuleId rule, GroupExpressionId source,
                                                                    GroupId target, NativeCandidatePlan &&candidate,
                                                                    vector<idx_t> &&output_mapping,
                                                                    optional_ptr<idx_t> insert_work) {
	budget.CheckInterrupt();
	if (!rule.IsValid() || memo.ResolveGroup(memo.GetExpressionGroup(source)) != memo.ResolveGroup(target)) {
		throw InternalException("Native plan candidate requires a rule and source in the target group");
	}
	auto &root_bindings = candidate.GetRootOutputBindings();
	std::function<bool()> permit_insert;
	if (insert_work) {
		for (; *insert_work < candidate.GetExpressionCount(); ++*insert_work) {
			if (!budget.TryConsumeWork(SearchWork::INSERT)) {
				return nullopt;
			}
		}
	} else {
		permit_insert = [&]() {
			return budget.TryConsumeWork(SearchWork::INSERT);
		};
	}
	if (output_mapping.empty()) {
		for (idx_t i = 0; i < root_bindings.size(); i++) {
			output_mapping.push_back(i);
		}
	}
	NativeCandidateRecord record;
	record.rule = rule;
	record.source = source;
	record.target = target;
	record.output_mapping = output_mapping;
	records.reserve(records.size() + 1);
	auto previous_version = memo.GetVersion();
	auto insertion = memo.InsertEquivalentPlan(
	    target, std::move(candidate), std::move(output_mapping), permit_insert, [&]() { budget.CheckInterrupt(); },
	    ExpressionOrigin {rule, source, false});
	if (!insertion) {
		return nullopt;
	}
	record.insertion = *insertion;
	record.memo_version = memo.GetVersion();
	record.invalidates_all = previous_version != record.memo_version;
	records.push_back(std::move(record));
	return insertion;
}

const vector<NativeCandidateRecord> &NativeCandidateSink::GetCandidateRecords() const {
	return records;
}

} // namespace duckdb
