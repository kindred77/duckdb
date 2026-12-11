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
	bool CollectGuaranteedFilters(GroupId group, const BoundColumnRefExpression &column,
	                              vector<unique_ptr<Expression>> &result);

private:
	void Refresh();
	bool IsRewriteSafe(GroupId group, idx_t depth);
	bool Collect(GroupId group, const BoundColumnRefExpression &column, vector<unique_ptr<Expression>> &result,
	             idx_t depth);

private:
	Optimizer &optimizer;
	const Memo &memo;
	SearchBudget &budget;
	idx_t version = DConstants::INVALID_INDEX;
	unordered_map<idx_t, bool> safe;
	unordered_map<idx_t, unordered_map<idx_t, vector<unique_ptr<Expression>>>> guarantees;
	unordered_set<idx_t> visiting;
};

} // namespace duckdb
