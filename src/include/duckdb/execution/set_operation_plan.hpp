//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/set_operation_plan.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/types.hpp"

namespace duckdb {
class ClientContext;
class LogicalSetOperation;

struct SetOperationWindowMaterialization {
	idx_t row_width = 0;
	bool variable_width = false;
	bool partitioned = false;
	idx_t sort_key_width = 0;
	idx_t sort_payload_width = 0;
	bool variable_sort_width = false;
};

//! Describes the fixed bag implementation without allocating execution state.
vector<SetOperationWindowMaterialization>
GetSetOperationWindowMaterializations(ClientContext &context, const LogicalSetOperation &op,
                                      const vector<vector<LogicalType>> &input_types);
} // namespace duckdb
