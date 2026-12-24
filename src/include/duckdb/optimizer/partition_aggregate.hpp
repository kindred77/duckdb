//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/partition_aggregate.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/function/partition_stats.hpp"
#include <functional>

namespace duckdb {

class ClientContext;
class LogicalGet;
class LogicalOperator;

//! Replace a scalar aggregate only when the supplied partitions prove every result.
void TryFoldPartitionAggregates(ClientContext &context, unique_ptr<LogicalOperator> &plan,
                                const std::function<vector<PartitionStatistics>(LogicalGet &)> &enumerate,
                                const std::function<void()> &checkpoint = {});

} // namespace duckdb
