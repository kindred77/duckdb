#pragma once

#include "duckdb/optimizer/cbo/translate/join_mapping.hpp"
#include "duckdb/optimizer/cbo/cost/join_cost.hpp"
#include "duckdb/optimizer/cbo/cost/cost_model.hpp"
#include "duckdb/optimizer/cbo/operators/native_operator_view.hpp"
#include "duckdb/optimizer/cbo/operators/physical_operator.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"

namespace duckdb {
namespace cbo {

const ExecutionMapping &HashJoinMapping();

//! Input slots describe execution roles. Search order does not permute these slots.
template <CostOperation ALGORITHM>
class PhysicalComparisonJoin final : public TypedPhysicalOperator<PhysicalComparisonJoin<ALGORITHM>> {
public:
	ExchangeFlow ExchangeInput() const override {
		return ExchangeFlow::BUILD_FIRST;
	}

	static constexpr idx_t PROBE = 0;
	static constexpr idx_t BUILD = 1;
	static_assert(ALGORITHM == CostOperation::HASH_JOIN || ALGORITHM == CostOperation::NESTED_LOOP_JOIN,
	              "Invalid comparison join implementation");

	PhysicalComparisonJoin(PhysicalOperatorId family, idx_t identity_p,
	                       shared_ptr<const NativeOperatorSnapshot> semantics_p)
	    : TypedPhysicalOperator<PhysicalComparisonJoin<ALGORITHM>>(family), identity(identity_p),
	      semantics(std::move(semantics_p)) {
		if (!semantics || semantics->GetOperator().type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
		    Parameters().conditions.empty()) {
			throw InternalException("Invalid physical comparison join semantics");
		}
	}

	OptimizationLevel Priority() const override {
		return ALGORITHM == CostOperation::HASH_JOIN ? OptimizationLevel::HIGH : OptimizationLevel::LOW;
	}

	bool ReusesSeed() const override {
		return true;
	}

	optional_ptr<const ExecutionMapping> Mapping() const override {
		if constexpr (ALGORITHM == CostOperation::HASH_JOIN) {
			return HashJoinMapping();
		}
		return NestedLoopMapping();
	}

	const LogicalComparisonJoin &Parameters() const {
		return semantics->GetOperator().Cast<LogicalComparisonJoin>();
	}

	bool RequiresOriginalInputs() const override {
		return true;
	}

	bool AcceptsArity(idx_t arity) const override {
		return arity == 2;
	}

	InputRole Role(idx_t slot) const override {
		if (slot > BUILD) {
			throw InternalException("Invalid physical join input slot");
		}
		return slot == PROBE ? InputRole::PROBE : InputRole::BUILD;
	}

	vector<idx_t> ChildOptimizationOrder() const override {
		if constexpr (ALGORITHM == CostOperation::HASH_JOIN) {
			return {BUILD, PROBE};
		}
		return {PROBE, BUILD};
	}

	SourceBehavior Sources() const override {
		if (ALGORITHM == CostOperation::HASH_JOIN || PropagatesBuildSide(Parameters().join_type)) {
			return SourceBehavior::MULTIPLE;
		}
		return SourceBehavior::PROBE;
	}

	void RequireInput(idx_t slot, const RequiredProperties &parent, RequiredProperties &input) const override {
		input.single_source =
		    Role(slot) == InputRole::PROBE && Sources() == SourceBehavior::PROBE && parent.single_source;
	}

	SourceContract SourceProperties() const override {
		return Sources() == SourceBehavior::PROBE ? SourceContract::Forward(SourceRouting::PROBE)
		                                          : SourceContract::Own(OrderPreservationType::NO_ORDER);
	}

	shared_ptr<const CostProgram> PrepareCost(const NativeScalarProperties &scalar) const override {
		if constexpr (ALGORITHM == CostOperation::HASH_JOIN) {
			return HashJoinCost(scalar, Parameters());
		}
		return ComparisonCost(scalar);
	}

	void ConfigureCost(CostInput &input) const override {
		input.operation = ALGORITHM;
		input.variable_state = true;
	}

	optional_ptr<const LocalCostModel> CostModel() const override {
		return model;
	}

	bool HasOrigin(idx_t member, const NativeOperatorSnapshot &snapshot) const override {
		return identity == member && semantics.get() == &snapshot;
	}

	bool Equals(const PhysicalComparisonJoin &other) const {
		return identity == other.identity &&
		       (semantics == other.semantics || semantics->MatchesParameters(*other.semantics));
	}

	hash_t HashParameters() const override {
		return CombineHash(Hash(identity), Hash(static_cast<uint8_t>(Parameters().join_type)));
	}

private:
	const idx_t identity;
	const shared_ptr<const NativeOperatorSnapshot> semantics;
	const JoinCostModel model {ALGORITHM};
};

using PhysicalHashJoin = PhysicalComparisonJoin<CostOperation::HASH_JOIN>;
using PhysicalNestedLoopJoin = PhysicalComparisonJoin<CostOperation::NESTED_LOOP_JOIN>;

} // namespace cbo
} // namespace duckdb
