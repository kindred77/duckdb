//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/partition_statistics_snapshot.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/array_ptr.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/function/partition_stats.hpp"
#include <functional>

namespace duckdb {

//! Owned metadata for estimates; physical positions do not establish execution arrival order.
struct PartitionColumnStatistics {
	optional_idx row_start;
	idx_t count;
	CountType count_type;
	bool min_max_exact = false;
	bool has_pending_writes = true;
	unique_ptr<BaseStatistics> statistics;
};

//! Bounds copying of an already enumerated partition list, not the provider's enumeration.
optional<vector<PartitionColumnStatistics>>
CapturePartitionColumnStatistics(array_ptr<const PartitionStatistics> partitions, const StorageIndex &column,
                                 const LogicalType &type, idx_t max_partitions,
                                 const std::function<void()> &checkpoint = {});

} // namespace duckdb
