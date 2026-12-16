#pragma once

#include "duckdb/common/constants.hpp"

namespace duckdb {

struct PlanningCallbackCounter {
	idx_t calls = 0;
	idx_t elapsed_ns = 0;
};

} // namespace duckdb
