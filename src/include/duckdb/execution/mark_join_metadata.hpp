//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/mark_join_metadata.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {
class BoundAggregateExpression;
class ClientContext;

vector<unique_ptr<BoundAggregateExpression>> BindCorrelatedMarkJoinAggregates(ClientContext &context);
} // namespace duckdb
