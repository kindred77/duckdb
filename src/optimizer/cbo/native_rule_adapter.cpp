#include "duckdb/optimizer/cbo/native_rule_adapter.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/constant_or_null_simplification.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/main/settings.hpp"

namespace duckdb {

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
	while (!pending.empty()) {
		auto entry = pending.back();
		pending.pop_back();
		budget.RecordMandatoryWork();
		if (entry.second >= 1000 || ++nodes > 100000) {
			throw InvalidInputException("CBO scalar preparation traversal limit exceeded");
		}
		for (auto &child : entry.first.get().children) {
			pending.emplace_back(*child, entry.second + 1);
		}
	}
	LogicalSecureView::AnalyzeStatistics(*plan);
	if (!optimizer.OptimizerDisabled(OptimizerType::EXPRESSION_REWRITER)) {
		optimizer.rewriter.VisitOperator(*plan);
		ConstantOrNullSimplification simplifier(optimizer.context);
		plan = simplifier.Optimize(std::move(plan));
	}
	budget.CheckInterrupt();
	return plan;
}

bool MemoPattern::IsFullySpecified() const {
	vector<reference<const MemoPattern>> pending {*this};
	while (!pending.empty()) {
		auto &current = pending.back().get();
		pending.pop_back();
		if (current.group_leaf || current.projection_order || current.projection_aggregate) {
			return false;
		}
		for (auto &child : current.children) {
			pending.push_back(child);
		}
	}
	return true;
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

MemoPattern MemoPattern::CreateProjectionAggregatePattern() {
	MemoPattern result;
	result.group_leaf = false;
	result.projection_aggregate = true;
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

class NativeMemoMatcher {
public:
	using emit_t = std::function<MemoMatchResult(const MemoBinding &)>;

	NativeMemoMatcher(const Memo &memo_p, SearchBudget &budget_p, idx_t maximum_depth_p)
	    : memo(memo_p), budget(budget_p), version(memo.GetVersion()), expression_count(memo.GetExpressionCount()),
	      maximum_depth(maximum_depth_p) {
		if (!maximum_depth) {
			throw InvalidInputException("Native rule matching depth limit must be positive");
		}
	}

	MemoMatchResult EnumerateGroupBindings(GroupId group, const MemoPattern &pattern, idx_t depth, const emit_t &emit) {
		CheckMemoUnchanged();
		memo.ResolveGroup(group);
		if (depth >= maximum_depth) {
			throw InvalidInputException("CBO native rule matching depth limit exceeded");
		}
		if (!budget.TryConsumeWork(SearchWork::MATCH)) {
			return MemoMatchResult::BUDGET_EXHAUSTED;
		}
		MemoBinding binding;
		binding.group = group;
		binding.memo_version = version;
		if (pattern.group_leaf) {
			return EmitBinding(binding, emit);
		}
		auto alternatives = memo.GetLogicalGroupExpressions(group);
		for (auto expression : alternatives) {
			if (!budget.TryConsumeWork(SearchWork::MATCH)) {
				return MemoMatchResult::BUDGET_EXHAUSTED;
			}
			auto &children = memo.GetChildGroups(expression);
			auto type = memo.GetOperatorSnapshot(expression).GetOperator().type;
			MemoPattern expanded;
			optional_ptr<const MemoPattern> matched = pattern;
			if (pattern.join_region) {
				if (type == LogicalOperatorType::LOGICAL_GET && pattern.allow_scan && children.empty()) {
					expanded = MemoPattern::CreateOperatorPattern(type);
				} else if (type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN && children.size() == 2) {
					auto child = MemoPattern::CreateJoinRegionPattern();
					child.allow_scan = true;
					expanded = MemoPattern::CreateOperatorPattern(type, {child, child});
				} else {
					continue;
				}
				matched = expanded;
			}
			if (pattern.filter_region) {
				bool supported = false;
				switch (type) {
				case LogicalOperatorType::LOGICAL_GET:
				case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
				case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
					supported = children.empty();
					break;
				case LogicalOperatorType::LOGICAL_PROJECTION:
				case LogicalOperatorType::LOGICAL_FILTER:
				case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
					supported = children.size() == 1;
					break;
				case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
				case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
				case LogicalOperatorType::LOGICAL_EXCEPT:
				case LogicalOperatorType::LOGICAL_INTERSECT:
					supported = children.size() == 2;
					break;
				case LogicalOperatorType::LOGICAL_UNION:
					supported = children.size() >= 2;
					break;
				default:
					break;
				}
				if (!supported) {
					continue;
				}
				vector<MemoPattern> child_patterns;
				for (idx_t i = 0; i < children.size(); i++) {
					if (!budget.TryConsumeWork(SearchWork::MATCH)) {
						return MemoMatchResult::BUDGET_EXHAUSTED;
					}
					child_patterns.push_back(MemoPattern::CreateFilterRegionPattern());
				}
				expanded = MemoPattern::CreateOperatorPattern(type, std::move(child_patterns));
				matched = expanded;
			}
			if (pattern.projection_order || pattern.projection_aggregate) {
				if (children.size() != 1) {
					continue;
				}
				if (type == LogicalOperatorType::LOGICAL_PROJECTION) {
					auto next = pattern.projection_aggregate ? MemoPattern::CreateProjectionAggregatePattern()
					                                         : MemoPattern::CreateProjectionOrderPattern();
					expanded = MemoPattern::CreateOperatorPattern(type, {next});
				} else if (type == (pattern.projection_aggregate ? LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY
				                                                 : LogicalOperatorType::LOGICAL_ORDER_BY)) {
					expanded = MemoPattern::CreateOperatorPattern(type, {MemoPattern::CreateGroupPattern()});
				} else {
					continue;
				}
				matched = expanded;
			}
			if (type != matched->type || children.size() != matched->children.size()) {
				continue;
			}
			binding.expression = expression;
			auto result = EnumerateChildBindings(binding, children, *matched, 0, depth, emit);
			if (result != MemoMatchResult::COMPLETED) {
				return result;
			}
		}
		return MemoMatchResult::COMPLETED;
	}

private:
	void CheckMemoUnchanged() const {
		if (memo.GetVersion() != version || memo.GetExpressionCount() != expression_count) {
			throw InternalException("Memo changed during native rule matching");
		}
	}

	MemoMatchResult EmitBinding(const MemoBinding &binding, const emit_t &emit) {
		CheckMemoUnchanged();
		auto result = emit(binding);
		CheckMemoUnchanged();
		budget.CheckInterrupt();
		if (budget.IsExhausted()) {
			return MemoMatchResult::BUDGET_EXHAUSTED;
		}
		return result;
	}

	MemoMatchResult EnumerateChildBindings(MemoBinding &binding, const vector<GroupId> &children,
	                                       const MemoPattern &pattern, idx_t index, idx_t depth, const emit_t &emit) {
		if (index == children.size()) {
			return EmitBinding(binding, emit);
		}
		return EnumerateGroupBindings(
		    children[index], pattern.children[index], depth + 1, [&](const MemoBinding &child) {
			    binding.children.push_back(child);
			    auto result = EnumerateChildBindings(binding, children, pattern, index + 1, depth, emit);
			    binding.children.pop_back();
			    return result;
		    });
	}

private:
	const Memo &memo;
	SearchBudget &budget;
	idx_t version;
	idx_t expression_count;
	idx_t maximum_depth;
};

MemoMatchResult NativeRuleAdapter::EnumerateBindings(const Memo &memo, GroupId group, const MemoPattern &pattern,
                                                     SearchBudget &budget,
                                                     const std::function<bool(const MemoBinding &)> &emit,
                                                     idx_t maximum_depth) {
	if (!emit) {
		throw InternalException("Native rule matching requires a callback");
	}
	NativeMemoMatcher matcher(memo, budget, maximum_depth);
	return matcher.EnumerateGroupBindings(group, pattern, 0, [&](const MemoBinding &binding) {
		return emit(binding) ? MemoMatchResult::COMPLETED : MemoMatchResult::STOPPED;
	});
}

NativeCandidateSink::NativeCandidateSink(Memo &memo_p, SearchBudget &budget_p) : memo(memo_p), budget(budget_p) {
}

optional<MemoInsertion> NativeCandidateSink::InsertCandidate(RuleId rule, GroupExpressionId source, GroupId target,
                                                             unique_ptr<NativeOperatorSnapshot> snapshot,
                                                             vector<GroupId> children, vector<idx_t> output_mapping) {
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
	auto insertion =
	    memo.InsertEquivalentExpression(target, std::move(snapshot), std::move(children), std::move(output_mapping));
	record.insertion = insertion;
	record.memo_version = memo.GetVersion();
	record.invalidates_all = previous_version != record.memo_version;
	records.push_back(std::move(record));
	return insertion;
}

optional<MemoInsertion> NativeCandidateSink::InsertPlanCandidate(RuleId rule, GroupExpressionId source, GroupId target,
                                                                 NativeCandidatePlan candidate,
                                                                 vector<idx_t> output_mapping) {
	budget.CheckInterrupt();
	if (!rule.IsValid() || memo.ResolveGroup(memo.GetExpressionGroup(source)) != memo.ResolveGroup(target)) {
		throw InternalException("Native plan candidate requires a rule and source in the target group");
	}
	auto &root = candidate.GetRootSnapshot();
	if (output_mapping.empty()) {
		for (idx_t i = 0; i < root.GetOutputBindings().size(); i++) {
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
	    target, std::move(candidate), std::move(output_mapping),
	    [&]() { return budget.TryConsumeWork(SearchWork::INSERT); }, [&]() { budget.CheckInterrupt(); });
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
