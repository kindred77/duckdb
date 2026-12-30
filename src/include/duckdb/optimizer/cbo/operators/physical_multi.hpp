#pragma once

#include "duckdb/optimizer/cbo/translate/join_mapping.hpp"
#include "duckdb/optimizer/cbo/cost/join_cost.hpp"
#include "duckdb/optimizer/cbo/operators/physical_access.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/operator/logical_positional_join.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"

namespace duckdb {
namespace cbo {

class MultiInputCostModel final : public LocalCostModel {
public:
	explicit MultiInputCostModel(CostOperation operation_p) : operation(operation_p) {
	}
	LocalCost Estimate(const LocalCostInput &input) const override;
	LocalCost LowerBound(const LocalCostInput &input) const override {
		return Estimate(input);
	}

private:
	const CostOperation operation;
};

template <class LOGICAL, CostOperation OPERATION>
class PhysicalBinaryJoin final : public SnapshotOperator<PhysicalBinaryJoin<LOGICAL, OPERATION>, LOGICAL> {
public:
	bool ReusesSeed() const override {
		return true;
	}

	ExchangeFlow ExchangeInput() const override {
		return OPERATION == CostOperation::POSITIONAL_JOIN || OPERATION == CostOperation::PIECEWISE_MERGE_JOIN ||
		               OPERATION == CostOperation::NESTED_LOOP_JOIN
		           ? ExchangeFlow::BUILD_FIRST
		           : ExchangeFlow::UNKNOWN;
	}

	bool RequiresAlternativeSeed() const override {
		return OPERATION == CostOperation::POSITIONAL_SCAN;
	}

	optional_ptr<const ExecutionMapping> Mapping() const override {
		if constexpr (LOGICAL::TYPE == LogicalCrossProduct::TYPE) {
			return CrossProductMapping();
		}
		if constexpr (OPERATION == CostOperation::NESTED_LOOP_JOIN) {
			return BlockwiseMapping();
		}
		if constexpr (OPERATION == CostOperation::PIECEWISE_MERGE_JOIN) {
			return PiecewiseMapping();
		}
		if constexpr (OPERATION == CostOperation::IE_JOIN) {
			return IEMapping();
		}
		if constexpr (OPERATION == CostOperation::ASOF_JOIN) {
			return AsOfMapping();
		}
		if constexpr (OPERATION == CostOperation::ASOF_LOOP_JOIN) {
			return AsOfLoopMapping();
		}
		if constexpr (OPERATION == CostOperation::POSITIONAL_SCAN) {
			return PositionalScanMapping();
		}
		if constexpr (OPERATION == CostOperation::POSITIONAL_JOIN) {
			return PositionalJoinMapping();
		}
		if constexpr (OPERATION == CostOperation::RECURSIVE_KEY_JOIN) {
			return RecursiveKeyMapping();
		}
		throw InternalException("Missing binary join mapping");
	}
	PositionalInput Positional(PositionalInput, const NativeScalarProperties &) const override {
		return OPERATION == CostOperation::POSITIONAL_SCAN ? PositionalInput::SCAN : PositionalInput::NONE;
	}
	OutputLayout Layout() const override {
		return LOGICAL::TYPE == LogicalCrossProduct::TYPE || LOGICAL::TYPE == LogicalPositionalJoin::TYPE
		           ? OutputLayout::Concatenate()
		           : OutputLayout {};
	}

	using SnapshotOperator<PhysicalBinaryJoin<LOGICAL, OPERATION>, LOGICAL>::SnapshotOperator;

	bool AcceptsArity(idx_t arity) const override {
		return arity == 2;
	}

	InputRole Role(idx_t slot) const override {
		if (slot > 1) {
			throw InternalException("Invalid binary join slot");
		}
		if constexpr (OPERATION == CostOperation::POSITIONAL_SCAN) {
			return InputRole::INPUT;
		}
		constexpr idx_t build = OPERATION == CostOperation::ASOF_LOOP_JOIN ? 0 : 1;
		return slot == build ? InputRole::BUILD : InputRole::PROBE;
	}

	vector<idx_t> ChildOptimizationOrder() const override {
		if constexpr (LOGICAL::TYPE == LogicalCrossProduct::TYPE) {
			// Both requests are independent. Scheduling does not change the probe and build slots.
			return {};
		}
		if constexpr (OPERATION == CostOperation::POSITIONAL_SCAN || OPERATION == CostOperation::ASOF_LOOP_JOIN ||
		              OPERATION == CostOperation::RECURSIVE_KEY_JOIN) {
			return {0, 1};
		}
		return {1, 0};
	}

	SourceBehavior Sources() const override {
		if constexpr (OPERATION == CostOperation::POSITIONAL_SCAN || OPERATION == CostOperation::ASOF_LOOP_JOIN) {
			return SourceBehavior::SINGLE;
		}
		if constexpr (OPERATION == CostOperation::RECURSIVE_KEY_JOIN || LOGICAL::TYPE == LogicalCrossProduct::TYPE) {
			return SourceBehavior::PROBE;
		}
		if constexpr (OPERATION == CostOperation::PIECEWISE_MERGE_JOIN || std::is_same<LOGICAL, LogicalJoin>::value) {
			return PropagatesBuildSide(this->Parameters().join_type) ? SourceBehavior::MULTIPLE : SourceBehavior::PROBE;
		}
		return SourceBehavior::MULTIPLE;
	}

	void RequireInput(idx_t slot, const RequiredProperties &parent, RequiredProperties &input) const override {
		if constexpr (OPERATION == CostOperation::POSITIONAL_SCAN) {
			input.positional_input = PositionalInput::SCAN_OR_PROJECTION;
		} else if (Role(slot) == InputRole::PROBE && Sources() == SourceBehavior::PROBE) {
			input.single_source = parent.single_source;
		}
	}

	SourceContract SourceProperties() const override {
		if constexpr (OPERATION == CostOperation::POSITIONAL_SCAN || OPERATION == CostOperation::POSITIONAL_JOIN) {
			return SourceContract::Own(OrderPreservationType::INSERTION_ORDER);
		}
		return Sources() == SourceBehavior::PROBE ? SourceContract::Forward(SourceRouting::PROBE)
		                                          : SourceContract::Own(OrderPreservationType::NO_ORDER);
	}

	shared_ptr<const CostProgram> PrepareCost(const NativeScalarProperties &scalar) const override {
		if constexpr (LOGICAL::TYPE == LogicalCrossProduct::TYPE) {
			return CrossProductCost(scalar);
		}
		if constexpr (OPERATION == CostOperation::RECURSIVE_KEY_JOIN) {
			return RecursiveProbeCost();
		}
		if constexpr (OPERATION == CostOperation::ASOF_LOOP_JOIN) {
			return AsOfLoopCost(scalar, this->Parameters().conditions.size());
		}
		if constexpr (OPERATION == CostOperation::POSITIONAL_JOIN) {
			return PositionalCost(scalar);
		}
		if constexpr (std::is_same<LOGICAL, LogicalJoin>::value) {
			return BlockwiseCost(scalar);
		}
		if constexpr (OPERATION == CostOperation::ASOF_JOIN || OPERATION == CostOperation::PIECEWISE_MERGE_JOIN ||
		              OPERATION == CostOperation::IE_JOIN) {
			return ComparisonCost(scalar);
		}
		return nullptr;
	}

	void ConfigureCost(CostInput &input) const override {
		input.operation = OPERATION;
		input.variable_state =
		    OPERATION != CostOperation::POSITIONAL_SCAN && OPERATION != CostOperation::RECURSIVE_KEY_JOIN;
		if constexpr (OPERATION == CostOperation::IE_JOIN || OPERATION == CostOperation::PIECEWISE_MERGE_JOIN) {
			input.range_join_residuals =
			    this->Parameters().conditions.size() - (OPERATION == CostOperation::IE_JOIN ? 2 : 1);
			input.can_spill = false;
		}
		if constexpr (OPERATION == CostOperation::ASOF_JOIN || OPERATION == CostOperation::ASOF_LOOP_JOIN ||
		              OPERATION == CostOperation::RECURSIVE_KEY_JOIN) {
			input.can_spill = false;
		}
	}

	optional_ptr<const LocalCostModel> CostModel() const override {
		return model;
	}

private:
	using Model = typename std::conditional<OPERATION == CostOperation::NESTED_LOOP_JOIN, JoinCostModel,
	                                        MultiInputCostModel>::type;
	const Model model {OPERATION};
};

using PhysicalBlockwiseJoin = PhysicalBinaryJoin<LogicalJoin, CostOperation::NESTED_LOOP_JOIN>;
using PhysicalCrossProduct = PhysicalBinaryJoin<LogicalCrossProduct, CostOperation::NESTED_LOOP_JOIN>;
using PhysicalPiecewiseMergeJoin = PhysicalBinaryJoin<LogicalComparisonJoin, CostOperation::PIECEWISE_MERGE_JOIN>;
using PhysicalIEJoin = PhysicalBinaryJoin<LogicalComparisonJoin, CostOperation::IE_JOIN>;
using PhysicalAsOfJoin = PhysicalBinaryJoin<LogicalComparisonJoin, CostOperation::ASOF_JOIN>;
using PhysicalAsOfLoopJoin = PhysicalBinaryJoin<LogicalComparisonJoin, CostOperation::ASOF_LOOP_JOIN>;
using PhysicalPositionalJoin = PhysicalBinaryJoin<LogicalPositionalJoin, CostOperation::POSITIONAL_JOIN>;
using PhysicalPositionalScan = PhysicalBinaryJoin<LogicalPositionalJoin, CostOperation::POSITIONAL_SCAN>;
using PhysicalRecursiveKeyJoin = PhysicalBinaryJoin<LogicalComparisonJoin, CostOperation::RECURSIVE_KEY_JOIN>;

const ExecutionMapping &SetOperationMapping();

template <CostOperation OPERATION>
class PhysicalSetOperation final : public SnapshotOperator<PhysicalSetOperation<OPERATION>, LogicalSetOperation> {
public:
	bool ReusesSeed() const override {
		return true;
	}

	ExchangeFlow ExchangeInput() const override {
		return OPERATION == CostOperation::UNION_ALL ? ExchangeFlow::FANOUT : ExchangeFlow::UNKNOWN;
	}

	shared_ptr<const CostProgram> PrepareCost(const NativeScalarProperties &scalar) const override {
		return SetCost(scalar);
	}
	optional_ptr<const ExecutionMapping> Mapping() const override {
		return SetOperationMapping();
	}
	using SnapshotOperator<PhysicalSetOperation<OPERATION>, LogicalSetOperation>::SnapshotOperator;

	bool AcceptsArity(idx_t arity) const override {
		return OPERATION == CostOperation::UNION_ALL || OPERATION == CostOperation::UNION_DISTINCT ? arity >= 2
		                                                                                           : arity == 2;
	}

	SourceBehavior Sources() const override {
		return OPERATION == CostOperation::UNION_ALL || OPERATION == CostOperation::EXCEPT_ALL ||
		               OPERATION == CostOperation::INTERSECT_ALL
		           ? SourceBehavior::MULTIPLE
		           : SourceBehavior::SINGLE;
	}

	SourceContract SourceProperties() const override {
		return OPERATION == CostOperation::UNION_ALL ? SourceContract::Forward(SourceRouting::ALL)
		                                             : SourceContract::Own(OrderPreservationType::NO_ORDER);
	}

	void ConfigureCost(CostInput &input) const override {
		input.operation = OPERATION;
	}

	optional_ptr<const LocalCostModel> CostModel() const override {
		return model;
	}

private:
	const MultiInputCostModel model {OPERATION};
};

} // namespace cbo
} // namespace duckdb
