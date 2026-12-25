#pragma once

namespace duckdb {

//! The grouped update reads validity and increments a counter without loading the argument value.
constexpr const char *VALIDITY_COUNT_UPDATE_PROPERTY = "duckdb.cost.validity_count_update";

//! Single-state integer accumulation reads the payload as well as its validity.
constexpr const char *INTEGER_ACCUMULATION_PROPERTY = "duckdb.cost.integer_accumulation";

//! Binary aggregate heaps retain up to N argument/key pairs per group.
constexpr const char *BINARY_HEAP_ENTRY_BYTES_PROPERTY = "duckdb.cost.binary_heap_entry_bytes";

} // namespace duckdb
