#pragma once

#include "duckdb/common/enums/order_preservation_type.hpp"

#include "duckdb/optimizer/cbo/engine/search_engine.hpp"
#include "duckdb/optimizer/cbo/operators/native_family.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"

#include "duckdb/optimizer/cbo/operators/family_parameters.hpp"

namespace duckdb {

class NativeLimitedDistinctPlan;
class NativeAggregateRecipe;
class NativeTableInOutInputPlan;

struct NativeAggregateCandidateProgram {
	vector<shared_ptr<const BaseStatistics>> group_statistics;
	shared_ptr<const NativeAggregateRecipe> expressions;
	vector<column_t> partition_columns;
	idx_t max_sample_runs = 0;
};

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
	shared_ptr<const cbo::PhysicalOperator> definition;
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

//! Read-only contract for extraction. A selected plan cannot request more alternatives.
class SelectionCatalog {
public:
	virtual ~SelectionCatalog() = default;
	virtual idx_t GetVersion() const = 0;
	virtual StatisticsVersion GetStatisticsVersion() const = 0;
	virtual const NativeCandidateParameters &GetParameters(const CostContext &selected) const = 0;
};
} // namespace duckdb
