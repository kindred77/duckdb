#pragma once
#include "search_snapshot.hpp"

namespace duckdb {
namespace cbo {

template <class Selection>
inline void BindNativeParameters(Selection &selection, shared_ptr<const NativeCandidateParameters> parameters) {
	selection.implementation = parameters->id;
	selection.parameters = std::move(parameters);
}
struct RegistrationProgress {
	hash_t hash = 0;
	idx_t key = 0;
	idx_t existing = 0;
};

class RecipeCatalog {
public:
	explicit RecipeCatalog(SearchSnapshot &query) : query(query) {
	}
	shared_ptr<const NativeCandidateParameters>
	FreezeCandidateParameters(GroupExpressionId expression, NativePhysicalImplementation implementation,
	                          const OrderSpec &order, idx_t estimated_cardinality,
	                          shared_ptr<const cbo::FamilyParameters> program, PhysicalOperatorId family,
	                          shared_ptr<const PhysicalOperator> definition);
	shared_ptr<const NativeCandidateParameters>
	Register(GroupExpressionId expression, NativePhysicalImplementation implementation, const OrderSpec &order,
	         idx_t estimated_cardinality, NativeCandidateWork &work, shared_ptr<const cbo::FamilyParameters> &&program,
	         const shared_ptr<const PhysicalOperator> &definition,
	         optional_ptr<RegistrationProgress> progress = nullptr);
	const NativeCandidateParameters &ValidateParameters(const shared_ptr<const NativeCandidateParameters> &parameters,
	                                                    ImplementationId implementation) const;
	const NativeCandidateParameters &Parameters(const CostContext &selected) const;

	idx_t RegistrationCount() const {
		return registered_implementations;
	}

private:
	SearchSnapshot &query;
	idx_t registered_implementations = 0;
	unordered_map<hash_t, vector<shared_ptr<const NativeCandidateParameters>>> reusable_parameters;
};

} // namespace cbo
} // namespace duckdb
