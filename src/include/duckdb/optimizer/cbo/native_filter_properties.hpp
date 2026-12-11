#pragma once

#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"

namespace duckdb {

class Optimizer;
class BoundColumnRefExpression;

//! Query-local native facts in the requested group's original output coordinates.
class NativeFilterProperties {
public:
	NativeFilterProperties(Optimizer &optimizer, const Memo &memo, SearchBudget &budget);
	bool AppendDependencyKey(GroupId group, vector<idx_t> &key);
	bool IsRewriteSafe(GroupId group);
	//! Availability of the same native pruning hint is not a row constraint.
	bool HasAppliedOptionalFilter(GroupId group, const Expression &filter);
	bool IsFilterImplied(GroupId group, const Expression &filter);
	bool CollectGuaranteedFilters(GroupId group, const BoundColumnRefExpression &column,
	                              vector<unique_ptr<Expression>> &result);

private:
	void Refresh();
	optional_ptr<NativeRuleFragment> GetExpressionFragment(GroupId group, GroupExpressionId expression);
	bool FindInputFilter(GroupId group, const Expression &filter, idx_t depth, bool hint);
	bool IsRewriteSafe(GroupId group, idx_t depth);
	bool Collect(GroupId group, const BoundColumnRefExpression &column, vector<unique_ptr<Expression>> &result,
	             idx_t depth);

private:
	Optimizer &optimizer;
	const Memo &memo;
	SearchBudget &budget;
	idx_t version = DConstants::INVALID_INDEX;
	unordered_map<idx_t, unordered_map<idx_t, unique_ptr<NativeRuleFragment>>> fragments;
	unordered_map<idx_t, bool> safe;
	unordered_map<idx_t, unordered_map<idx_t, vector<unique_ptr<Expression>>>> guarantees;
	unordered_set<idx_t> visiting;
};

} // namespace duckdb
