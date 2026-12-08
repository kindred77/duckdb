#include "duckdb/optimizer/partition_statistics_snapshot.hpp"

namespace duckdb {

optional<vector<PartitionColumnStatistics>>
CapturePartitionColumnStatistics(array_ptr<const PartitionStatistics> partitions, const StorageIndex &column,
                                 const LogicalType &type, idx_t max_partitions,
                                 const std::function<void()> &checkpoint) {
	return nullopt;
}

} // namespace duckdb
