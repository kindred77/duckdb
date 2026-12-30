#pragma once
#include "duckdb/optimizer/cbo/translate/order_mapping.hpp"
#include "duckdb/optimizer/cbo/cost/pipeline_cost.hpp"
#include "duckdb/optimizer/cbo/cost/access_cost.hpp"
#include "duckdb/optimizer/cbo/translate/access_mapping.hpp"

#include "duckdb/optimizer/cbo/cost/cost_model.hpp"
#include "duckdb/optimizer/cbo/operators/native_operator_view.hpp"
#include "duckdb/optimizer/cbo/operators/physical_operator.hpp"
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

	bool HasOrigin(idx_t member, const NativeOperatorSnapshot &snapshot) const override {
		return identity == member && semantics.get() == &snapshot;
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

shared_ptr<const CostProgram> CTEReaderCost(const NativeScalarProperties &scalar);
template <class LOGICAL, bool LOOKUP = false>
class PhysicalLeafScan final : public SnapshotOperator<PhysicalLeafScan<LOGICAL, LOOKUP>, LOGICAL> {
public:
	ExchangeFlow ExchangeInput() const override {
		return HasContextualOrder()                                                           ? ExchangeFlow::READER
		       : LOGICAL::TYPE == LogicalGet::TYPE || LOGICAL::TYPE == LogicalDummyScan::TYPE ? ExchangeFlow::LEAF
		                                                                                      : ExchangeFlow::UNKNOWN;
	}

	bool HasContextualOrder() const override {
		return LOGICAL::TYPE == LogicalOperatorType::LOGICAL_CTE_REF;
	}
	using SnapshotOperator<PhysicalLeafScan<LOGICAL, LOOKUP>, LOGICAL>::SnapshotOperator;

	shared_ptr<const CostProgram> PrepareCost(const NativeScalarProperties &scalar) const override {
		if constexpr (LOGICAL::TYPE == LogicalGet::TYPE) {
			return ScanCost(LOOKUP ? ScanPath::LOOKUP : ScanPath::STAGED, scalar);
		}
		if constexpr (LOGICAL::TYPE == LogicalOperatorType::LOGICAL_CTE_REF) {
			return CTEReaderCost(scalar);
		}
		return nullptr;
	}

	optional_ptr<const ExecutionMapping> Mapping() const override {
		if constexpr (LOGICAL::TYPE == LogicalGet::TYPE) {
			return ScanMapping();
		} else if constexpr (LOGICAL::TYPE == LogicalOperatorType::LOGICAL_CHUNK_GET) {
			return ColumnScanMapping();
		} else if constexpr (LOGICAL::TYPE == LogicalOperatorType::LOGICAL_CTE_REF) {
			return CTEReferenceMapping();
		} else if constexpr (LOGICAL::TYPE == LogicalOperatorType::LOGICAL_DELIM_GET) {
			return DelimScanMapping();
		} else if constexpr (LOGICAL::TYPE == LogicalDummyScan::TYPE) {
			return DummyMapping();
		} else if constexpr (LOGICAL::TYPE == LogicalEmptyResult::TYPE) {
			return EmptyMapping();
		}
		return nullptr;
	}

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

	SourceContract SourceProperties() const override {
		if constexpr (LOGICAL::TYPE == LogicalGet::TYPE) {
			const auto &function = this->Parameters().function;
			return SourceContract::Own(function.order_preservation_type, bool(function.get_partition_data));
		}
		return SourceContract::Own(OrderPreservationType::INSERTION_ORDER,
		                           LOGICAL::TYPE == LogicalEmptyResult::TYPE ||
		                               LOGICAL::TYPE == LogicalOperatorType::LOGICAL_CHUNK_GET);
	}

	void ConfigureCost(CostInput &input) const override {
		input.operation = CostOperation::SCAN;
		if constexpr (LOGICAL::TYPE == LogicalGet::TYPE) {
			input.memory_check_deferred = this->Parameters().function.in_out_function != nullptr;
		}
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
	static bool SupportsInput(const LogicalOperator &input) {
		return input.type == LogicalGet::TYPE && input.Cast<LogicalGet>().function.get_staged_filter;
	}
	optional_ptr<const ExecutionMapping> Mapping() const override {
		return StagedFilterMapping();
	}
	shared_ptr<const CostProgram> PrepareCost(const NativeScalarProperties &scalar) const override {
		return FilterCost(true, scalar);
	}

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

	void ConfigureCost(CostInput &input) const override {
		input.operation = CostOperation::FILTER;
	}

	optional_ptr<const LocalCostModel> CostModel() const override {
		return model;
	}

private:
	const RelationalCostModel model;
};

optional_idx PhysicalDistinctLimit(const LogicalLimit &limit);

shared_ptr<const CostProgram> OrderingCost(CostOperation operation, const NativeScalarProperties &scalar);

const LocalCostModel &BucketTopNCost();

template <class LOGICAL, CostOperation OPERATION, bool BUCKET = false>
class PhysicalOrdering final : public SnapshotOperator<PhysicalOrdering<LOGICAL, OPERATION, BUCKET>, LOGICAL> {
public:
	bool ReusesSeed() const override {
		return true;
	}
	ExchangeFlow ExchangeInput() const override {
		return OPERATION == CostOperation::SORT    ? ExchangeFlow::BARRIER
		       : OPERATION == CostOperation::LIMIT ? ExchangeFlow::PREFIX
		                                           : ExchangeFlow::UNKNOWN;
	}

	OutputLayout Layout() const override {
		return OPERATION == CostOperation::SORT ? OutputLayout {} : OutputLayout::Prefix();
	}

	optional_ptr<const ExecutionMapping> Mapping() const override {
		if constexpr (LOGICAL::TYPE == LogicalLimit::TYPE) {
			return LimitMapping();
		} else if constexpr (OPERATION == CostOperation::TOP_N) {
			return BUCKET ? BucketTopNMapping() : TopNMapping();
		} else if constexpr (OPERATION == CostOperation::TOP_KEY_FILTER) {
			return TopKeyMapping();
		} else {
			static_assert(OPERATION == CostOperation::SORT, "Unknown ordering operator");
			return OrderMapping();
		}
	}

	shared_ptr<const CostProgram> PrepareCost(const NativeScalarProperties &scalar) const override {
		if constexpr (OPERATION == CostOperation::LIMIT) {
			return LimitCost(scalar);
		}
		return OrderingCost(OPERATION, scalar);
	}
	using SnapshotOperator<PhysicalOrdering<LOGICAL, OPERATION, BUCKET>, LOGICAL>::SnapshotOperator;

	bool AcceptsArity(idx_t arity) const override {
		return arity == 1;
	}

	SourceBehavior Sources() const override {
		return PreservesOrder() ? SourceBehavior::PROBE : SourceBehavior::SINGLE;
	}

	bool PreservesOrder() const override {
		return PassThrough() || OPERATION == CostOperation::LIMIT || OPERATION == CostOperation::TOP_KEY_FILTER;
	}

	bool PreservesPartitions() const override {
		return PassThrough() || OPERATION == CostOperation::TOP_KEY_FILTER;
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

	SourceContract SourceProperties() const override {
		return PreservesOrder() ? SourceContract::Forward(SourceRouting::INPUT)
		                        : SourceContract::Own(OrderPreservationType::FIXED_ORDER, true);
	}

	void ConfigureCost(CostInput &input) const override {
		input.operation = PassThrough() ? CostOperation::PASS_THROUGH : OPERATION;
		if constexpr (OPERATION == CostOperation::TOP_N) {
			input.retained_rows = double(this->Parameters().limit) + double(this->Parameters().offset);
			input.variable_state = true;
		} else if constexpr (OPERATION == CostOperation::TOP_KEY_FILTER) {
			input.parallel = true;
			input.retained_rows = double(this->Parameters().limit);
		}
	}

	optional_ptr<const LocalCostModel> CostModel() const override {
		if constexpr (BUCKET) {
			return BucketTopNCost();
		}
		if (PassThrough()) {
			return pass_through;
		}
		return model;
	}

private:
	bool PassThrough() const {
		if constexpr (OPERATION == CostOperation::SORT) {
			return this->Parameters().orders.empty();
		}
		return false;
	}

	const RelationalCostModel pass_through {};
	const OrderingCostModel model {OPERATION};
};

using PhysicalOrder = PhysicalOrdering<LogicalOrder, CostOperation::SORT>;
using PhysicalBucketTopN = PhysicalOrdering<LogicalTopN, CostOperation::TOP_N, true>;
using PhysicalTopN = PhysicalOrdering<LogicalTopN, CostOperation::TOP_N>;
using PhysicalTopKeyFilter = PhysicalOrdering<LogicalTopKeyFilter, CostOperation::TOP_KEY_FILTER>;
using PhysicalStreamingLimit = PhysicalOrdering<LogicalLimit, CostOperation::LIMIT>;

} // namespace cbo
} // namespace duckdb
