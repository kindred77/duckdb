#include "duckdb/optimizer/partition_statistics_snapshot.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

namespace duckdb {

optional<vector<PartitionColumnStatistics>>
CaptureSourcePartitionColumnStatistics(ClientContext &context, const LogicalGet &get, ProjectionIndex column,
                                       idx_t max_partitions, const std::function<void()> &checkpoint) {
	const auto enumerate = get.function.get_partition_stats_bounded;
	if (!enumerate || !column.IsValid() || column.GetIndex() >= get.GetColumnIds().size()) {
		return nullopt;
	}
	const auto &column_index = get.GetColumnIndex(column);
	StorageIndex storage_index;
	if (!get.TryGetStorageIndex(column_index, storage_index)) {
		return nullopt;
	}
	GetPartitionStatsInput input(get.function, get.bind_data.get());
	auto partitions = enumerate(context, input, max_partitions, checkpoint);
	if (!partitions) {
		return nullopt;
	}
	if (partitions->size() > max_partitions) {
		throw InternalException("Table function exceeded its partition limit");
	}
	if (partitions->empty()) {
		return vector<PartitionColumnStatistics>();
	}
	return CapturePartitionColumnStatistics(
	    array_ptr<const PartitionStatistics>(partitions->data(), partitions->size()), storage_index,
	    get.GetColumnType(column_index), max_partitions, checkpoint);
}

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
