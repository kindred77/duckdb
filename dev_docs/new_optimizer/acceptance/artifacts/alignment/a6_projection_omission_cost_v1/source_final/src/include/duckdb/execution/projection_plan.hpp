#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {
class LogicalProjection;

//! Whether a bound projection is omitted by native physical construction.
bool CanOmitNativeProjection(const LogicalProjection &projection, const vector<LogicalType> &input_types);
} // namespace duckdb
