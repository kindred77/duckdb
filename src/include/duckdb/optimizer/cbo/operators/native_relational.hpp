#pragma once

#include "duckdb/optimizer/cbo/native_operator_view.hpp"
#include "duckdb/optimizer/cbo/physical_operator.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

namespace duckdb {
namespace cbo {

//! The logical expression identity is unique within a Memo, including repeated evaluations.
template <class LOGICAL>
class NativeRelationalOperator final : public TypedPhysicalOperator<NativeRelationalOperator<LOGICAL>> {
public:
	NativeRelationalOperator(PhysicalOperatorId family, idx_t identity_p,
	                         shared_ptr<const NativeOperatorSnapshot> semantics_p)
	    : TypedPhysicalOperator<NativeRelationalOperator<LOGICAL>>(family), identity(identity_p),
	      semantics(std::move(semantics_p)) {
		if (!semantics || semantics->GetOperator().type != LOGICAL::TYPE) {
			throw InternalException("Invalid native physical operator semantics");
		}
	}

	const LOGICAL &Parameters() const {
		return semantics->GetOperator().template Cast<LOGICAL>();
	}

	bool Equals(const NativeRelationalOperator &other) const {
		return identity == other.identity;
	}

	hash_t HashParameters() const override {
		return Hash(identity);
	}

private:
	const idx_t identity;
	const shared_ptr<const NativeOperatorSnapshot> semantics;
};

using PhysicalScan = NativeRelationalOperator<LogicalGet>;
using PhysicalFilter = NativeRelationalOperator<LogicalFilter>;
using PhysicalProjection = NativeRelationalOperator<LogicalProjection>;

} // namespace cbo
} // namespace duckdb
