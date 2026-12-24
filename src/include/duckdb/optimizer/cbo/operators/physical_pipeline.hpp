#pragma once

#include "duckdb/optimizer/cbo/operators/order_mapping.hpp"
#include "duckdb/optimizer/cbo/operators/physical_access.hpp"
#include "duckdb/planner/operator/logical_column_data_get.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/planner/operator/logical_pivot.hpp"
#include "duckdb/planner/operator/logical_sample.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/planner/operator/logical_unnest.hpp"
#include "duckdb/planner/operator/logical_window.hpp"

namespace duckdb {
namespace cbo {

shared_ptr<const CostProgram> WindowPricing();
PhysicalSourceCapabilities SelectedWindowSources(const shared_ptr<const FamilyParameters> &parameters,
                                                 const vector<PhysicalSourceCapabilities> &children,
                                                 NativeCandidateWork &work);
void WindowSourceRequests(SourceRequests &requests);
class PipelineCostModel final : public LocalCostModel {
public:
	explicit PipelineCostModel(CostOperation operation_p) : operation(operation_p) {
	}

	LocalCost Estimate(const LocalCostInput &input) const override;
	LocalCost LowerBound(const LocalCostInput &input) const override {
		auto quote = Estimate(input);
		if (operation == CostOperation::FOLDED_VALUES) {
			quote.state_bytes = 0;
		}
		return quote;
	}

private:
	const CostOperation operation;
};

template <class LOGICAL, CostOperation OPERATION>
class PhysicalPipeline final : public SnapshotOperator<PhysicalPipeline<LOGICAL, OPERATION>, LOGICAL> {
public:
	PhysicalSourceCapabilities SelectedSources(const shared_ptr<const FamilyParameters> &parameters,
	                                           const vector<PhysicalSourceCapabilities> &children,
	                                           NativeCandidateWork &work) const override {
		if constexpr (OPERATION == CostOperation::WINDOW) {
			return SelectedWindowSources(parameters, children, work);
		}
		return cbo::PhysicalOperator::SelectedSources(parameters, children, work);
	}
	void EnumerateSources(SourceRequests &requests) const override {
		if constexpr (OPERATION == CostOperation::WINDOW) {
			WindowSourceRequests(requests);
		} else {
			cbo::PhysicalOperator::EnumerateSources(requests);
		}
	}
	OutputLayout Layout() const override {
		if constexpr (OPERATION == CostOperation::TABLE_IN_OUT) {
			return OutputLayout::Suffix(this->Parameters().projected_input);
		}
		return OPERATION == CostOperation::UNNEST ? OutputLayout::Prefix() : OutputLayout {};
	}

	optional_ptr<const ExecutionMapping> Mapping() const override {
		if constexpr (OPERATION == CostOperation::TABLE_IN_OUT) {
			return TableInOutMapping();
		}
		if constexpr (OPERATION == CostOperation::RUNTIME_VALUES) {
			return RuntimeValuesMapping();
		}
		if constexpr (OPERATION == CostOperation::FOLDED_VALUES) {
			return FoldedValuesMapping();
		}
		if constexpr (OPERATION == CostOperation::UNNEST) {
			return UnnestMapping();
		}
		if constexpr (OPERATION == CostOperation::PIVOT) {
			return PivotMapping();
		}
		if constexpr (OPERATION == CostOperation::PASS_THROUGH) {
			return SecureViewMapping();
		}
		if constexpr (OPERATION == CostOperation::WINDOW) {
			return WindowMapping();
		}
		return nullptr;
	}
	shared_ptr<const CostProgram> PrepareCost(const NativeScalarProperties &scalar) const override {
		if constexpr (OPERATION == CostOperation::WINDOW) {
			return WindowPricing();
		}
		if constexpr (OPERATION == CostOperation::TABLE_IN_OUT) {
			return TableInputCost(scalar);
		}
		if constexpr (OPERATION == CostOperation::RUNTIME_VALUES) {
			return RuntimeValuesCost(scalar);
		}
		if constexpr (OPERATION == CostOperation::PIVOT) {
			return PivotCost(scalar);
		}
		return nullptr;
	}
	using SnapshotOperator<PhysicalPipeline<LOGICAL, OPERATION>, LOGICAL>::SnapshotOperator;

	bool AcceptsArity(idx_t arity) const override {
		return arity == 1;
	}

	SourceBehavior Sources() const override {
		if constexpr (OPERATION == CostOperation::WINDOW) {
			return SourceBehavior::SELECTED;
		}
		return OPERATION == CostOperation::FOLDED_VALUES ? SourceBehavior::SINGLE : SourceBehavior::PROBE;
	}

	SourceContract SourceProperties() const override {
		if constexpr (OPERATION == CostOperation::FOLDED_VALUES) {
			return SourceContract::Own(OrderPreservationType::INSERTION_ORDER, true);
		}
		return SourceContract::Forward(SourceRouting::INPUT);
	}

	void ConfigureCost(CostInput &input) const override {
		input.operation = OPERATION;
		if constexpr (OPERATION == CostOperation::TABLE_IN_OUT || OPERATION == CostOperation::FOLDED_VALUES ||
		              OPERATION == CostOperation::RUNTIME_VALUES) {
			input.memory_check_deferred = true;
		}
		if constexpr (OPERATION == CostOperation::FOLDED_VALUES || OPERATION == CostOperation::RUNTIME_VALUES) {
			input.fixed_memory_bytes = 2 * double(STANDARD_VECTOR_SIZE) * input.output.width_bytes;
		}
		if constexpr (OPERATION == CostOperation::FOLDED_VALUES) {
			input.can_spill = true;
		}
		if constexpr (OPERATION == CostOperation::PIVOT) {
			input.pivot_columns = this->Parameters().bound_pivot.pivot_values.size();
		}
	}

	optional_ptr<const LocalCostModel> CostModel() const override {
		return model;
	}

private:
	const PipelineCostModel model {OPERATION};
};

using PhysicalRuntimeValues = PhysicalPipeline<LogicalExpressionGet, CostOperation::RUNTIME_VALUES>;
using PhysicalFoldedValues = PhysicalPipeline<LogicalExpressionGet, CostOperation::FOLDED_VALUES>;
using PhysicalColumnScan = PhysicalLeafScan<LogicalColumnDataGet>;
using PhysicalCTEReference = PhysicalLeafScan<LogicalCTERef>;
using PhysicalTableInOut = PhysicalPipeline<LogicalGet, CostOperation::TABLE_IN_OUT>;
using PhysicalPivot = PhysicalPipeline<LogicalPivot, CostOperation::PIVOT>;
using PhysicalSecureView = PhysicalPipeline<LogicalSecureView, CostOperation::PASS_THROUGH>;
using PhysicalUnnest = PhysicalPipeline<LogicalUnnest, CostOperation::UNNEST>;
using PhysicalWindow = PhysicalPipeline<LogicalWindow, CostOperation::WINDOW>;

class PhysicalSample final : public SnapshotOperator<PhysicalSample, LogicalSample> {
public:
	OutputLayout Layout() const override {
		return OutputLayout::Prefix();
	}

	optional_ptr<const ExecutionMapping> Mapping() const override {
		return SampleMapping();
	}
	PhysicalSourceCapabilities SelectedSources(const shared_ptr<const FamilyParameters> &parameters,
	                                           const vector<PhysicalSourceCapabilities> &children,
	                                           NativeCandidateWork &work) const override;
	void EnumerateSources(SourceRequests &requests) const override;
	bool IsSeedVariant() const override {
		return ordered;
	}
	bool RequiresAlternativeSeed() const override {
		return true;
	}
	PhysicalSample(PhysicalOperatorId family, idx_t identity, shared_ptr<const NativeOperatorSnapshot> semantics,
	               bool pushed_p, bool ordered_p)
	    : SnapshotOperator(family, identity, std::move(semantics)), pushed(pushed_p), ordered(ordered_p),
	      model(pushed ? CostOperation::SAMPLE_SCAN : CostOperation::SAMPLE) {
	}

	bool AcceptsArity(idx_t arity) const override {
		return arity == 1;
	}

	bool Eligible(bool pushdown_enabled) const {
		const auto &options = *Parameters().sample_options;
		return (!ordered || SystemRows()) &&
		       (!pushed || (pushdown_enabled && options.method == SampleMethod::SYSTEM_SAMPLE));
	}

	shared_ptr<const CostProgram> PrepareCost(const NativeScalarProperties &) const override;
	void RefineInput(const InputRequestContext &input, ChildOptimizationRequest &request) const override;
	bool SerialInput() const {
		return ordered || (!pushed && SystemRows());
	}

	bool PreservesOrder() const override {
		return Parameters().sample_options->method != SampleMethod::RESERVOIR_SAMPLE;
	}

	SourceBehavior Sources() const override {
		if (!PreservesOrder()) {
			return SourceBehavior::SINGLE;
		}
		return SystemRows() ? SourceBehavior::SELECTED : SourceBehavior::PROBE;
	}

	void RequireInput(idx_t slot, const RequiredProperties &, RequiredProperties &input) const override {
		if (slot) {
			throw InternalException("Invalid sample input slot");
		}
		input.sample_scan_input = pushed;
	}

	void ConfigureCost(CostInput &input) const override {
		input.operation = pushed ? CostOperation::SAMPLE_SCAN : CostOperation::SAMPLE;
	}

	optional_ptr<const LocalCostModel> CostModel() const override {
		return model;
	}

	bool Equals(const PhysicalSample &other) const {
		return ordered == other.ordered && pushed == other.pushed && SnapshotOperator::Equals(other);
	}

	const bool pushed;
	const bool ordered;

private:
	bool SystemRows() const {
		const auto &options = *Parameters().sample_options;
		return options.method == SampleMethod::SYSTEM_SAMPLE && !options.is_percentage;
	}

	const PipelineCostModel model;
};

} // namespace cbo
} // namespace duckdb
