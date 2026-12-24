#pragma once
#include "duckdb/optimizer/cbo/cost/access_cost.hpp"
#include "duckdb/optimizer/cbo/translate/access_mapping.hpp"

#include "duckdb/optimizer/cbo/cost/cost_model.hpp"
#include "duckdb/optimizer/cbo/operators/native_operator_view.hpp"
#include "duckdb/optimizer/cbo/operators/physical_operator.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

namespace duckdb {
namespace cbo {

PositionalInput PositionalScanCapability(const LogicalGet &get);

//! The logical expression identity is unique within a Memo, including repeated evaluations.
template <class LOGICAL>
class NativeRelationalOperator final : public TypedPhysicalOperator<NativeRelationalOperator<LOGICAL>> {
public:
	ExchangeFlow ExchangeInput() const override {
		return LOGICAL::TYPE == LogicalGet::TYPE      ? ExchangeFlow::LEAF
		       : LOGICAL::TYPE == LogicalFilter::TYPE ? ExchangeFlow::FILTER
		                                              : ExchangeFlow::FORWARD;
	}

	NativeRelationalOperator(PhysicalOperatorId family, idx_t identity_p,
	                         shared_ptr<const NativeOperatorSnapshot> semantics_p)
	    : TypedPhysicalOperator<NativeRelationalOperator<LOGICAL>>(family), identity(identity_p),
	      semantics(std::move(semantics_p)) {
		if (!semantics || semantics->GetOperator().type != LOGICAL::TYPE) {
			throw InternalException("Invalid native physical operator semantics");
		}
	}

	PositionalInput Positional(PositionalInput requested, const NativeScalarProperties &scalar) const override {
		if constexpr (LOGICAL::TYPE == LogicalGet::TYPE) {
			return requested == PositionalInput::NONE ? requested : PositionalScanCapability(Parameters());
		}
		if (MapsExpressions() && !scalar.requires_ordered_execution &&
		    requested == PositionalInput::SCAN_OR_PROJECTION) {
			return requested;
		}
		return PositionalInput::NONE;
	}
	bool MapsExpressions() const override {
		return LOGICAL::TYPE == LogicalProjection::TYPE;
	}
	bool ReusesSeed() const override {
		return LOGICAL::TYPE != LogicalGet::TYPE;
	}
	shared_ptr<const CostProgram> PrepareCost(const NativeScalarProperties &scalar) const override {
		if constexpr (LOGICAL::TYPE == LogicalGet::TYPE) {
			return ScanCost(ScanPath::ORDINARY, scalar);
		} else if constexpr (LOGICAL::TYPE == LogicalFilter::TYPE) {
			return ProjectionCost(scalar, FilterCost(false, scalar));
		} else {
			return ProjectionCost(scalar);
		}
	}

	optional_ptr<const ExecutionMapping> Mapping() const override {
		if constexpr (LOGICAL::TYPE == LogicalGet::TYPE) {
			return ScanMapping();
		} else if constexpr (LOGICAL::TYPE == LogicalFilter::TYPE) {
			return FilterMapping();
		} else {
			static_assert(LOGICAL::TYPE == LogicalProjection::TYPE);
			return ProjectionMapping();
		}
	}

	const LOGICAL &Parameters() const {
		return semantics->GetOperator().template Cast<LOGICAL>();
	}

	SourceContract SourceProperties() const override {
		if constexpr (LOGICAL::TYPE == LogicalGet::TYPE) {
			const auto &function = this->Parameters().function;
			return SourceContract::Own(function.order_preservation_type, bool(function.get_partition_data));
		}
		return SourceContract::Forward(SourceRouting::INPUT);
	}

	void ConfigureCost(CostInput &input) const override {
		if constexpr (LOGICAL::TYPE == LogicalGet::TYPE) {
			input.operation = CostOperation::SCAN;
			input.memory_check_deferred = Parameters().function.in_out_function != nullptr;
		} else if constexpr (LOGICAL::TYPE == LogicalFilter::TYPE) {
			input.operation = CostOperation::FILTER;
		} else {
			input.operation = CostOperation::PROJECTION;
		}
	}

	optional_ptr<const LocalCostModel> CostModel() const override {
		return model;
	}

	bool AcceptsArity(idx_t arity) const override {
		return arity == (LOGICAL::TYPE == LogicalOperatorType::LOGICAL_GET ? 0 : 1);
	}

	SourceBehavior Sources() const override {
		return LOGICAL::TYPE == LogicalOperatorType::LOGICAL_GET ? SourceBehavior::SINGLE : SourceBehavior::PROBE;
	}

	bool PreservesOrder() const override {
		return LOGICAL::TYPE != LogicalOperatorType::LOGICAL_GET;
	}

	bool PreservesPartitions() const override {
		return LOGICAL::TYPE != LogicalOperatorType::LOGICAL_GET;
	}

	void RequireInput(idx_t slot, const RequiredProperties &parent, RequiredProperties &input) const override {
		if (slot != 0 || !AcceptsArity(1)) {
			throw InternalException("Invalid relational operator input");
		}
		if constexpr (LOGICAL::TYPE == LogicalOperatorType::LOGICAL_PROJECTION) {
			if (parent.positional_input == PositionalInput::SCAN_OR_PROJECTION) {
				input.positional_input = PositionalInput::SCAN;
			}
			if (parent.allow_distinct_limit_projection) {
				input.distinct_limit = parent.distinct_limit;
			}
		}
	}

	void DeriveProperties(const vector<reference<const DerivedProperties>> &inputs,
	                      DerivedProperties &output) const override {
		if constexpr (LOGICAL::TYPE == LogicalOperatorType::LOGICAL_PROJECTION) {
			if (inputs.size() == 1) {
				output.distinct_limit = inputs[0].get().distinct_limit;
			}
		}
	}

	void DeriveLocalProperties(DerivedProperties &output) const override {
		if constexpr (LOGICAL::TYPE == LogicalOperatorType::LOGICAL_GET) {
			const auto &get = Parameters();
			output.filter_scan_input = bool(get.function.get_staged_filter);
			output.sample_scan_input = get.function.sampling_pushdown && !get.table_filters.HasFilters() &&
			                           !get.dynamic_filters && !get.extra_info.sample_options && get.children.empty();
		}
	}

	bool HasOrigin(idx_t member, const NativeOperatorSnapshot &snapshot) const override {
		return identity == member && semantics.get() == &snapshot;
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
	const RelationalCostModel model;
	const idx_t identity;
	const shared_ptr<const NativeOperatorSnapshot> semantics;
};

using PhysicalScan = NativeRelationalOperator<LogicalGet>;
using PhysicalFilter = NativeRelationalOperator<LogicalFilter>;
using PhysicalProjection = NativeRelationalOperator<LogicalProjection>;

} // namespace cbo
} // namespace duckdb
