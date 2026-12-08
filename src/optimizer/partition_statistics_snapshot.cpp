#include "duckdb/optimizer/partition_statistics_snapshot.hpp"

namespace duckdb {

optional<vector<PartitionColumnStatistics>>
CapturePartitionColumnStatistics(array_ptr<const PartitionStatistics> partitions, const StorageIndex &column,
                                 const LogicalType &type, idx_t max_partitions,
                                 const std::function<void()> &checkpoint) {
	if (partitions.size() > max_partitions) {
		return nullopt;
	}
	vector<PartitionColumnStatistics> result;
	result.reserve(partitions.size());
	for (const auto &partition : partitions) {
		if (checkpoint) {
			checkpoint();
		}
		PartitionColumnStatistics entry;
		entry.row_start = partition.row_start;
		entry.count = partition.count;
		entry.count_type = partition.count_type;
		if (partition.partition_row_group) {
			auto &source = *partition.partition_row_group;
			entry.has_pending_writes = source.HasPendingWrites();
			auto statistics = source.GetColumnStatistics(column);
			if (statistics && statistics->GetType().EqualsIncludingCollation(type)) {
				entry.min_max_exact = source.MinMaxIsExact(column);
				entry.statistics = std::move(statistics);
			}
		}
		result.push_back(std::move(entry));
	}
	return result;
}

} // namespace duckdb
