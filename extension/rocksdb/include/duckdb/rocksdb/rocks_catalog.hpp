#pragma once

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/rocksdb/rocks_transaction.hpp"

namespace duckdb {
class StorageExtension;
namespace rocks_storage {

class RocksSchemaEntry;
class RocksWriteQueue;
class RocksTableEntry;
class BaseMaintenanceRegistration;
struct CachedPlanningLayout;

enum class ScanReadMode : uint8_t { Full, EarlySelectionLate };

class RocksCatalog final : public Catalog {
public:
	RocksCatalog(AttachedDatabase &db, shared_ptr<StorageDomain> domain, string path,
	             std::unique_ptr<BaseMaintenanceRegistration> maintenance = nullptr);
	~RocksCatalog() override;
	void Initialize(bool load_builtin) override;
	string GetCatalogType() override;
	ErrorData SupportsCreateTable(BoundCreateTableInfo &info) override;
	optional_idx GetCatalogVersion(ClientContext &context) override;
	optional_ptr<CatalogEntry> CreateSchema(CatalogTransaction transaction, CreateSchemaInfo &info) override;
	optional_ptr<SchemaCatalogEntry> LookupSchema(CatalogTransaction transaction, const EntryLookupInfo &lookup,
	                                              OnEntryNotFound if_not_found) override;
	void ScanSchemas(ClientContext &context, std::function<void(SchemaCatalogEntry &)> callback) override;
	void DropSchema(ClientContext &context, DropInfo &info) override;
	PhysicalOperator &PlanCreateTableAs(ClientContext &, PhysicalPlanGenerator &, LogicalCreateTable &,
	                                    PhysicalOperator &) override;
	PhysicalOperator &PlanInsert(ClientContext &, PhysicalPlanGenerator &, LogicalInsert &,
	                             optional_ptr<PhysicalOperator>) override;
	PhysicalOperator &PlanDelete(ClientContext &, PhysicalPlanGenerator &, LogicalDelete &,
	                             PhysicalOperator &) override;
	PhysicalOperator &PlanUpdate(ClientContext &, PhysicalPlanGenerator &, LogicalUpdate &,
	                             PhysicalOperator &) override;
	DatabaseSize GetDatabaseSize(ClientContext &context) override;
	bool InMemory() override;
	string GetDBPath() override;
	shared_ptr<StorageDomain> Domain() const;
	std::shared_ptr<const CachedPlanningLayout> GetPlanningLayout(bool keyed);
	RocksWriteQueue &WriteQueue();
	RocksTransaction &TransactionFor(ClientContext &context);
	shared_ptr<RocksSchemaEntry> Schema(RocksTransaction &transaction, ObjectId object,
	                                    optional_ptr<StorageSnapshot> view = nullptr);
	shared_ptr<RocksTableEntry> Table(RocksTransaction &transaction, const shared_ptr<RocksSchemaEntry> &schema,
	                                  ObjectId object, optional_ptr<StorageSnapshot> view = nullptr);

private:
	friend struct CachedPlanningLayout;
	std::mutex planning_layout_lock;
	TableId observed_table = 0;
	uint64_t observed_sequence = 0;
	std::shared_ptr<const CachedPlanningLayout> planning_layout;
	std::shared_ptr<const CachedPlanningLayout> keyless_planning_layout;
	shared_ptr<StorageDomain> domain;
	unique_ptr<RocksWriteQueue> write_queue;
	string path;
	std::unique_ptr<BaseMaintenanceRegistration> maintenance;
};

class RocksSchemaEntry final : public SchemaCatalogEntry, public enable_shared_from_this<RocksSchemaEntry> {
public:
	RocksSchemaEntry(RocksCatalog &catalog, ObjectId object, CreateSchemaInfo &info,
	                 shared_ptr<StorageReservation> budget);
	void Scan(ClientContext &context, CatalogType type, const std::function<void(CatalogEntry &)> &callback) override;
	void Scan(CatalogType type, const std::function<void(CatalogEntry &)> &callback) override;
	optional_ptr<CatalogEntry> LookupEntry(CatalogTransaction transaction, const EntryLookupInfo &lookup) override;
	optional_ptr<CatalogEntry> CreateTable(CatalogTransaction transaction, BoundCreateTableInfo &info) override;
	void DropEntry(ClientContext &context, DropInfo &info) override;
	void Alter(CatalogTransaction transaction, AlterInfo &info) override;
	optional_ptr<CatalogEntry> CreateIndex(CatalogTransaction, CreateIndexInfo &, TableCatalogEntry &) override;
	optional_ptr<CatalogEntry> CreateFunction(CatalogTransaction, CreateFunctionInfo &) override;
	optional_ptr<CatalogEntry> CreateView(CatalogTransaction, CreateViewInfo &) override;
	optional_ptr<CatalogEntry> CreateSequence(CatalogTransaction, CreateSequenceInfo &) override;
	optional_ptr<CatalogEntry> CreateType(CatalogTransaction, CreateTypeInfo &) override;
	RocksCatalog &Owner();

private:
	shared_ptr<AttachedDatabase> database_owner;
	shared_ptr<StorageReservation> budget;
};

class RocksTableEntry final : public TableCatalogEntry, public enable_shared_from_this<RocksTableEntry> {
public:
	RocksTableEntry(RocksCatalog &catalog, shared_ptr<RocksSchemaEntry> schema, ObjectId object, CreateTableInfo &info,
	                shared_ptr<StorageReservation> budget, const BaseStorageOverrides &base_storage);
	unique_ptr<CreateInfo> GetInfo() const override;
	const ColumnList &GetColumns() const override;
	unique_ptr<BaseStatistics> GetStatistics(ClientContext &context, column_t column) override;
	TableFunction GetScanFunction(ClientContext &context, unique_ptr<FunctionData> &bind_data) override;
	TableFunction GetScanFunction(ClientContext &context, unique_ptr<FunctionData> &bind_data, ScanReadMode mode);
	TableStorageInfo GetStorageInfo(ClientContext &context) override;
	virtual_column_map_t GetVirtualColumns() const override;
	RocksCatalog &Owner();

private:
	shared_ptr<RocksSchemaEntry> schema_owner;
	shared_ptr<StorageReservation> budget;
	ColumnList columns;
	BaseStorageOverrides base_storage;
};

shared_ptr<StorageExtension> CreateRocksStorageExtension();

} // namespace rocks_storage
} // namespace duckdb
