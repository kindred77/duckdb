#pragma once

#include "duckdb/optimizer/cbo/operators/physical_access.hpp"
#include "duckdb/optimizer/cbo/operators/physical_join.hpp"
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

template <class LOGICAL, CostOperation OPERATION, bool MATERIALIZE = true>
class PhysicalCTE final : public SnapshotOperator<PhysicalCTE<LOGICAL, OPERATION, MATERIALIZE>, LOGICAL> {
public:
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
	optional_ptr<const LocalCostModel> CostModel() const override {
		return model;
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
	using SnapshotOperator::SnapshotOperator;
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
	optional_ptr<const LocalCostModel> CostModel() const override {
		return model;
	}

private:
	const JoinCostModel model {CostOperation::HASH_JOIN};
};
using PhysicalDelimScan = PhysicalLeafScan<LogicalDelimGet>;

} // namespace cbo
} // namespace duckdb
