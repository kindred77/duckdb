//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/relation_statistics/recursive_cte_estimate.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/relation_statistics/cardinality_value.hpp"

namespace duckdb {

//! Planning assumption for an unknown iteration count. Execution runs to convergence.
static constexpr idx_t RECURSIVE_CTE_ESTIMATED_ITERATIONS = 1000;

inline CardinalityValue EstimateRecursiveCTECardinality(CardinalityValue seed, CardinalityValue step) {
	return seed + step * RECURSIVE_CTE_ESTIMATED_ITERATIONS;
}

} // namespace duckdb
