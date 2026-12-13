#pragma once

#include "duckdb/common/enums/order_preservation_type.hpp"

#include "duckdb/optimizer/cbo/search_engine.hpp"
#include "duckdb/execution/native_physical_plan_builder.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"

namespace duckdb {
class NativeLimitedDistinctPlan;
class NativeAggregateRecipe;
class NativeTableInOutInputPlan;

struct NativePhysicalSourceCapabilities {
	OrderPreservationType source_order = OrderPreservationType::INSERTION_ORDER;
	bool supports_batch_index = false;
};

struct NativePhysicalCandidateRecipe {
	GroupExpressionId expression;
	NativePhysicalImplementation implementation;
	OrderSpec enforced_order;
	idx_t memo_version;
	idx_t estimated_cardinality;
	vector<BoundOrderByNode> enforced_keys;
	vector<shared_ptr<const BaseStatistics>> group_statistics;
	shared_ptr<const NativeWindowRecipe> window_program;
	shared_ptr<const NativeAggregateRecipe> aggregate_program;
	shared_ptr<const NativeSampleRecipe> sample_program;
	PhysicalOperatorId physical_operator;
	shared_ptr<const NativeCTEParameters> cte_parameters;
	shared_ptr<const TableScanPlan> scan_program;
	shared_ptr<const NativeTableInOutInputPlan> table_in_out_program;
	shared_ptr<const NativeLimitedDistinctPlan> limited_distinct_program;
	idx_t memo_revision = 0;
};

//! Query-local fixed native implementations. Registration never constructs a physical operator.
class NativePhysicalCandidateProvider : public PhysicalCandidateProvider {
public:
	NativePhysicalCandidateProvider(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics);
	~NativePhysicalCandidateProvider() override;
	idx_t GetVersion() const override;
	OptimizationLevel GetOptimizationLevel(GroupExpressionId expression,
	                                       PhysicalOperatorId implementation) const override;
	StatisticsVersion GetStatisticsVersion() const;
	vector<PropertyColumn> GetOutputColumns(GroupId group, SearchBudget &budget);
	//! Structural unique keys in the requested group's stable output slots; never estimated NDV.
	vector<vector<idx_t>> GetUniqueSets(GroupId group, SearchBudget &budget);
	optional<vector<column_t>> GetSingleValuePartitionColumns(const CostContext &input, const vector<idx_t> &columns,
	                                                          SearchBudget &budget);

	const NativePhysicalCandidateRecipe &GetRecipe(ImplementationId implementation) const;
	//! Native source facts of the selected recipe graph, without constructing operators or execution state.
	NativePhysicalSourceCapabilities GetSourceCapabilities(const CostContext &input, SearchBudget &budget,
	                                                       bool initial = true) const;
	optional<SearchCandidate> GetSeedCandidate(GroupId group, const RequiredProperties &required,
	                                           const SearchEnvironment &environment, SearchBudget &budget) override;
	vector<SearchCandidate> GetSeedCandidates(GroupId group, const RequiredProperties &required,
	                                          const SearchEnvironment &environment, SearchBudget &budget) override;
	ImplementationTemplateBatch GetImplementationTemplates(GroupExpressionId expression, SearchBudget &budget) override;
	SearchCandidateBatch PrepareCandidate(GroupExpressionId physical, const RequiredProperties &required,
	                                      const SearchEnvironment &environment, SearchBudget &budget) override;
	SearchCandidateBatch GetEnforcers(const CostContext &selected, SearchBudget &budget) override;
	optional<RequiredProperties> GetCTEProducerRequest(const CostContext &selected, SearchBudget &budget) override;

private:
	struct State;
	unique_ptr<State> state;
};
} // namespace duckdb
