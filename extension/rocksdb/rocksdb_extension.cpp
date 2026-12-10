#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/rocksdb/rocks_catalog.hpp"
#include "duckdb/rocksdb/rocks_statement.hpp"
#include "storage/node_base_policy.hpp"

extern "C" {
DUCKDB_CPP_EXTENSION_ENTRY(rocksdb, loader) {
	auto &config = duckdb::DBConfig::GetConfig(loader.GetDatabaseInstance());
	duckdb::ExtensionOption policy(
	    "Node defaults for Rocks Base generation; replace with a map of base_* overrides, or RESET to defaults.",
	    duckdb::LogicalType::MAP(duckdb::LogicalType::VARCHAR, duckdb::LogicalType::UBIGINT),
	    duckdb::rocks_storage::domain_detail::ValidateNodeBasePolicy,
	    duckdb::Value::MAP(duckdb::LogicalType::VARCHAR, duckdb::LogicalType::UBIGINT, {}, {}),
	    duckdb::SetScope::GLOBAL, false, false);
	policy.supports_session = false;
	config.AddExtensionOption("rocksdb_base_policy", std::move(policy));
	duckdb::rocks_storage::RegisterRocksStatementPlanning(config);
	duckdb::StorageExtension::Register(config, "rocksdb", duckdb::rocks_storage::CreateRocksStorageExtension());
}
}
