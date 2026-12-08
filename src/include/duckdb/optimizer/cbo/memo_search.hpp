#pragma once

#include "duckdb/optimizer/cbo/memo.hpp"
#include "duckdb/optimizer/cbo/search_scheduler.hpp"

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
	void SetImplementations(PhysicalCandidateProvider &implementations);
	void Prepare(idx_t stage = 0);
	bool HasExplorationRules() const;
	MemoState GetState(GroupId group) const;
	SearchTaskId ScheduleExploration(SearchScheduler &scheduler, GroupId group);
	SearchTaskId ScheduleAllExploration(SearchScheduler &scheduler);
	SearchTaskId ScheduleImplementation(SearchScheduler &scheduler, GroupId group);
	void BeginOptimization(GroupId group);
	void CompleteOptimization(GroupId group);
	void Clear() noexcept;

private:
	struct State;
	unique_ptr<State> state;
};
} // namespace duckdb
