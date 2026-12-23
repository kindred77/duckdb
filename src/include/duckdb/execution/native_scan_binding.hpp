#pragma once

#include "duckdb/planner/operator/logical_get.hpp"

namespace duckdb {
class PhysicalOperator;
class PhysicalPlanGenerator;

//! Frozen scan output, residual predicates and the projection restoring the requested layout.
struct NativeScanBinding {
	unique_ptr<TableFilterSet> filters;
	vector<LogicalType> scan_types;
	vector<idx_t> projection_ids;
	vector<unique_ptr<Expression>> residual;
	vector<LogicalType> output_types;
	vector<unique_ptr<Expression>> projection;
	bool pushdown = false;
	bool project = false;
};

unique_ptr<NativeScanBinding> PrepareNativeScan(LogicalGet &get);
PhysicalOperator &EmitNativeScan(PhysicalPlanGenerator &generator, LogicalGet &get, NativeScanBinding &binding);

} // namespace duckdb
