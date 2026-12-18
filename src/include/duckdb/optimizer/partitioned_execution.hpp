//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/partitioned_execution.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/logical_operator.hpp"
#include <functional>

namespace duckdb {

class Optimizer;
class LogicalWindow;
struct PartitionedExecutionInfo;

struct OrderPartitionInfo {
	idx_t key_index = 0;
	vector<Value> boundaries;
	vector<idx_t> row_counts;
	vector<idx_t> overlaps;
};

class PartitionedExecution {
public:
	PartitionedExecution(Optimizer &optimizer, unique_ptr<LogicalOperator> &root);

public:
	//! Supported nodes while tracing a range key to its scan.
	static bool CanTraceInput(LogicalOperatorType type, idx_t child_count);
	static bool CanPartitionWindow(const LogicalWindow &window);
	void Optimize(unique_ptr<LogicalOperator> &op);
	OrderPartitionInfo GetOrderPartitions(LogicalOperator &op, const std::function<void()> &checkpoint = {});
	OrderPartitionInfo GetRangePartitions(LogicalOperator &op, const std::function<void()> &checkpoint = {});
	//! Retain only for a suspended checkpoint on the same immutable input chain.
	struct RangeProgress;
	//! Borrow a unary chain from range operator to scan, mapping each parent input into its selected child.
	static OrderPartitionInfo
	GetRangePartitions(Optimizer &optimizer, const vector<reference<const LogicalOperator>> &chain, idx_t cardinality,
	                   const std::function<ColumnBinding(idx_t, const ColumnBinding &)> &map_child_column,
	                   const std::function<void()> &checkpoint, shared_ptr<RangeProgress> &progress);

private:
	unique_ptr<PartitionedExecutionInfo> GetSplitInfo(LogicalOperator &op, const std::function<void()> &checkpoint);
	Optimizer &optimizer;
	unique_ptr<LogicalOperator> &root;
	const idx_t num_threads;
};

} // namespace duckdb
