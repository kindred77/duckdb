#pragma once

#include "duckdb/planner/operator/logical_filter.hpp"

namespace duckdb {
struct NativeFilterBinding {
	bool project = false;
	vector<unique_ptr<Expression>> projection;
};

NativeFilterBinding PrepareNativeFilter(LogicalFilter &op, bool chosen);

} // namespace duckdb
