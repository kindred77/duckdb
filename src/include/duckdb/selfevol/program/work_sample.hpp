#pragma once
#include "duckdb/selfevol/program/program.hpp"

namespace duckdb {
namespace selfevol {

//! One successful execution. Only charge measured time on eligible batches.
struct FilterWork {
	idx_t rows = 0;
	idx_t hits = 0;
	idx_t blocks = 0;
	idx_t eligible_blocks = 0;
	idx_t eligible_rows = 0;
	uint64_t eligible_ns = 0;
	idx_t executions = 0;
	DUCKDB_API void Accumulate(const FilterWork &other);
	DUCKDB_API void Add(idx_t count, idx_t selected, bool eligible, uint64_t nanos);
};

struct HotFilter {
	Program graph;
	idx_t version;
	FilterWork work;
};

} // namespace selfevol
} // namespace duckdb
