#pragma once

#include "duckdb/optimizer/cbo/operators/physical_access.hpp"
#include "duckdb/optimizer/cbo/operators/physical_join.hpp"
#include "duckdb/optimizer/cbo/engine/search_engine.hpp"
#include "duckdb/planner/operator/logical_delim_get.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"

namespace duckdb {
namespace cbo {

struct ScopeWork {
	double direct = 0, copied = 0, collections = 0, vector_work = 0, values = 0;
	bool lower_bound = false, using_key = false, recurring = false;
};
class ScopeCostModel final : public LocalCostModel {
public:
	explicit ScopeCostModel(CostOperation operation_p) : operation(operation_p) {
	}
	LocalCost Estimate(const LocalCostInput &input) const override;
	LocalCost LowerBound(const LocalCostInput &input) const override {
		return Estimate(input);
	}

private:
	const CostOperation operation;
};

const ExecutionMapping &MaterializedMapping();
const ExecutionMapping &RecursiveMapping();
shared_ptr<const CostProgram> CTEProducerCost(const NativeScalarProperties &scalar);
shared_ptr<const CostProgram> RecursiveCost(const NativeScalarProperties &scalar);
unique_ptr<InputRefinementTask> RefineProducer(const Memo &memo, NativeStatisticsProvider &statistics);
void CTESourceRequests(SourceRequests &requests, bool materialize);
template <class LOGICAL, CostOperation OPERATION, bool MATERIALIZE = true>
class PhysicalCTE final : public SnapshotOperator<PhysicalCTE<LOGICAL, OPERATION, MATERIALIZE>, LOGICAL> {
public:
	bool Available(const SearchEnvironment &environment, bool recursive) const override {
		if constexpr (OPERATION == CostOperation::CTE && !MATERIALIZE) {
			return !environment.resources.require_known_memory && !recursive;
		}
		return true;
	}

	ExchangeFlow ExchangeInput() const override {
		return OPERATION == CostOperation::CTE ? ExchangeFlow::NESTED : ExchangeFlow::UNKNOWN;
	}

	OutputLayout Layout() const override {
		return OPERATION == CostOperation::CTE ? OutputLayout::Prefix(SourceChild()) : OutputLayout {};
	}

	optional_ptr<const ExecutionMapping> Mapping() const override {
		if constexpr (OPERATION == CostOperation::CTE) {
			return MaterializedMapping();
		}
		return RecursiveMapping();
	}
	shared_ptr<const CostProgram> PrepareCost(const NativeScalarProperties &scalar) const override {
		if constexpr (OPERATION == CostOperation::CTE) {
			return CTEProducerCost(scalar);
		}
		return RecursiveCost(scalar);
	}
	void EnumerateSources(SourceRequests &requests) const override {
		if constexpr (OPERATION == CostOperation::CTE) {
			CTESourceRequests(requests, MATERIALIZE);
		} else {
			cbo::PhysicalOperator::EnumerateSources(requests);
		}
	}
	using SnapshotOperator<PhysicalCTE<LOGICAL, OPERATION, MATERIALIZE>, LOGICAL>::SnapshotOperator;
	bool AcceptsArity(idx_t count) const override {
		return count == 2;
	}
	bool PreservesOrder() const override {
		return OPERATION == CostOperation::CTE;
	}
	SourceBehavior Sources() const override {
		return PreservesOrder() ? SourceBehavior::PROBE : SourceBehavior::SINGLE;
	}
	vector<idx_t> ChildOptimizationOrder() const override {
		return {0, 1};
	}
	SourceContract SourceProperties() const override {
		return OPERATION == CostOperation::CTE ? SourceContract::Forward(SourceRouting::INPUT)
		                                       : SourceContract::Own(OrderPreservationType::INSERTION_ORDER);
	}

	optional<InputRefinement> Refinement() const override {
		if constexpr (OPERATION == CostOperation::CTE) {
			return InputRefinement {0, RefineProducer};
		}
		return nullopt;
	}
	bool ReusesSeed() const override {
		return OPERATION == CostOperation::CTE;
	}
	bool ConsiderSeedAfter(const CostContext &seed) const override {
		if constexpr (OPERATION != CostOperation::CTE || !MATERIALIZE) {
			return true;
		}
		if (seed.key->inputs.cte_plans.empty() || seed.input.operation != CostOperation::CTE ||
		    seed.input.cte_policy != CTEExecutionPolicy::ADAPTIVE) {
			return true;
		}
		// Retry a local failure. Nested fallbacks compete in optional search.
		const auto &consumer = *seed.children.at(1);
		return seed.cost.deferred_admission &&
		       !(consumer.input.operation == CostOperation::CTE && consumer.cost.deferred_admission);
	}

	void RefineInput(const InputRequestContext &ctx, ChildOptimizationRequest &request) const override {
		if (ctx.slot == 0) {
			return;
		}
		const auto &producer = ctx.Producer(0);
		auto inputs = ctx.parent.inputs;
		// Statistics demand maps parent slots into the consumer's own output layout.
		inputs.relational = {};
		const auto id = this->Parameters().table_index;
		inputs.cte_statistics.push_back({id, producer->statistics, producer->baseline_statistics});
		inputs.cte_plans.push_back({id, producer, Policy()});
		request.inputs = std::move(inputs);
	}

	void ConfigureCost(CostInput &input) const override {
		input.operation = OPERATION;
		input.cte_policy = Policy();
		if constexpr (OPERATION == CostOperation::CTE) {
			input.memory_check_deferred = !MATERIALIZE;
		} else {
			input.ref_recurring = this->Parameters().ref_recurring;
			input.recursive_using_key = !this->Parameters().key_targets.empty();
			if (OPERATION == CostOperation::RECURSIVE_UNION || input.recursive_using_key) {
				input.aggregate_memory_bytes = 0;
			}
		}
	}

	optional_ptr<const LocalCostModel> CostModel() const override {
		return model;
	}
	idx_t SourceChild() const override {
		return OPERATION == CostOperation::CTE ? 1 : 0;
	}

	void DeriveProperties(const vector<reference<const DerivedProperties>> &selected,
	                      DerivedProperties &derived) const override {
		if (OPERATION == CostOperation::CTE && selected.size() == 2) {
			const auto &query = selected[SourceChild()].get();
			derived.source_batch_index = query.source_batch_index;
			derived.preserve_source_order = query.preserve_source_order;
			derived.native_source_order = query.native_source_order;
			derived.native_source_batch_index = query.native_source_batch_index;
		}
	}

	CTEExecutionPolicy Policy() const {
		return MATERIALIZE ? CTEExecutionPolicy::MATERIALIZE : CTEExecutionPolicy::ADAPTIVE;
	}

private:
	const ScopeCostModel model {OPERATION};
};

using PhysicalAdaptiveCTE = PhysicalCTE<LogicalMaterializedCTE, CostOperation::CTE, false>;
using PhysicalMaterializedCTE = PhysicalCTE<LogicalMaterializedCTE, CostOperation::CTE>;
class PhysicalDelimJoin final : public SnapshotOperator<PhysicalDelimJoin, LogicalComparisonJoin> {
public:
	OptimizationLevel Priority() const override {
		return OptimizationLevel::HIGH;
	}

	using SnapshotOperator::SnapshotOperator;
	optional_ptr<const ExecutionMapping> Mapping() const override {
		return HashJoinMapping();
	}
	bool AcceptsArity(idx_t count) const override {
		return count == 2;
	}
	SourceBehavior Sources() const override {
		return SourceBehavior::SINGLE;
	}
	InputRole Role(idx_t slot) const override {
		return slot == 1 ? InputRole::BUILD : InputRole::PROBE;
	}
	idx_t Producer() const {
		return Parameters().delim_flipped ? 1 : 0;
	}
	vector<idx_t> ChildOptimizationOrder() const override {
		return {Producer(), 1 - Producer()};
	}
	void RefineInput(const InputRequestContext &ctx, ChildOptimizationRequest &request) const override {
		if (ctx.slot == Producer()) {
			return;
		}
		const auto &producer = ctx.Producer(Producer());
		auto inputs = ctx.parent.inputs;
		inputs.relational = {};
		for (auto scan : ctx.statistics.GetDelimScans(ctx.expression)) {
			inputs.cte_statistics.push_back({scan, producer->statistics, producer->baseline_statistics});
		}
		request.inputs = std::move(inputs);
	}

	shared_ptr<const CostProgram> PrepareCost(const NativeScalarProperties &scalar) const override {
		return HashJoinCost(scalar, Parameters());
	}

	void ConfigureCost(CostInput &input) const override {
		input.operation = CostOperation::HASH_JOIN;
		input.delim_producer = Producer();
		input.variable_state = true;
	}

	optional_ptr<const LocalCostModel> CostModel() const override {
		return model;
	}

private:
	const JoinCostModel model {CostOperation::HASH_JOIN};
};
using PhysicalDelimScan = PhysicalLeafScan<LogicalDelimGet>;

} // namespace cbo
} // namespace duckdb
