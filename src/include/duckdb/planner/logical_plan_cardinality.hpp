//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/logical_plan_cardinality.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include <functional>

namespace duckdb {

class LogicalOperator;

//! Proves a singleton without consulting estimated cardinality.
bool PlanReturnsExactlyOneRow(const LogicalOperator &op, const std::function<void()> &checkpoint = {});

} // namespace duckdb
