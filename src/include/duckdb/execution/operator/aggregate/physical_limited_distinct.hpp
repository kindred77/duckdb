//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/operator/aggregate/physical_limited_distinct.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/common/optional_idx.hpp"

namespace duckdb {
class LogicalAggregate;
class LogicalLimit;

class NativeLimitedDistinctPlan {
public:
	static constexpr idx_t MAXIMUM_LIMIT = 100000;
	explicit NativeLimitedDistinctPlan(idx_t limit_p) : limit(limit_p) {
	}
	static optional_idx GetLimit(const LogicalLimit &op);
	static bool SupportsGroups(idx_t groups, idx_t aggregates, idx_t grouping_sets, idx_t grouping_functions);
	static bool CanUsePerfectHash(const vector<idx_t> &bits, idx_t limit);
	void Validate(const LogicalAggregate &op) const;
	const idx_t limit;
};

//! PhysicalLimitedDistinct implements DISTINCT ... LIMIT N or GROUP BY ... LIMIT N
//! using a hash table with early termination once enough distinct groups are found.
class PhysicalLimitedDistinct : public PhysicalOperator {
public:
	static constexpr const PhysicalOperatorType TYPE = PhysicalOperatorType::LIMITED_DISTINCT;

public:
	PhysicalLimitedDistinct(PhysicalPlan &physical_plan, vector<LogicalType> types,
	                        vector<unique_ptr<Expression>> groups, vector<unique_ptr<Expression>> aggregates,
	                        idx_t limit, idx_t estimated_cardinality);

	//! The group-by columns
	vector<unique_ptr<Expression>> groups;
	//! The aggregate expressions (FIRST() for DISTINCT ON non-group cols; empty for plain DISTINCT)
	vector<unique_ptr<Expression>> aggregates;
	//! The types of the group columns
	vector<LogicalType> group_types;
	//! Per-local group stop threshold; the consuming LIMIT enforces the final row count.
	idx_t limit;

public:
	// Source interface
	unique_ptr<GlobalSourceState> GetGlobalSourceState(ClientContext &context) const override;
	unique_ptr<LocalSourceState> GetLocalSourceState(ExecutionContext &context,
	                                                 GlobalSourceState &gstate) const override;
	SourceResultType GetDataInternal(ExecutionContext &context, DataChunk &chunk,
	                                 OperatorSourceInput &input) const override;

	ProgressData GetProgress(ClientContext &context, GlobalSourceState &gstate) const override;
	void SourceFinished(ClientContext &context, GlobalSourceState &gstate) const override;

	bool IsSource() const override {
		return true;
	}
	bool ParallelSource() const override {
		return false;
	}
	OrderPreservationType SourceOrder() const override {
		return OrderPreservationType::NO_ORDER;
	}

public:
	// Sink interface
	SinkResultType Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const override;
	SinkCombineResultType Combine(ExecutionContext &context, OperatorSinkCombineInput &input) const override;
	SinkFinalizeType Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
	                          OperatorSinkFinalizeInput &input) const override;

	unique_ptr<LocalSinkState> GetLocalSinkState(ExecutionContext &context) const override;
	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &context) const override;

	bool IsSink() const override {
		return true;
	}
	bool ParallelSink() const override {
		return true;
	}
	bool SinkOrderDependent() const override {
		return false;
	}
	PipelineSourceConsumption GetSourceConsumption() const override {
		return PipelineSourceConsumption::MAY_STOP_EARLY;
	}

public:
	InsertionOrderPreservingMap<string> ParamsToString() const override;
};

} // namespace duckdb
