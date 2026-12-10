//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/distinct_planner.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/bound_result_modifier.hpp"
#include "duckdb/planner/logical_operator.hpp"

namespace duckdb {
class Binder;

//! Plan DISTINCT using native grouping, FIRST aggregates and an output projection.
unique_ptr<LogicalOperator> PlanDistinctAsAggregate(Binder &binder, vector<unique_ptr<Expression>> targets,
                                                    DistinctType distinct_type,
                                                    unique_ptr<BoundOrderModifier> first_order,
                                                    unique_ptr<LogicalOperator> root, TableIndex result_index);
} // namespace duckdb
