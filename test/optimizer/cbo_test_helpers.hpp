#pragma once

#include "duckdb/optimizer/cbo/engine/search_engine.hpp"
#include <functional>

namespace duckdb {

inline optional<SearchCandidate> FirstSeedForTest(PhysicalCandidateProvider &provider, GroupId group,
                                                  const RequiredProperties &required,
                                                  const SearchEnvironment &environment, SearchBudget &budget) {
	auto seeds = provider.GetSeedCandidates(group, required, environment, budget);
	return seeds.empty() ? nullopt : optional<SearchCandidate>(std::move(seeds.front()));
}

struct CollectedTemplates {
	ImplementationTemplateCursor batch;
	vector<ImplementationTemplate> expressions;
	bool complete = false;
};

//! Keep inspection copies while releasing production batches at each rule boundary.
inline bool AppendTemplatesForTest(PhysicalCandidateProvider &provider, GroupExpressionId expression,
                                   SearchBudget &budget, CollectedTemplates &result) {
	auto &cursor = result.batch;
	for (;;) {
		const auto first = cursor.expressions.size();
		const bool ready = provider.AppendImplementationTemplates(expression, budget, cursor);
		for (idx_t i = first; i < cursor.expressions.size(); ++i) {
			result.expressions.push_back(cursor.expressions[i]);
		}
		if (!ready) {
			return false;
		}
		const bool more = cursor.more_rules;
		cursor.ReleaseRule();
		if (!more) {
			result.complete = true;
			return true;
		}
	}
}

inline CollectedTemplates CollectTemplatesForTest(PhysicalCandidateProvider &provider, GroupExpressionId expression,
                                                  SearchBudget &budget) {
	CollectedTemplates result;
	AppendTemplatesForTest(provider, expression, budget, result);
	return result;
}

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
		auto batch = CollectTemplatesForTest(provider, expression, budget);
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
	auto inspection_key = make_shared_ptr<OptimizationContextKey>();
	inspection_key->group = group;
	inspection_key->required = required;
	inspection_key->environment = environment;
	CostContext inspection(std::move(inspection_key));
	auto enforcers = provider.GetEnforcers(inspection, budget);
	for (auto &candidate : enforcers.candidates) {
		result.candidates.push_back(std::move(candidate));
	}
	result.complete = enforcers.complete;
	return result;
}

} // namespace duckdb
