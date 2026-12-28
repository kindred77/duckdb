#pragma once

#include "duckdb/optimizer/cbo/search/memo_expression_handle.hpp"
#include "duckdb/optimizer/cbo/search/search_scheduler.hpp"

namespace duckdb {

class Optimizer;
class BoundColumnRefExpression;
class TableFilterSet;

//! Compare scan filters in their stored positional coordinates.
bool NativeScanFiltersEqual(const TableFilterSet &left, const TableFilterSet &right,
                            const std::function<void()> &checkpoint = {});

//! Query-local native facts in the requested group's original output coordinates.
class NativeFilterProperties {
public:
	NativeFilterProperties(Optimizer &optimizer, const Memo &memo, SearchBudget &budget);
	~NativeFilterProperties();
	//! Append an exact query-local input identity after completing all dependencies.
	bool AppendDependencyKey(GroupId group, vector<idx_t> &key);
	bool IsRewriteSafe(GroupId group);
	//! Availability of the same native pruning hint is not a row constraint.
	bool HasAppliedOptionalFilter(GroupId group, const Expression &filter);
	bool IsFilterImplied(GroupId group, const Expression &filter);
	bool CollectGuaranteedFilters(GroupId group, const BoundColumnRefExpression &column,
	                              vector<unique_ptr<Expression>> &result);

private:
	struct DependencyBuild;
	struct SafetyBuild;
	struct FilterSearch;
	struct GuaranteeBuild;
	struct DependencyKeyHash {
		idx_t operator()(const vector<idx_t> &key) const;
	};
	void Refresh();
	void CheckGroup(GroupId group);
	bool BuildDependencyKey(GroupId group, DependencyBuild &build);
	optional_ptr<const MemoOutputLayout> GetOutputLayout(GroupId group, Memo::SlotMappingProgress &progress);
	optional_ptr<MemoExpressionHandle> GetExpressionHandle(GroupId group, GroupExpressionId expression,
	                                                       optional_ptr<bool> charged = nullptr);
	bool FindInputFilter(GroupId group, const Expression &filter, bool hint);
	optional<bool> ResumeInputFilter(FilterSearch &search, const Expression &filter);
	optional<bool> BuildRewriteSafety(SafetyBuild &build);
	bool Collect(GuaranteeBuild &build, const BoundColumnRefExpression &root_column);

private:
	Optimizer &optimizer;
	const Memo &memo;
	SearchBudget &budget;
	idx_t version = DConstants::INVALID_INDEX;
	unordered_map<idx_t, GroupPropertyVersion> property_versions;
	struct HandleEntry {
		unique_ptr<MemoExpressionHandle::InputProgress> progress;
		unique_ptr<MemoExpressionHandle> handle;
	};
	struct GroupHandles {
		MemoExpressionHandle::BindingIndex outputs;
		optional<MemoOutputLayout> layout;
		idx_t layout_revision = DConstants::INVALID_INDEX;
		unordered_map<idx_t, HandleEntry> expressions;
	};
	unordered_map<idx_t, GroupHandles> handles;
	unordered_map<idx_t, idx_t> dependency_ids;
	unordered_map<vector<idx_t>, idx_t, DependencyKeyHash> dependency_keys;
	unordered_map<idx_t, unique_ptr<DependencyBuild>> dependency_builds;
	unordered_map<idx_t, bool> safe;
	unordered_map<idx_t, unordered_map<idx_t, vector<unique_ptr<Expression>>>> guarantees;
	unordered_map<idx_t, unique_ptr<SafetyBuild>> safety_builds;
	unordered_map<idx_t, vector<unique_ptr<FilterSearch>>> filter_searches;
	unordered_map<idx_t, column_binding_map_t<unique_ptr<GuaranteeBuild>>> guarantee_builds;
};

} // namespace duckdb
