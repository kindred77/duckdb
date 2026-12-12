#pragma once

#include "duckdb/rocksdb/rocks_catalog.hpp"
#include "duckdb/function/table_function.hpp"

namespace duckdb::rocks_storage {
class PlanningFactsState;
struct StagedScanWork {
	vector<uint32_t> early_columns, final_columns;
	idx_t batch_rows = 0;
};
unique_ptr<TableScanWork> EstimateRocksScanWork(ClientContext &context, const LogicalGet &get,
                                                shared_ptr<TableFunctionInfo> &state,
                                                const shared_ptr<RocksTableEntry> &entry,
                                                const shared_ptr<StorageSnapshot> &view, bool storage_filtering,
                                                optional_ptr<const vector<ColumnPredicate>> predicates,
                                                optional_ptr<const StagedScanWork> staged = nullptr,
                                                shared_ptr<PlanningFactsState> facts = nullptr);
} // namespace duckdb::rocks_storage
