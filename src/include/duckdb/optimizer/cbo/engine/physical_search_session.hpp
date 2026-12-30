#pragma once
#include "duckdb/optimizer/cbo/engine/selection_catalog.hpp"
#include "duckdb/optimizer/cbo/xforms/implementation_offers.hpp"

namespace duckdb {
class NativeRuleRegistry;

class PhysicalSearchSession : public PhysicalCandidateProvider, public SelectionCatalog {
public:
	PhysicalSearchSession(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics);
	PhysicalSearchSession(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics,
	                      const NativeRuleRegistry &registry, optional_ptr<SearchTaskProfile> profile = nullptr);
	~PhysicalSearchSession() override;
	idx_t GetVersion() const override;
	bool CanBoundRootCost(const OptimizationContextKey &root) const override;
	StatisticsVersion GetStatisticsVersion() const override;
	vector<PropertyColumn> GetOutputColumns(GroupId group, SearchBudget &budget);
	//! Structural unique keys in the requested group's stable output slots; never estimated NDV.
	vector<vector<idx_t>> GetUniqueSets(GroupId group, SearchBudget &budget);
	optional<vector<column_t>> GetSingleValuePartitionColumns(const CostContext &input, const vector<idx_t> &columns,
	                                                          SearchBudget &budget) const;

	const NativeCandidateParameters &GetParameters(const SearchCandidate &candidate) const;
	const NativeCandidateParameters &GetParameters(const FinalizedCandidate &candidate) const;
	const NativeCandidateParameters &GetParameters(const CostContext &selected) const override;
	//! Native source facts of the selected graph, without constructing operators or execution state.
	PhysicalSourceCapabilities GetSourceCapabilities(const CostContext &input, SearchBudget &budget,
	                                                 bool initial = true) const;
	vector<SearchCandidate> GetSeedCandidates(GroupId group, const RequiredProperties &required,
	                                          const SearchEnvironment &environment, SearchBudget &budget,
	                                          optional_ptr<const cbo::PhysicalBinding> previous = nullptr) override;
	bool AppendImplementationTemplates(GroupExpressionId expression, SearchBudget &budget,
	                                   ImplementationTemplateCursor &cursor) override;
	SearchCandidateBatch PrepareCandidate(GroupExpressionId physical, const RequiredProperties &required,
	                                      const SearchEnvironment &environment, SearchBudget &budget,
	                                      optional_ptr<RequestCursor> cursor = nullptr) override;
	SearchCandidateBatch GetEnforcers(const CostContext &selected, SearchBudget &budget,
	                                  optional_ptr<RequestCursor> cursor = nullptr) override;

private:
	unique_ptr<cbo::CandidatePreparation> state;
};
} // namespace duckdb
