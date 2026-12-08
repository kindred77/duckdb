#pragma once

#include "duckdb/optimizer/cbo/search_engine.hpp"

namespace duckdb {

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
	auto enforcers = provider.GetEnforcers(group, required, environment, budget);
	for (auto &candidate : enforcers.candidates) {
		result.candidates.push_back(std::move(candidate));
	}
	result.complete = enforcers.complete;
	return result;
}

} // namespace duckdb
