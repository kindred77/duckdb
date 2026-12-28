#pragma once

#include "duckdb/optimizer/cbo/translate/order_mapping.hpp"
#include "duckdb/optimizer/cbo/cost/cost_model.hpp"
#include "duckdb/optimizer/cbo/operators/native_operator_view.hpp"
#include "duckdb/optimizer/cbo/operators/physical_operator.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"

namespace duckdb {
namespace cbo {

shared_ptr<const CostProgram> AggregateCost(CostOperation operation);

template <CostOperation ALGORITHM>
const ExecutionMapping &AggregateMapping();

template <CostOperation ALGORITHM>
class PhysicalAggregate final : public TypedPhysicalOperator<PhysicalAggregate<ALGORITHM>> {
public:
	ExchangeFlow ExchangeInput() const override {
		return ALGORITHM == CostOperation::HASH_AGGREGATE || ALGORITHM == CostOperation::PERFECT_HASH_AGGREGATE
		           ? ExchangeFlow::GROUPED
		       : ALGORITHM == CostOperation::UNGROUPED_AGGREGATE ? ExchangeFlow::REDUCTION
		                                                         : ExchangeFlow::UNKNOWN;
	}

	static_assert(ALGORITHM == CostOperation::HASH_AGGREGATE || ALGORITHM == CostOperation::PERFECT_HASH_AGGREGATE ||
	                  ALGORITHM == CostOperation::PARTITIONED_AGGREGATE ||
	                  ALGORITHM == CostOperation::UNGROUPED_AGGREGATE || ALGORITHM == CostOperation::LIMITED_DISTINCT,
	              "Invalid aggregate implementation");

	bool ReusesSeed() const override {
		return true;
	}
	bool RequiresAlternativeSeed() const override {
		return ALGORITHM == CostOperation::LIMITED_DISTINCT;
	}
	PhysicalAggregate(PhysicalOperatorId family, idx_t identity_p, shared_ptr<const NativeOperatorSnapshot> semantics_p)
	    : TypedPhysicalOperator<PhysicalAggregate<ALGORITHM>>(family), identity(identity_p),
	      semantics(std::move(semantics_p)) {
		if (!semantics || semantics->GetOperator().type != LogicalAggregate::TYPE) {
			throw InternalException("Invalid aggregate parameters");
		}
	}

	shared_ptr<const CostProgram> PrepareCost(const NativeScalarProperties &) const override {
		return AggregateCost(ALGORITHM);
	}
	OptimizationLevel Priority() const override {
		return ALGORITHM == CostOperation::HASH_AGGREGATE || ALGORITHM == CostOperation::PERFECT_HASH_AGGREGATE
		           ? OptimizationLevel::HIGH
		           : OptimizationLevel::LOW;
	}

	optional_ptr<const ExecutionMapping> Mapping() const override {
		return AggregateMapping<ALGORITHM>();
	}
	const LogicalAggregate &Parameters() const {
		return semantics->GetOperator().Cast<LogicalAggregate>();
	}

	bool AcceptsArity(idx_t arity) const override {
		return arity == 1;
	}

	SourceBehavior Sources() const override {
		return SourceBehavior::SINGLE;
	}

	SourceContract SourceProperties() const override {
		return SourceContract::Own(ALGORITHM == CostOperation::PARTITIONED_AGGREGATE ||
		                                   ALGORITHM == CostOperation::UNGROUPED_AGGREGATE
		                               ? OrderPreservationType::INSERTION_ORDER
		                               : OrderPreservationType::NO_ORDER);
	}

	void ConfigureCost(CostInput &input) const override {
		input.operation = ALGORITHM;
	}

	optional_ptr<const LocalCostModel> CostModel() const override {
		return model;
	}

	bool HasOrigin(idx_t member, const NativeOperatorSnapshot &snapshot) const override {
		return identity == member && semantics.get() == &snapshot;
	}

	bool Equals(const PhysicalAggregate &other) const {
		return identity == other.identity &&
		       (semantics == other.semantics || semantics->MatchesParameters(*other.semantics));
	}

	hash_t HashParameters() const override {
		return CombineHash(Hash(identity), Hash(Parameters().groups.size()));
	}

private:
	const idx_t identity;
	const shared_ptr<const NativeOperatorSnapshot> semantics;
	const BlockingCostModel model {ALGORITHM};
};

using PhysicalHashAggregate = PhysicalAggregate<CostOperation::HASH_AGGREGATE>;
using PhysicalPerfectHashAggregate = PhysicalAggregate<CostOperation::PERFECT_HASH_AGGREGATE>;

using PhysicalPartitionedAggregate = PhysicalAggregate<CostOperation::PARTITIONED_AGGREGATE>;
using PhysicalUngroupedAggregate = PhysicalAggregate<CostOperation::UNGROUPED_AGGREGATE>;
using PhysicalLimitedDistinct = PhysicalAggregate<CostOperation::LIMITED_DISTINCT>;

class PhysicalOrderEnforcer final : public TypedPhysicalOperator<PhysicalOrderEnforcer> {
public:
	ExchangeFlow ExchangeInput() const override {
		return ExchangeFlow::BARRIER;
	}

	optional_ptr<const ExecutionMapping> Mapping() const override {
		return OrderMapping();
	}
	PhysicalOrderEnforcer(PhysicalOperatorId family, OrderSpec order_p)
	    : TypedPhysicalOperator(family), order(std::move(order_p)) {
		if (order.keys.empty()) {
			throw InternalException("Order enforcer requires an order");
		}
	}

	bool AcceptsArity(idx_t arity) const override {
		return arity == 1;
	}

	SourceBehavior Sources() const override {
		return SourceBehavior::SINGLE;
	}

	void RequireInput(idx_t slot, const RequiredProperties &parent, RequiredProperties &input) const override {
		if (slot) {
			throw InternalException("Invalid order enforcer input");
		}
		if (!(parent.order == order)) {
			throw InternalException("Order enforcer request mismatch");
		}
		input.order = {};
	}

	void DeriveLocalProperties(DerivedProperties &output) const override {
		output.order = order;
		output.single_source = true;
		output.native_single_source = true;
	}

	SourceContract SourceProperties() const override {
		return SourceContract::Own(OrderPreservationType::FIXED_ORDER, true);
	}

	void ConfigureCost(CostInput &input) const override {
		input.operation = CostOperation::SORT;
	}

	optional_ptr<const LocalCostModel> CostModel() const override {
		return model;
	}

	bool Equals(const PhysicalOrderEnforcer &other) const {
		return order == other.order;
	}

	hash_t HashParameters() const override {
		return CombineHash(Hash(static_cast<uint8_t>(order.scope)), Hash(order.keys.size()));
	}

	optional_ptr<const OrderSpec> EnforcedOrder() const override {
		return order;
	}

private:
	const OrderSpec order;
	const OrderingCostModel model {CostOperation::SORT};
};

} // namespace cbo
} // namespace duckdb
