#pragma once

#include "duckdb/optimizer/cbo/search_engine.hpp"
#include "duckdb/execution/native_physical_plan_builder.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"

namespace duckdb {

struct NativePhysicalCandidateRecipe {
	GroupExpressionId expression;
	NativePhysicalImplementation implementation;
	OrderSpec enforced_order;
	idx_t memo_version;
	idx_t estimated_cardinality;
	vector<BoundOrderByNode> enforced_keys;
	vector<shared_ptr<const BaseStatistics>> group_statistics;
};

//! Query-local fixed native implementations. Registration never constructs a physical operator.
class NativePhysicalCandidateProvider : public PhysicalCandidateProvider {
public:
	NativePhysicalCandidateProvider(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics);
	~NativePhysicalCandidateProvider() override;
	idx_t GetVersion() const override;
	StatisticsVersion GetStatisticsVersion() const;
	vector<PropertyColumn> GetOutputColumns(GroupId group, SearchBudget &budget);
	const NativePhysicalCandidateRecipe &GetRecipe(ImplementationId implementation) const;
	optional<SearchCandidate> GetSeedCandidate(GroupId group, const RequiredProperties &required,
	                                           const SearchEnvironment &environment, SearchBudget &budget) override;
	SearchCandidateBatch GetCandidates(GroupId group, const RequiredProperties &required,
	                                   const SearchEnvironment &environment, SearchBudget &budget) override;

private:
	struct State;
	unique_ptr<State> state;
};
} // namespace duckdb
