#pragma once
#include "duckdb/planner/operator/logical_comparison_join.hpp"

namespace duckdb {
class NativeAsOfLoopPlan;
class PhysicalPlanGenerator;
class PhysicalOperator;

//! Fixed reversed join, row number, comparison projection, grouping and output projection.
struct PreparedAsOfLoop {
	PreparedAsOfLoop(const NativeAsOfLoopPlan &plan, LogicalComparisonJoin &op, const vector<LogicalType> &probe_types,
	                 const vector<LogicalType> &build_types);
	PhysicalOperator &Build(ClientContext &context, PhysicalPlanGenerator &generator, PhysicalOperator &probe,
	                        PhysicalOperator &build, idx_t join_cardinality);

private:
	LogicalComparisonJoin join_op;
	vector<LogicalType> window_types, comp_types, aggr_types, output_types;
	vector<unique_ptr<Expression>> window_select, comp_list, aggregates, groups, project_list;
};
} // namespace duckdb
