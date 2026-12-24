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

class Expression;
struct RelationStats;

//! Estimate a single column-literal inequality with the same bounds as a pushed numeric range.
optional_idx EstimateNumericRangeRows(const RelationStats &input, const Expression &predicate);

} // namespace duckdb
