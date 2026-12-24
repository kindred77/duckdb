#pragma once
#include "implementation_matcher.hpp"
#include "order_enforcer.hpp"
#include "expression_request.hpp"

namespace duckdb {
namespace cbo {

struct SeedPlanner {
	SearchSnapshot &query;
	InputRequirements &inputs;
	ImplementationMatcher &rules;
	ExpressionRequest &expressions;
	OrderEnforcer &enforcer;
	vector<SearchCandidate> Seeds(GroupId group, const RequiredProperties &required,
	                              const SearchEnvironment &environment, SearchBudget &budget, bool alternatives);
	vector<SearchCandidate> SourceSeedCandidates(GroupId group, const RequiredProperties &required,
	                                             const SearchEnvironment &environment, NativeCandidateWork &work);
	optional<SearchCandidate> GetSeedCandidate(GroupId group, const RequiredProperties &required,
	                                           const SearchEnvironment &environment, SearchBudget &budget);
	vector<SearchCandidate> GetSeedCandidates(GroupId group, const RequiredProperties &required,
	                                          const SearchEnvironment &environment, SearchBudget &budget);
};

} // namespace cbo
} // namespace duckdb
