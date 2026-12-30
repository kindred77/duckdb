#pragma once

#include "../cost/order_cost.hpp"
#include "../cost/selected_cost.hpp"
#include "../xforms/implementation_matcher.hpp"
#include "input_requirements.hpp"

namespace duckdb {
namespace cbo {

struct CandidatePreparation {
	CandidatePreparation(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics,
	                     const NativeRuleRegistry &registry)
	    : query(context, memo, statistics, registry) {
	}

	SearchSnapshot query;
	RecipeCatalog recipes {query};
	InputRequirements inputs {query};
	ImplementationMatcher rules {query};
	SelectedCost cost {query, recipes};

	vector<SearchCandidate> GetSeedCandidates(GroupId group, const RequiredProperties &required,
	                                          const SearchEnvironment &environment, SearchBudget &budget,
	                                          PhysicalOperatorId preferred);
	SearchCandidateBatch Prepare(GroupId group, GroupExpressionId physical_expression,
	                             const RequiredProperties &required, const SearchEnvironment &environment,
	                             SearchBudget &budget, optional_ptr<RequestCursor> cursor);

private:
	struct PreparedTemplate {
		idx_t version;
		StatisticsVersion statistics;
		RequiredProperties required;
		SearchEnvironment environment;
		vector<SearchCandidate> candidates;
		idx_t stage;

		bool Matches(idx_t current, const StatisticsVersion &stats, const RequiredProperties &request,
		             const SearchEnvironment &env, idx_t current_stage) const {
			return version == current && statistics == stats && stage == current_stage && required == request &&
			       environment == env;
		}
	};
	unordered_map<idx_t, unique_ptr<PreparedTemplate>> seeds;
	unordered_map<idx_t, unique_ptr<PreparedTemplate>> templates;
	vector<SearchCandidate> BuildSeeds(GroupId group, const RequiredProperties &required,
	                                   const SearchEnvironment &environment, SearchBudget &budget,
	                                   PhysicalOperatorId preferred = PhysicalOperatorId());

	struct EnforcementProgress {
		OrderEnforcement sort;
		unique_ptr<PendingRecipe> completion;
		Memo::SlotMappingProgress walk;
	};

	struct Preparation final : RequestCursor::State {
		GroupId group;
		idx_t version;
		GroupExpressionId physical;
		RequiredProperties required;
		SearchEnvironment environment;
		optional_ptr<SearchBudget> budget;
		idx_t validated = 0;
		RequestProgress request;
		EnforcementProgress enforcement;
	};

	vector<SearchCandidate> SourceSeedCandidates(GroupId group, const RequiredProperties &required,
	                                             const SearchEnvironment &environment, NativeCandidateWork &work);
	CostRelation EstimateRelation(const NativeStatisticsEstimate &estimate);
	CostRelation RepresentativeRelation(GroupId group);
	optional<SearchCandidate> Build(const PhysicalExpressionDescriptor &physical, const vector<GroupId> &children,
	                                const RequiredProperties &required, const SearchEnvironment &environment,
	                                NativeCandidateWork &work, optional_ptr<RequestProgress> resume = nullptr);
	bool PrepareProperties(SearchCandidate &result, DerivedProperties properties, RequestCostInputs &request_inputs,
	                       RequestProgress &progress, bool resume);
	SearchCandidate CompleteCandidate(PendingRecipe &&completion, NativePhysicalImplementation implementation,
	                                  const RequiredProperties &required, const SearchEnvironment &environment,
	                                  NativeCandidateWork &work, optional_ptr<unique_ptr<PendingRecipe>> pending,
	                                  optional_ptr<Memo::SlotMappingProgress> walk);
	SearchCandidate CompleteCandidate(PendingRecipe &cursor, NativePhysicalImplementation implementation,
	                                  const RequiredProperties &required, const SearchEnvironment &environment,
	                                  NativeCandidateWork &work, optional_ptr<Memo::SlotMappingProgress> walk);
	optional<SearchCandidate> Sort(GroupId group, const RequiredProperties &required,
	                               const SearchEnvironment &environment, NativeCandidateWork &work,
	                               optional_ptr<EnforcementProgress> resume = nullptr);
	SearchCandidate PreparePublication(const PhysicalExpressionDescriptor &descriptor, NativeCandidateWork &work,
	                                   InputLayout &layout, const RequiredProperties &required);
};

} // namespace cbo
} // namespace duckdb
