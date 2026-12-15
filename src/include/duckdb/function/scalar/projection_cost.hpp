#pragma once

namespace duckdb {

//! The scalar writes its own fixed-width result vector for a non-constant batch.
constexpr const char *FIXED_RESULT_VECTOR_PROPERTY = "duckdb.cost.fixed_result_vector";

//! The scalar performs the final division of a wide integer accumulator.
constexpr const char *INTEGER_FINALIZE_PROPERTY = "duckdb.cost.integer_finalize";

} // namespace duckdb
