#pragma once

namespace duckdb {

//! The grouped update reads validity and increments a counter without loading the argument value.
constexpr const char *VALIDITY_COUNT_UPDATE_PROPERTY = "duckdb.cost.validity_count_update";

} // namespace duckdb
