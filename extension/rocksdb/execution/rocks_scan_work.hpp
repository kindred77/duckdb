#pragma once

#include "duckdb/rocksdb/rocks_catalog.hpp"
#include "duckdb/function/table_function.hpp"

namespace duckdb::rocks_storage {
unique_ptr<TableScanWork> EstimateRocksScanWork(ClientContext &context, const LogicalGet &get,
                                                shared_ptr<TableFunctionInfo> &state,
                                                const shared_ptr<RocksTableEntry> &entry,
                                                const shared_ptr<StorageSnapshot> &view, bool storage_filtering,
                                                optional_ptr<const vector<ColumnPredicate>> predicates);
} // namespace duckdb::rocks_storage
