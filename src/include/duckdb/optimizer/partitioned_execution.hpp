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
struct PartitionedExecutionInfo;

struct OrderPartitionInfo {
	vector<Value> boundaries;
	vector<idx_t> row_counts;
	vector<idx_t> overlaps;
};

class PartitionedExecution {
public:
	PartitionedExecution(Optimizer &optimizer, unique_ptr<LogicalOperator> &root);

public:
	void Optimize(unique_ptr<LogicalOperator> &op);
	OrderPartitionInfo GetOrderPartitions(LogicalOperator &op, const std::function<void()> &checkpoint = {});

private:
	unique_ptr<PartitionedExecutionInfo> GetSplitInfo(LogicalOperator &op, const std::function<void()> &checkpoint);
	Optimizer &optimizer;
	unique_ptr<LogicalOperator> &root;
	const idx_t num_threads;
};

} // namespace duckdb
