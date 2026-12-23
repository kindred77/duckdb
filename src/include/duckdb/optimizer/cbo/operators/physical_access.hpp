#pragma once

#include "duckdb/optimizer/cbo/cost_model.hpp"
#include "duckdb/optimizer/cbo/native_operator_view.hpp"
#include "duckdb/optimizer/cbo/physical_operator.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_top_key_filter.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"

namespace duckdb {
namespace cbo {

template <class OP, class LOGICAL>
class SnapshotOperator : public TypedPhysicalOperator<OP> {
public:
	SnapshotOperator(PhysicalOperatorId family, idx_t identity_p, shared_ptr<const NativeOperatorSnapshot> semantics_p)
	    : TypedPhysicalOperator<OP>(family), identity(identity_p), semantics(std::move(semantics_p)) {
		if (!semantics ||
		    (LOGICAL::TYPE != LogicalOperatorType::LOGICAL_INVALID && semantics->GetOperator().type != LOGICAL::TYPE)) {
			throw InternalException("Invalid physical operator parameters");
		}
	}

	const LOGICAL &Parameters() const {
		return semantics->GetOperator().template Cast<LOGICAL>();
	}

	bool Equals(const OP &other) const {
		return identity == other.identity &&
		       (semantics == other.semantics || semantics->MatchesParameters(*other.semantics));
	}

	hash_t HashParameters() const override {
		return Hash(identity);
	}

private:
	const idx_t identity;
	const shared_ptr<const NativeOperatorSnapshot> semantics;
};

template <class LOGICAL, bool LOOKUP = false>
class PhysicalLeafScan final : public SnapshotOperator<PhysicalLeafScan<LOGICAL, LOOKUP>, LOGICAL> {
public:
	using SnapshotOperator<PhysicalLeafScan<LOGICAL, LOOKUP>, LOGICAL>::SnapshotOperator;

	static bool Supports(const LOGICAL &op) {
		if constexpr (LOGICAL::TYPE == LogicalGet::TYPE) {
			return op.table_filters.ColumnFilterCount() &&
			       (LOOKUP ? op.function.get_lookup_scan : op.function.get_staged_scan);
		}
		return true;
	}

	bool AcceptsArity(idx_t arity) const override {
		return arity == 0;
	}

	SourceBehavior Sources() const override {
		return SourceBehavior::SINGLE;
	}

	optional_ptr<const LocalCostModel> CostModel() const override {
		return model;
	}

private:
	const RelationalCostModel model;
};

using PhysicalStagedScan = PhysicalLeafScan<LogicalGet>;
using PhysicalLookupScan = PhysicalLeafScan<LogicalGet, true>;
using PhysicalDummyScan = PhysicalLeafScan<LogicalDummyScan>;
using PhysicalEmptyResult = PhysicalLeafScan<LogicalEmptyResult>;

class PhysicalStagedFilter final : public SnapshotOperator<PhysicalStagedFilter, LogicalFilter> {
public:
	using SnapshotOperator::SnapshotOperator;

	bool AcceptsArity(idx_t arity) const override {
		return arity == 1;
	}

	SourceBehavior Sources() const override {
		return SourceBehavior::PROBE;
	}

	bool PreservesOrder() const override {
		return true;
	}

	bool PreservesPartitions() const override {
		return true;
	}

	void RequireInput(idx_t slot, const RequiredProperties &, RequiredProperties &input) const override {
		if (slot) {
			throw InternalException("Invalid staged filter input");
		}
		input.filter_scan_input = true;
	}

	optional_ptr<const LocalCostModel> CostModel() const override {
		return model;
	}

private:
	const RelationalCostModel model;
};

optional_idx PhysicalDistinctLimit(const LogicalLimit &limit);

template <class LOGICAL, CostOperation OPERATION>
class PhysicalOrdering final : public SnapshotOperator<PhysicalOrdering<LOGICAL, OPERATION>, LOGICAL> {
public:
	using SnapshotOperator<PhysicalOrdering<LOGICAL, OPERATION>, LOGICAL>::SnapshotOperator;

	bool AcceptsArity(idx_t arity) const override {
		return arity == 1;
	}

	SourceBehavior Sources() const override {
		return PreservesOrder() ? SourceBehavior::PROBE : SourceBehavior::SINGLE;
	}

	bool PreservesOrder() const override {
		return OPERATION == CostOperation::LIMIT || OPERATION == CostOperation::TOP_KEY_FILTER;
	}

	bool PreservesPartitions() const override {
		return OPERATION == CostOperation::TOP_KEY_FILTER;
	}

	void RequireInput(idx_t slot, const RequiredProperties &, RequiredProperties &input) const override {
		if (slot) {
			throw InternalException("Invalid ordering input");
		}
		if constexpr (OPERATION == CostOperation::LIMIT) {
			input.distinct_limit = PhysicalDistinctLimit(this->Parameters());
			input.allow_distinct_limit_projection = input.distinct_limit.IsValid();
		}
	}

	optional_ptr<const LocalCostModel> CostModel() const override {
		return model;
	}

private:
	const OrderingCostModel model {OPERATION};
};

using PhysicalOrder = PhysicalOrdering<LogicalOrder, CostOperation::SORT>;
using PhysicalTopN = PhysicalOrdering<LogicalTopN, CostOperation::TOP_N>;
using PhysicalTopKeyFilter = PhysicalOrdering<LogicalTopKeyFilter, CostOperation::TOP_KEY_FILTER>;
using PhysicalStreamingLimit = PhysicalOrdering<LogicalLimit, CostOperation::LIMIT>;

} // namespace cbo
} // namespace duckdb
