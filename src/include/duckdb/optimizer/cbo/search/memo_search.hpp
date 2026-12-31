#pragma once

#include "duckdb/optimizer/cbo/search/memo.hpp"
#include "duckdb/optimizer/cbo/search/search_scheduler.hpp"

namespace duckdb {
class NativeRuleSearch;
class PhysicalCandidateProvider;

class MemoSearch {
public:
	MemoSearch(Memo &memo, SearchBudget &budget, optional_ptr<NativeRuleSearch> rules = nullptr,
	           optional_ptr<PhysicalCandidateProvider> implementations = nullptr);
	~MemoSearch();
	MemoSearch(const MemoSearch &) = delete;
	MemoSearch &operator=(const MemoSearch &) = delete;
	static vector<bool> RuleMask(const vector<RuleId> &selection, idx_t rule_count, SearchBudget &budget);
	vector<bool> SelectExplorationRules(const optional<vector<RuleId>> &selection) const;
	void Prepare(idx_t stage = 0, optional<vector<bool>> exploration_rules = nullopt);
	//! Enabled rules after applying the prepared stage's restrictions.
	const vector<bool> &GetExplorationRules() const;
	bool HasExplorationRules() const;
	MemoState GetState(GroupId group) const;
	SearchTaskId ScheduleExploration(SearchScheduler &scheduler, GroupId group);
	SearchTaskId ScheduleAllExploration(SearchScheduler &scheduler);
	SearchTaskId ScheduleImplementation(SearchScheduler &scheduler, GroupId group);
	void BeginOptimization(GroupId group);
	void CompleteOptimization(GroupId group);
	void Clear() noexcept;

private:
	friend class NativeRuleSearch;
	idx_t GetExplorationStage() const;
	idx_t GetExplorationRuleCount() const;

	struct State;
	unique_ptr<State> state;
};
} // namespace duckdb
