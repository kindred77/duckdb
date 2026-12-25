//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/relation_statistics/numeric_range.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/optional_idx.hpp"

namespace duckdb {

class LogicalFilter;
struct RelationStats;

//! Estimate direct column-literal inequalities with the same bounds as a pushed numeric range.
optional_idx EstimateNumericRangeRows(const RelationStats &input, const LogicalFilter &filter);

} // namespace duckdb
