#pragma once

#include "duckdb/optimizer/cbo/cost_model.hpp"
#include "duckdb/optimizer/cbo/statistics_provider.hpp"

namespace duckdb {

struct ImplementationId : public TypedIndex<ImplementationId> {
	using TypedIndex::TypedIndex;
};

struct OptimizationContextId : public TypedIndex<OptimizationContextId> {
	using TypedIndex::TypedIndex;
};

struct SearchEnvironment {
	LocalTopology topology;
	CostResources resources;
	idx_t correlation = 0;
	idx_t configuration = 0;
	idx_t capabilities = 0;
	idx_t resource_version = 0;
	double executions = 1;
	bool operator==(const SearchEnvironment &other) const;
};

struct OptimizationContextKey {
	GroupId group;
	RequiredProperties required;
	StatisticsVersion statistics {};
	idx_t implementations = 0;
	SearchEnvironment environment;
	bool operator==(const OptimizationContextKey &other) const;
};

struct BestPlan {
	OptimizationContextId context;
	OptimizationContextKey key;
	ImplementationId implementation;
	GroupExpressionId expression;
	GroupExpressionId physical_expression;
	bool enforcer = false;
	DerivedProperties properties;
	CostEstimate cost;
	vector<shared_ptr<const BestPlan>> children;
	//! Session-local identity for bounded comparisons of shared selection graphs.
	idx_t selection = 0;
};

struct ChildOptimizationRequest {
	ChildOptimizationRequest(RequiredProperties required) : required(std::move(required)) {
	}
	RequiredProperties required;
	optional<SearchEnvironment> environment;
};

struct FinalizedCandidate {
	ImplementationId implementation;
	DerivedProperties properties;
	CostInput cost;
};

struct SearchCandidate {
	ImplementationId implementation;
	PhysicalOperatorId physical_operator;
	GroupExpressionId expression;
	GroupExpressionId physical_expression;
	//! The provider validates a fixed construction recipe before marking this true.
	bool executable = false;
	bool enforcer = false;
	vector<GroupId> children;
	CostInput cost;
	//! Freeze the selected child-dependent recipe before validating properties or comparing costs.
	std::function<optional<FinalizedCandidate>(const RequiredProperties &, const SearchEnvironment &,
	                                           const vector<shared_ptr<const BestPlan>> &, SearchBudget &, bool)>
	    finalize;
	std::function<ChildOptimizationRequest(idx_t, const RequiredProperties &,
	                                       const vector<reference<const DerivedProperties>> &)>
	    child_request;
	std::function<DerivedProperties(const RequiredProperties &, const vector<reference<const DerivedProperties>> &)>
	    derive;
};

struct SearchCandidateBatch {
	vector<SearchCandidate> candidates;
	bool complete = true;
};

class PhysicalCandidateProvider {
public:
	virtual ~PhysicalCandidateProvider() = default;
	//! Changes when the available implementations or their semantics change, not for cache population.
	virtual idx_t GetVersion() const = 0;
	virtual optional<SearchCandidate> GetSeedCandidate(GroupId group, const RequiredProperties &required,
	                                                   const SearchEnvironment &environment, SearchBudget &budget) = 0;
	//! A bounded set of native incumbent choices, independent of optional exploration.
	virtual vector<SearchCandidate> GetSeedCandidates(GroupId group, const RequiredProperties &required,
	                                                  const SearchEnvironment &environment, SearchBudget &budget) {
		vector<SearchCandidate> result;
		auto seed = GetSeedCandidate(group, required, environment, budget);
		if (seed) {
			result.push_back(std::move(*seed));
		}
		return result;
	}
	//! Enumeration checks the shared budget and returns complete=false when it stops early.
	virtual SearchCandidateBatch GetCandidates(GroupId group, const RequiredProperties &required,
	                                           const SearchEnvironment &environment, SearchBudget &budget) = 0;
};

enum class SearchOutcome : uint8_t { COMPLETED, NO_FEASIBLE_PLAN, BUDGET_WITH_PLAN, BUDGET_WITHOUT_PLAN };

struct SearchResult {
	SearchOutcome outcome;
	shared_ptr<const BestPlan> best;
};

class SearchEngine {
public:
	SearchEngine(Memo &memo, NativeStatisticsProvider &statistics, SearchBudget &budget,
	             PhysicalCandidateProvider &implementations, bool enable_pruning = true,
	             idx_t maximum_contexts = 100000);
	~SearchEngine();
	SearchEngine(const SearchEngine &) = delete;
	SearchEngine &operator=(const SearchEngine &) = delete;
	shared_ptr<const BestPlan> CreateIncumbent(GroupId group, RequiredProperties required,
	                                           SearchEnvironment environment = {});
	SearchResult Optimize(GroupId group, RequiredProperties required, SearchEnvironment environment = {});
	idx_t GetContextCount() const;
	idx_t GetPrunedCandidateCount() const;
	idx_t GetFrontierComparisonCount() const;

private:
	struct State;
	unique_ptr<State> state;
};

} // namespace duckdb
