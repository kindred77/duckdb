#include "duckdb/optimizer/cbo/native_filter_properties.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"

namespace duckdb {

NativeFilterProperties::NativeFilterProperties(Optimizer &optimizer_p, const Memo &memo_p, SearchBudget &budget_p)
    : optimizer(optimizer_p), memo(memo_p), budget(budget_p) {
}

void NativeFilterProperties::Refresh() {
	if (version != memo.GetVersion()) {
		safe.clear();
		guarantees.clear();
		visiting.clear();
		version = memo.GetVersion();
	}
}

bool NativeFilterProperties::AppendDependencyKey(GroupId group, vector<idx_t> &key) {
	Refresh();
	vector<GroupId> pending {group};
	unordered_set<idx_t> seen;
	while (!pending.empty()) {
		if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
			return false;
		}
		auto input = pending.back();
		pending.pop_back();
		auto canonical = memo.ResolveGroup(input);
		key.push_back(input.index);
		key.push_back(canonical.index);
		auto slots = memo.GetGroupSlotMapping(input, canonical);
		key.push_back(slots.size());
		for (auto slot : slots) {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
				return false;
			}
			key.push_back(slot);
		}
		if (!seen.insert(canonical.index).second) {
			key.push_back(DConstants::INVALID_INDEX);
			continue;
		}
		auto expressions = memo.GetLogicalGroupExpressions(canonical);
		key.push_back(expressions.size());
		for (auto expression : expressions) {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
				return false;
			}
			key.push_back(expression.index);
			auto &children = memo.GetChildGroups(expression);
			key.push_back(children.size());
			for (auto child : children) {
				key.push_back(child.index);
				pending.push_back(child);
			}
		}
	}
	return true;
}

bool NativeFilterProperties::IsRewriteSafe(GroupId group) {
	Refresh();
	return IsRewriteSafe(group, 0);
}

bool NativeFilterProperties::IsRewriteSafe(GroupId group, idx_t depth) {
	if (!budget.TryConsumeWork(SearchWork::GENERATE) || depth >= memo.GetMaximumDepth()) {
		return false;
	}
	group = memo.ResolveGroup(group);
	auto found = safe.find(group.index);
	if (found != safe.end()) {
		return found->second;
	}
	if (!visiting.insert(group.index).second) {
		return false;
	}
	struct VisitScope {
		VisitScope(unordered_set<idx_t> &visited_p, idx_t group_p) : visited(visited_p), group(group_p) {
		}
		~VisitScope() {
			visited.erase(group);
		}
		unordered_set<idx_t> &visited;
		idx_t group;
	} scope(visiting, group.index);
	bool result = true;
	for (auto expression : memo.GetLogicalGroupExpressions(group)) {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			result = false;
			break;
		}
		auto &op = memo.GetOperatorSnapshot(expression).GetOperator();
		result = result && MemoPattern::CreateFilterRegionPattern().CanMatchRoot(
		                       op.type, memo.GetChildGroups(expression).size()) &&
		         !memo.GetPartitionedSource(expression).IsValid() && !op.HasVolatileExpressions() &&
		         !op.HasSideEffects();
		LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *value) {
			result = result && budget.TryConsumeWork(SearchWork::GENERATE) && !(*value)->HasParameter();
		});
		for (auto child : memo.GetChildGroups(expression)) {
			result = result && IsRewriteSafe(child, depth + 1);
		}
		if (!result) {
			break;
		}
	}
	if (!budget.IsExhausted()) {
		safe.emplace(group.index, result);
	}
	return result;
}

bool NativeFilterProperties::CollectGuaranteedFilters(GroupId group, const BoundColumnRefExpression &column,
                                                       vector<unique_ptr<Expression>> &result) {
	Refresh();
	return Collect(group, column, result, 0);
}

bool NativeFilterProperties::Collect(GroupId group, const BoundColumnRefExpression &column,
                                     vector<unique_ptr<Expression>> &result, idx_t depth) {
	if (!budget.TryConsumeWork(SearchWork::GENERATE) || depth >= memo.GetMaximumDepth()) {
		return false;
	}
	auto &bindings = memo.GetOriginalOutputBindings(group);
	idx_t slot = 0;
	while (slot < bindings.size() && bindings[slot] != column.Binding()) {
		slot++;
	}
	if (slot == bindings.size() || column.Depth()) {
		throw InternalException("Native filter property requested an invalid group column");
	}
	auto representative = memo.GetRepresentativeExpressionId(group);
	auto slots = memo.GetGroupSlotMapping(group, memo.GetExpressionGroup(representative));
	if (!column.GetReturnType().EqualsIncludingCollation(
	        memo.GetOperatorSnapshot(representative).GetOperator().types[slots[slot]])) {
		throw InternalException("Native filter property requested an incompatible group column type");
	}
	auto cached = guarantees.find(group.index);
	if (cached != guarantees.end()) {
		auto found = cached->second.find(slot);
		if (found != cached->second.end()) {
			for (auto &filter : found->second) {
				if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				result.push_back(filter->Copy());
			}
			return true;
		}
	}
	vector<unique_ptr<Expression>> inferred;
	for (auto expression : memo.GetLogicalGroupExpressions(group)) {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			return false;
		}
		MemoBinding binding {group, expression, version, {}};
		for (auto child : memo.GetChildGroups(expression)) {
			binding.children.push_back({child, GroupExpressionId(), version, {}});
		}
		auto fragment = NativeRuleFragment::CopyBinding(memo, binding, budget, optimizer.binder);
		if (!fragment) {
			if (budget.IsExhausted()) {
				return false;
			}
			continue;
		}
		auto mapped = column.WithBinding(fragment->GetOutputBindings()[slot]);
		vector<unique_ptr<Expression>> filters;
		bool complete = true;
		FilterPushdown::CollectGuaranteedFilters(
		    *fragment->GetPlan(), mapped->Cast<BoundColumnRefExpression>(), filters,
		    [&](LogicalOperator &op, const BoundColumnRefExpression &key, vector<unique_ptr<Expression>> &values) {
			    if (&op == fragment->GetPlan().get()) {
				    return false;
			    }
			    auto input = fragment->GetInputGroup(op);
			    if (!input) {
				    return false;
			    }
			    complete = Collect(*input, key, values, depth + 1) && complete;
			    return true;
		    });
		if (!complete) {
			return false;
		}
		for (auto &filter : filters) {
			auto value = ExpressionIterator::ReplaceExpression(*filter, *mapped, column);
			bool duplicate = false;
			for (auto &existing : inferred) {
				if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				duplicate = duplicate || existing->Equals(*value);
			}
			if (!duplicate) {
				inferred.push_back(std::move(value));
			}
		}
	}
	if (memo.GetVersion() != version) {
		throw InternalException("Memo changed during native filter property derivation");
	}
	vector<unique_ptr<Expression>> saved;
	for (auto &value : inferred) {
		saved.push_back(value->Copy());
		result.push_back(std::move(value));
	}
	guarantees[group.index].emplace(slot, std::move(saved));
	return true;
}

} // namespace duckdb
