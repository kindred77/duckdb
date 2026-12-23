#pragma once
#include "duckdb/optimizer/cbo/implementation_offers.hpp"

#include "duckdb/common/enums/order_preservation_type.hpp"

#include "duckdb/optimizer/cbo/search_engine.hpp"
#include "duckdb/optimizer/cbo/native_implementation.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"

#include "duckdb/optimizer/cbo/family_parameters.hpp"

namespace duckdb {

class NativeRuleRegistry;
void RegisterNativeImplementationRules(NativeRuleRegistry &registry);

class NativeLimitedDistinctPlan;
class NativeAggregateRecipe;
class NativeTableInOutInputPlan;

struct NativeAggregateCandidateProgram {
	vector<shared_ptr<const BaseStatistics>> group_statistics;
	shared_ptr<const NativeAggregateRecipe> expressions;
};

// Native family IDs are local to this provider. Published operators supply their own IDs.
namespace native_family {
constexpr idx_t ORDERED_SAMPLE = 53;
constexpr idx_t ORDERED_SAMPLE_SCAN = 55;
constexpr idx_t MATERIALIZED = 59;
} // namespace native_family

inline PhysicalOperatorId NativeFamily(NativePhysicalImplementation implementation) {
	return PhysicalOperatorId(static_cast<idx_t>(implementation));
}
inline PhysicalOperatorId OrderedSampleFamily(NativePhysicalImplementation implementation) {
	if (implementation == NativePhysicalImplementation::SAMPLE) {
		return PhysicalOperatorId(native_family::ORDERED_SAMPLE);
	}
	if (implementation == NativePhysicalImplementation::SAMPLE_SCAN) {
		return PhysicalOperatorId(native_family::ORDERED_SAMPLE_SCAN);
	}
	throw InternalException("Invalid ordered sample source");
}

inline NativePhysicalImplementation NativeImplementation(PhysicalOperatorId family) {
	switch (family.index) {
	case native_family::ORDERED_SAMPLE:
		return NativePhysicalImplementation::SAMPLE;
	case native_family::ORDERED_SAMPLE_SCAN:
		return NativePhysicalImplementation::SAMPLE_SCAN;
	case native_family::MATERIALIZED:
		return NativePhysicalImplementation::MATERIALIZED_CTE;
	default:
		if (family.index >= static_cast<idx_t>(NativePhysicalImplementation::PUBLISHED)) {
			throw InternalException("Unknown native operator family");
		}
		return static_cast<NativePhysicalImplementation>(family.index);
	}
}

struct NativeRegistration {
	ImplementationId id;
	GroupExpressionId expression;
	NativePhysicalImplementation implementation;
	PhysicalOperatorId physical_operator;
	OrderSpec enforced_order;
	idx_t estimated_cardinality;
	idx_t provider_version;
	idx_t memo_version;
	idx_t memo_revision;
	shared_ptr<const cbo::FamilyParameters> parameters;
	shared_ptr<const cbo::PhysicalOperator> publication;
};
struct NativeCandidateParameters final : NativeRegistration, cbo::TypedPhysicalBinding<NativeCandidateParameters> {
	explicit NativeCandidateParameters(NativeRegistration registration) : NativeRegistration(std::move(registration)) {
	}
	const NativeAggregateCandidateProgram &AggregateProgram() const {
		auto value = cbo::ReadParameters<NativeAggregateCandidateProgram, false>(parameters);
		if (!value) {
			throw InternalException("Missing aggregate parameters");
		}
		return *value;
	}
	template <class Program>
	shared_ptr<const Program> GetProgram() const {
		return cbo::ReadParameters<Program>(parameters);
	}
	shared_ptr<const vector<BoundOrderByNode>> EnforcedKeys() const {
		return cbo::ReadParameters<vector<BoundOrderByNode>, false>(parameters);
	}
};

inline shared_ptr<const NativeCandidateParameters>
NativeParameters(const shared_ptr<const cbo::PhysicalBinding> &parameters) {
	if (!parameters) {
		return nullptr;
	}
	parameters->Get<NativeCandidateParameters>();
	return shared_ptr_cast<const cbo::PhysicalBinding, const NativeCandidateParameters>(parameters);
}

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
	                                                          SearchBudget &budget) const;

	const NativeCandidateParameters &GetParameters(const SearchCandidate &candidate) const;
	const NativeCandidateParameters &GetParameters(const FinalizedCandidate &candidate) const;
	const NativeCandidateParameters &GetParameters(const CostContext &selected) const;
	//! Native source facts of the selected graph, without constructing operators or execution state.
	PhysicalSourceCapabilities GetSourceCapabilities(const CostContext &input, SearchBudget &budget,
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
