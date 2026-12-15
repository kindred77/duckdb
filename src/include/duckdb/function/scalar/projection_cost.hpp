#pragma once

namespace duckdb {

//! The scalar writes its own fixed-width result vector for a non-constant batch.
constexpr const char *FIXED_RESULT_VECTOR_PROPERTY = "duckdb.cost.fixed_result_vector";

} // namespace duckdb
