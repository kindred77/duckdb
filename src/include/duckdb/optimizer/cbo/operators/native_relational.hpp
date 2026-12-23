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
		if (identity != other.identity) {
			return false;
		}
		if (semantics == other.semantics) {
			return true;
		}
		if (semantics->GetOutputBindings() != other.semantics->GetOutputBindings() ||
		    semantics->GetChildOutputBindings() != other.semantics->GetChildOutputBindings()) {
			return false;
		}
		const auto &left = Parameters();
		const auto &right = other.Parameters();
		if (left.types.size() != right.types.size()) {
			return false;
		}
		for (idx_t i = 0; i < left.types.size(); i++) {
			if (!left.types[i].EqualsIncludingCollation(right.types[i])) {
				return false;
			}
		}
		if constexpr (LOGICAL::TYPE == LogicalOperatorType::LOGICAL_GET) {
			return NativeScansEqual(left, right, []() {});
		}
		if constexpr (LOGICAL::TYPE == LogicalOperatorType::LOGICAL_FILTER) {
			if (left.project_none != right.project_none || left.projection_map != right.projection_map) {
				return false;
			}
		}
		return Expression::ListEquals(left.expressions, right.expressions);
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
