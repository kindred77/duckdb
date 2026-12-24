#pragma once
#include "duckdb/optimizer/cbo/xforms/implementation_offers.hpp"

#include "duckdb/planner/operator/logical_filter.hpp"

namespace duckdb {
struct NativeFilterBinding {
	unique_ptr<cbo::FilterExecutionBinding> selected;
	bool project = false;
	vector<unique_ptr<Expression>> projection;
};

NativeFilterBinding PrepareNativeFilter(LogicalFilter &op, bool chosen);

} // namespace duckdb
