#pragma once
#include "duckdb/optimizer/cbo/implementation_offers.hpp"

#include "duckdb/common/enums/order_preservation_type.hpp"

#include "duckdb/optimizer/cbo/search_engine.hpp"
#include "duckdb/execution/native_physical_plan_builder.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"

#include <variant>

namespace duckdb {

class NativeRuleRegistry;
void RegisterNativeImplementationRules(NativeRuleRegistry &registry);

class NativeLimitedDistinctPlan;
class NativeAggregateRecipe;
class NativeTableInOutInputPlan;

struct NativePhysicalSourceCapabilities {
	OrderPreservationType source_order = OrderPreservationType::INSERTION_ORDER;
	bool supports_batch_index = false;
};

struct NativeAggregateCandidateProgram {
	vector<shared_ptr<const BaseStatistics>> group_statistics;
	shared_ptr<const NativeAggregateRecipe> expressions;
};

using NativeCandidateProgram =
    std::variant<std::monostate, vector<BoundOrderByNode>, NativeAggregateCandidateProgram,
                 shared_ptr<const NativeWindowRecipe>, shared_ptr<const NativeSampleRecipe>,
                 shared_ptr<const NativeAsOfLoopPlan>, shared_ptr<const NativeCTEParameters>,
                 shared_ptr<const TableScanPlan>, shared_ptr<const NativeTableInOutInputPlan>,
                 shared_ptr<const NativeLimitedDistinctPlan>, shared_ptr<const cbo::FilterImplementation>>;

inline PhysicalOperatorId EncodeNativePhysicalOperator(NativePhysicalImplementation implementation,
                                                       bool alternate = false) {
	return PhysicalOperatorId(static_cast<idx_t>(implementation) * 2 + alternate);
}

inline NativePhysicalImplementation DecodeNativePhysicalOperator(PhysicalOperatorId implementation) {
	return static_cast<NativePhysicalImplementation>(implementation.index / 2);
}

inline bool IsAlternateNativePhysicalOperator(PhysicalOperatorId implementation) {
	return implementation.index % 2 != 0;
}

struct NativeCandidateParameters {
	ImplementationId id;
	GroupExpressionId expression;
	NativePhysicalImplementation implementation;
	PhysicalOperatorId physical_operator;
	OrderSpec enforced_order;
	idx_t estimated_cardinality;
	idx_t provider_version;
	idx_t memo_version;
	idx_t memo_revision;
	NativeCandidateProgram program;
	shared_ptr<const cbo::PhysicalOperator> publication;

	const NativeAggregateCandidateProgram &AggregateProgram() const {
		return std::get<NativeAggregateCandidateProgram>(program);
	}

	template <class Program>
	shared_ptr<const Program> GetProgram() const {
		const auto program_ptr = std::get_if<shared_ptr<const Program>>(&program);
		return program_ptr ? *program_ptr : nullptr;
	}
};

//! Query-local fixed native implementations. Registration never constructs a physical operator.
class NativePhysicalCandidateProvider : public PhysicalCandidateProvider {
public:
	NativePhysicalCandidateProvider(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics);
	NativePhysicalCandidateProvider(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics,
	                                const NativeRuleRegistry &registry);
	~NativePhysicalCandidateProvider() override;
	shared_ptr<const cbo::PhysicalOperator> CreateOperator(GroupExpressionId expression,
	                                                       PhysicalOperatorId implementation) const override;
	//! Check local registration before search. Child properties are checked on selected candidates.
	static bool HasImplementation(const LogicalOperator &op);
	idx_t GetVersion() const override;
	OptimizationLevel GetOptimizationLevel(GroupExpressionId expression,
	                                       PhysicalOperatorId implementation) const override;
	StatisticsVersion GetStatisticsVersion() const;
	vector<PropertyColumn> GetOutputColumns(GroupId group, SearchBudget &budget);
	//! Structural unique keys in the requested group's stable output slots; never estimated NDV.
	vector<vector<idx_t>> GetUniqueSets(GroupId group, SearchBudget &budget);
	optional<vector<column_t>> GetSingleValuePartitionColumns(const CostContext &input, const vector<idx_t> &columns,
	                                                          SearchBudget &budget);

	const NativeCandidateParameters &GetParameters(const SearchCandidate &candidate) const;
	const NativeCandidateParameters &GetParameters(const FinalizedCandidate &candidate) const;
	const NativeCandidateParameters &GetParameters(const CostContext &selected) const;
	//! Native source facts of the selected graph, without constructing operators or execution state.
	NativePhysicalSourceCapabilities GetSourceCapabilities(const CostContext &input, SearchBudget &budget,
	                                                       bool initial = true) const;
	optional<SearchCandidate> GetSeedCandidate(GroupId group, const RequiredProperties &required,
	                                           const SearchEnvironment &environment, SearchBudget &budget) override;
	vector<SearchCandidate> GetSeedCandidates(GroupId group, const RequiredProperties &required,
	                                          const SearchEnvironment &environment, SearchBudget &budget) override;
	bool AppendImplementationTemplates(GroupExpressionId expression, SearchBudget &budget,
	                                   ImplementationTemplateCursor &cursor) override;
	SearchCandidateBatch PrepareCandidate(GroupExpressionId physical, const RequiredProperties &required,
	                                      const SearchEnvironment &environment, SearchBudget &budget) override;
	SearchCandidateBatch GetEnforcers(const CostContext &selected, SearchBudget &budget) override;
	optional<RequiredProperties> GetCTEProducerRequest(const CostContext &selected, SearchBudget &budget) override;

private:
	struct State;
	unique_ptr<State> state;
};
} // namespace duckdb
