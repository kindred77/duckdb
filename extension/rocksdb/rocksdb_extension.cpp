#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/rocksdb/rocks_catalog.hpp"

extern "C" {
DUCKDB_CPP_EXTENSION_ENTRY(rocksdb, loader) {
	duckdb::StorageExtension::Register(duckdb::DBConfig::GetConfig(loader.GetDatabaseInstance()), "rocksdb",
	                                   duckdb::rocks_storage::CreateRocksStorageExtension());
}
}
