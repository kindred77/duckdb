#pragma once
#include "duckdb/optimizer/cbo/operators/native_implementation.hpp"
namespace duckdb {
namespace cbo {
const char *RejectComparison(const LogicalOperator &op, idx_t count, NativePhysicalImplementation implementation);
const char *RejectBlockwise(const LogicalOperator &op, idx_t count);
const char *RejectAsOf(const LogicalOperator &op, idx_t count, NativePhysicalImplementation implementation);
} // namespace cbo
} // namespace duckdb
