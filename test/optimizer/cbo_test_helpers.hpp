#pragma once

#include "duckdb/optimizer/cbo/search_engine.hpp"
#include <functional>

namespace duckdb {

inline SearchTaskId ScheduleTaskForTest(SearchScheduler &scheduler, SearchTaskKey key, std::function<bool()> callback) {
	class FunctionJob final : public SearchJob {
	public:
		explicit FunctionJob(std::function<bool()> callback) : callback(std::move(callback)) {
		}
		SearchJobResult Execute() override {
			return callback() ? SearchJobResult::COMPLETED : SearchJobResult::YIELD;
		}

	private:
		std::function<bool()> callback;
	};
	return scheduler.ScheduleJob(key, callback ? make_uniq<FunctionJob>(std::move(callback)) : nullptr);
}

inline SearchCandidateBatch CollectCandidatesForTest(PhysicalCandidateProvider &provider, Memo &memo, GroupId group,
                                                     const RequiredProperties &required,
                                                     const SearchEnvironment &environment, SearchBudget &budget) {
	SearchCandidateBatch result;
	for (auto expression : memo.GetLogicalGroupExpressions(group)) {
		auto batch = provider.GetImplementationTemplates(expression, budget);
		for (auto &entry : batch.expressions) {
			auto inserted = memo.InsertPhysicalExpression(std::move(entry.physical), std::move(entry.children),
			                                              [&]() { return budget.TryConsumeWork(SearchWork::INSERT); });
			if (!inserted) {
				result.complete = false;
				return result;
			}
			auto prepared = provider.PrepareCandidate(inserted->expression, required, environment, budget);
			for (auto &candidate : prepared.candidates) {
				result.candidates.push_back(std::move(candidate));
			}
			if (!prepared.complete) {
				result.complete = false;
				return result;
			}
		}
		if (!batch.complete) {
			result.complete = false;
			return result;
		}
	}
	// Inspect enforcer metadata without executing a search in these provider unit tests.
	CostContext inspection;
	inspection.key.group = group;
	inspection.key.required = required;
	inspection.key.environment = environment;
	auto enforcers = provider.GetEnforcers(inspection, budget);
	for (auto &candidate : enforcers.candidates) {
		result.candidates.push_back(std::move(candidate));
	}
	result.complete = enforcers.complete;
	return result;
}

} // namespace duckdb
