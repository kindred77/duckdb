#include "../transaction/rocks_write_queue.hpp"
#include "duckdb/rocksdb/rocks_catalog.hpp"
#include "duckdb/rocksdb/rocks_transaction_manager.hpp"
#include "duckdb/rocksdb/rocks_statement.hpp"
#include "../storage/storage_reservation.hpp"
#include "../storage/host_native_resources.hpp"
#include "../storage/node_base_policy.hpp"
#include "../storage/base_maintenance.hpp"
#include "duckdb/rocksdb/native_delta_options.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression_binder/constant_binder.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/storage/database_size.hpp"
#include "duckdb/storage/table_storage_info.hpp"

#include <algorithm>

namespace duckdb {
namespace rocks_storage {
namespace {
struct RocksStorageInfo : StorageExtensionInfo {
	std::mutex mutex;
	std::weak_ptr<migration::NativeResources> native;
	std::weak_ptr<BaseMaintenance> maintenance;

	std::unique_ptr<BaseMaintenanceRegistration>
	Maintain(DatabaseInstance &db, shared_ptr<StorageDomain> domain,
	         const std::shared_ptr<migration::NativeResources> &resources) {
		std::lock_guard<std::mutex> guard(mutex);
		auto runtime = maintenance.lock();
		if (!runtime) {
			runtime = std::make_shared<BaseMaintenance>(db, resources);
			maintenance = runtime;
		}
		return runtime->Register(std::move(domain));
	}

	std::shared_ptr<migration::NativeResources> Native(BufferManager &manager) {
		std::lock_guard<std::mutex> guard(mutex);
		auto result = native.lock();
		if (!result) {
			result = domain_detail::CreateHostNativeResources(manager);
			native = result;
		}
		return result;
	}
};

[[noreturn]] void Unsupported(const char *operation) {
	throw NotImplementedException("Rocks storage does not support %s", operation);
}

RocksTransaction &NativeTransaction(CatalogTransaction transaction) {
	if (!transaction.transaction) {
		Unsupported("catalog access without a client transaction");
	}
	return transaction.transaction->Cast<RocksTransaction>();
}

void StoreInfo(StorageTransaction &transaction, BufferManager &manager, idx_t limit, ObjectId object,
               const CreateInfo &info) {
	auto buffer = manager.GetBufferAllocator().Allocate(limit);
	MemoryStream stream(buffer.get(), limit);
	BinarySerializer::Serialize(info, stream);
	transaction.SetCatalogRecordBytes(
	    object, std::string_view(reinterpret_cast<const char *>(buffer.get()), stream.GetPosition()));
}

unique_ptr<CreateInfo> LoadInfo(RocksTransaction &transaction, ObjectId object, optional_ptr<StorageSnapshot> view) {
	auto record = view ? view->CatalogRecord(object) : transaction.Storage().CatalogRecord(object);
	if (!record) {
		throw IOException("Rocks catalog object record is missing");
	}
	auto budget = transaction.EntryBudget();
	if (record->size() > (budget->bytes - MinValue<idx_t>(budget->bytes, budget->used)) / 16) {
		throw OutOfMemoryException("Rocks decoded catalog entry exceeds metadata budget");
	}
	budget->Take(record->size() * 16);
	budget->Take(1024);
	MemoryStream stream(reinterpret_cast<data_ptr_t>(record->data()), record->size());
	auto result = BinaryDeserializer::Deserialize<CreateInfo>(stream);
	if (stream.GetPosition() != record->size()) {
		throw IOException("Rocks catalog object has trailing bytes");
	}
	return result;
}

StorageTableDefinition Definition(CreateTableInfo &info, StorageReservation &scratch) {
	if (info.query || !info.options.empty() || !info.partition_keys.empty() || !info.sort_keys.empty()) {
		Unsupported("CTAS, table options, partition keys or sort keys");
	}
	const auto count = info.columns.PhysicalColumnCount();
	if (count >= UINT32_MAX ||
	    count > (scratch.bytes - MinValue<idx_t>(scratch.bytes, 1024)) / (sizeof(StorageColumn) * 2)) {
		throw OutOfMemoryException("Rocks schema conversion exceeds metadata budget");
	}
	scratch.Take(1024 + count * sizeof(StorageColumn) * 2);
	StorageTableDefinition result;
	result.columns.reserve(count);
	result.primary_key_column = 0;
	for (const auto &column : info.columns.Logical()) {
		if (column.Generated()) {
			Unsupported("generated columns");
		}
		result.columns.push_back({uint32_t(result.columns.size() + 1), column.Type(), true});
	}
	for (const auto &constraint : info.constraints) {
		if (constraint->type == ConstraintType::NOT_NULL) {
			const auto index = constraint->Cast<NotNullConstraint>().index.index;
			result.columns.at(index).nullable = false;
		} else if (constraint->type == ConstraintType::UNIQUE) {
			const auto &unique = constraint->Cast<UniqueConstraint>();
			const auto indexes = unique.GetLogicalIndexes(info.columns);
			if (!unique.IsPrimaryKey() || unique.IsDeferred() || indexes.size() != 1 || result.primary_key_column) {
				Unsupported("constraints other than one explicit non-deferred single-column primary key");
			}
			result.primary_key_column = uint32_t(indexes[0].index + 1);
			result.columns.at(indexes[0].index).nullable = false;
		} else {
			Unsupported("this table constraint");
		}
	}
	if (!result.primary_key_column) {
		throw InvalidInputException("Rocks table requires an explicit single-column primary key");
	}
	const auto primary = result.columns.begin() + (result.primary_key_column - 1);
	std::rotate(result.columns.begin(), primary, primary + 1);
	return result;
}

BaseStorageOverrides BindBaseOptions(ClientContext &context,
                                     const case_insensitive_map_t<unique_ptr<ParsedExpression>> &options,
                                     BaseStorageOverrides overrides = {}) {
	if (options.size() > domain_detail::BASE_POLICY_OPTIONS.size()) {
		throw InvalidInputException("Too many Rocks Base options");
	}
	auto binder = Binder::CreateBinder(context);
	ConstantBinder constants(*binder, context, "Rocks Base option");
	for (const auto &entry : options) {
		const auto &option = domain_detail::FindBasePolicyOption(entry.first);
		auto expression = entry.second->Copy();
		auto bound = constants.Bind(expression);
		const auto value = ExpressionExecutor::EvaluateScalar(context, *bound);
		if (value.IsNull() || !value.type().IsIntegral()) {
			throw InvalidInputException("Rocks Base option \"%s\" requires a non-NULL integer", entry.first);
		}
		overrides.*option.override = value.DefaultCastAs(LogicalType::UBIGINT).GetValue<uint64_t>();
	}
	return overrides;
}
} // namespace

RocksCatalog::RocksCatalog(AttachedDatabase &db, shared_ptr<StorageDomain> domain, string path,
                           std::unique_ptr<BaseMaintenanceRegistration> maintenance)
    : Catalog(db), domain(std::move(domain)), write_queue(make_uniq<RocksWriteQueue>()), path(std::move(path)),
      maintenance(std::move(maintenance)) {
}
RocksWriteQueue &RocksCatalog::WriteQueue() {
	return *write_queue;
}
RocksCatalog::~RocksCatalog() = default;
void RocksCatalog::Initialize(bool) {
	auto snapshot = domain->CaptureSnapshot();
	if (snapshot->CatalogName(0, Identifier::DefaultSchema())) {
		return;
	}
	if (snapshot->Descriptor().commit_version != 0) {
		throw IOException("Rocks catalog default schema is missing");
	}
	if (domain->Options().read_only) {
		throw IOException("Read-only Rocks catalog default schema is missing");
	}
	auto transaction = domain->Begin();
	transaction->BeginStatement();
	const auto object = transaction->AllocateObjectId();
	CreateSchemaInfo info;
	info.SetQualifiedName(QualifiedName(GetName(), Identifier::DefaultSchema(), Identifier()));
	info.internal = true;
	StoreInfo(*transaction, BufferManager::GetBufferManager(db), domain->Options().max_metadata_bytes, object, info);
	transaction->SetCatalogName(0, Identifier::DefaultSchema(), object);
	transaction->FinishStatement();
	auto prepared = transaction->PrepareCommit();
	const auto outcome = transaction->Commit(*prepared);
	if (outcome.state != CommitState::COMMITTED) {
		throw IOException("Rocks catalog initialization did not commit; transaction %llu", outcome.transaction_id);
	}
}
string RocksCatalog::GetCatalogType() {
	return "rocksdb";
}
ErrorData RocksCatalog::SupportsCreateTable(BoundCreateTableInfo &info) {
	if (!info.Base().partition_keys.empty() || !info.Base().sort_keys.empty()) {
		return Catalog::SupportsCreateTable(info);
	}
	return ErrorData();
}
RocksTransaction &RocksCatalog::TransactionFor(ClientContext &context) {
	return Transaction::Get(context, *this).Cast<RocksTransaction>();
}
optional_idx RocksCatalog::GetCatalogVersion(ClientContext &context) {
	auto &storage = TransactionFor(context).Storage();
	return storage.HasCatalogChanges() ? optional_idx() : optional_idx(storage.Descriptor().schema_version);
}
namespace {
template <class ENTRY, class FACTORY>
shared_ptr<ENTRY> LoadEntry(RocksTransaction &transaction, ObjectId object, CatalogType type,
                            optional_ptr<StorageSnapshot> view, FACTORY create) {
	auto guard = transaction.LockCatalog();
	if (auto entry = transaction.CachedEntry(object)) {
		if (entry->type != type) {
			throw IOException("Rocks cached catalog entry has an incorrect type");
		}
		return shared_ptr_cast<CatalogEntry, ENTRY>(entry);
	}
	auto budget = transaction.EntryBudget();
	const auto before = budget->used;
	try {
		auto info = LoadInfo(transaction, object, view);
		if (info->type != type) {
			throw IOException("Rocks catalog object record has an incorrect type");
		}
		auto entry = create(*info, budget);
		transaction.CacheEntry(entry);
		return entry;
	} catch (...) {
		budget->used = before;
		throw;
	}
}
} // namespace
shared_ptr<RocksSchemaEntry> RocksCatalog::Schema(RocksTransaction &transaction, ObjectId object,
                                                  optional_ptr<StorageSnapshot> view) {
	return LoadEntry<RocksSchemaEntry>(transaction, object, CatalogType::SCHEMA_ENTRY, view,
	                                   [&](CreateInfo &info, shared_ptr<StorageReservation> budget) {
		                                   return make_shared_ptr<RocksSchemaEntry>(
		                                       *this, object, info.Cast<CreateSchemaInfo>(), std::move(budget));
	                                   });
}
shared_ptr<RocksTableEntry> RocksCatalog::Table(RocksTransaction &transaction,
                                                const shared_ptr<RocksSchemaEntry> &schema, ObjectId object,
                                                optional_ptr<StorageSnapshot> view) {
	auto entry = LoadEntry<RocksTableEntry>(
	    transaction, object, CatalogType::TABLE_ENTRY, view,
	    [&](CreateInfo &info, shared_ptr<StorageReservation> budget) {
		    if (info.GetQualifiedName().Schema() != schema->name) {
			    throw IOException("Rocks table record does not match its schema");
		    }
		    const auto physical = view ? view->Table(object) : transaction.Storage().Table(object);
		    const auto before = budget->used;
		    const auto expected = Definition(info.Cast<CreateTableInfo>(), *budget);
		    const auto &actual = physical.definition;
		    if (expected.columns.size() != actual.columns.size() ||
		        expected.primary_key_column != actual.primary_key_column) {
			    throw IOException("Rocks table definition does not match physical storage");
		    }
		    for (idx_t i = 0; i < expected.columns.size(); ++i) {
			    const auto &column = expected.columns[i];
			    const auto &stored = actual.columns[i];
			    if (column.column_id != stored.column_id || column.type != stored.type ||
			        column.nullable != stored.nullable) {
				    throw IOException("Rocks table definition does not match physical storage");
			    }
		    }
		    budget->used = before;
		    return make_shared_ptr<RocksTableEntry>(*this, schema, object, info.Cast<CreateTableInfo>(),
		                                            std::move(budget), actual.base_storage);
	    });
	if (entry->ParentSchema().oid != schema->oid) {
		throw IOException("Rocks table entry belongs to a different schema");
	}
	return entry;
}
optional_ptr<SchemaCatalogEntry> RocksCatalog::LookupSchema(CatalogTransaction transaction,
                                                            const EntryLookupInfo &lookup,
                                                            OnEntryNotFound if_not_found) {
	if (lookup.GetAtClause()) {
		Unsupported("time travel");
	}
	auto &native = NativeTransaction(transaction);
	auto view = native.ReadView(transaction.GetContext());
	auto object = view->CatalogName(0, lookup.GetEntryIdentifier());
	if (!object) {
		if (if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
			throw CatalogException::MissingEntry(lookup, "");
		}
		return nullptr;
	}
	return Schema(native, *object, view.get()).get();
}
optional_ptr<CatalogEntry> RocksCatalog::CreateSchema(CatalogTransaction transaction, CreateSchemaInfo &info) {
	if (info.IsNested() || !info.options.empty()) {
		Unsupported("nested schemas or schema options");
	}
	auto &native = NativeTransaction(transaction);
	auto permit = native.AcquireWrite(transaction.GetContext());
	if (auto object = native.Storage().CatalogName(0, info.SchemaName())) {
		if (!info.ShouldReplaceOnConflict()) {
			return Schema(native, *object).get();
		}
		Unsupported("CREATE OR REPLACE SCHEMA");
	}
	native.SetReadWrite();
	auto &storage = native.Storage();
	storage.BeginStatement();
	try {
		const auto object = storage.AllocateObjectId();
		StoreInfo(storage, BufferManager::GetBufferManager(db), domain->Options().max_metadata_bytes, object, info);
		storage.SetCatalogName(0, info.SchemaName(), object);
		storage.FinishStatement();
		native.RefreshReadView(transaction.GetContext());
		return Schema(native, object).get();
	} catch (...) {
		storage.Rollback();
		throw;
	}
}
void RocksCatalog::ScanSchemas(ClientContext &context, std::function<void(SchemaCatalogEntry &)> callback) {
	auto &native = TransactionFor(context);
	auto view = native.ReadView(context);
	for (auto object : view->CatalogObjects(0)) {
		callback(*Schema(native, object, view.get()));
	}
}
void RocksCatalog::DropSchema(ClientContext &context, DropInfo &info) {
	auto &native = TransactionFor(context);
	auto permit = native.AcquireWrite(context);
	const auto &name = info.GetQualifiedName().Name();
	auto object = native.Storage().CatalogName(0, name);
	if (!object) {
		if (info.if_not_found == OnEntryNotFound::RETURN_NULL) {
			return;
		}
		throw CatalogException("Schema %s does not exist", name);
	}
	auto schema = Schema(native, *object);
	if (schema->internal) {
		throw CatalogException("Cannot drop internal schema %s", name);
	}
	if (!native.Storage().CatalogObjects(*object).empty()) {
		throw CatalogException("Schema %s is not empty", name);
	}
	native.SetReadWrite();
	native.Storage().BeginStatement();
	try {
		native.Storage().SetCatalogName(0, name, std::nullopt);
		native.Storage().SetCatalogRecord(*object, std::nullopt);
		native.Storage().FinishStatement();
		native.RefreshReadView(context);
	} catch (...) {
		native.Storage().Rollback();
		throw;
	}
}
PhysicalOperator &RocksCatalog::PlanCreateTableAs(ClientContext &, PhysicalPlanGenerator &, LogicalCreateTable &,
                                                  PhysicalOperator &) {
	Unsupported("CTAS");
}
DatabaseSize RocksCatalog::GetDatabaseSize(ClientContext &) {
	Unsupported("database size reporting");
}
bool RocksCatalog::InMemory() {
	return false;
}
string RocksCatalog::GetDBPath() {
	return path;
}
shared_ptr<StorageDomain> RocksCatalog::Domain() const {
	return domain;
}

RocksSchemaEntry::RocksSchemaEntry(RocksCatalog &catalog, ObjectId object, CreateSchemaInfo &info,
                                   shared_ptr<StorageReservation> budget)
    : SchemaCatalogEntry(catalog, info), database_owner(catalog.GetAttached().shared_from_this()),
      budget(std::move(budget)) {
	oid = object;
}
RocksCatalog &RocksSchemaEntry::Owner() {
	return catalog.Cast<RocksCatalog>();
}
void RocksSchemaEntry::Scan(ClientContext &context, CatalogType type,
                            const std::function<void(CatalogEntry &)> &callback) {
	if (type != CatalogType::TABLE_ENTRY) {
		return;
	}
	auto &native = Owner().TransactionFor(context);
	auto view = native.ReadView(context);
	for (auto object : view->CatalogObjects(oid)) {
		callback(*Owner().Table(native, shared_from_this(), object, view.get()));
	}
}
void RocksSchemaEntry::Scan(CatalogType, const std::function<void(CatalogEntry &)> &) {
	Unsupported("context-free catalog scans");
}
optional_ptr<CatalogEntry> RocksSchemaEntry::LookupEntry(CatalogTransaction transaction,
                                                         const EntryLookupInfo &lookup) {
	if (lookup.GetCatalogType() != CatalogType::TABLE_ENTRY) {
		return nullptr;
	}
	auto &native = NativeTransaction(transaction);
	auto view = native.ReadView(transaction.GetContext());
	auto object = view->CatalogName(oid, lookup.GetEntryIdentifier());
	return object ? Owner().Table(native, shared_from_this(), *object, view.get()).get() : nullptr;
}
optional_ptr<CatalogEntry> RocksSchemaEntry::CreateTable(CatalogTransaction transaction, BoundCreateTableInfo &info) {
	auto &native = NativeTransaction(transaction);
	auto permit = native.AcquireWrite(transaction.GetContext());
	auto &base = info.Base();
	if (native.Storage().CatalogName(oid, base.GetTableName())) {
		if (base.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
			return nullptr;
		}
		throw CatalogException("Table %s already exists", base.GetTableName());
	}
	StorageReservation scratch(BufferManager::GetBufferManager(Owner().GetAttached()),
	                           Owner().Domain()->Options().max_metadata_bytes);
	const auto overrides =
	    base.options.empty() ? BaseStorageOverrides {} : BindBaseOptions(transaction.GetContext(), base.options);
	unique_ptr<CreateInfo> persisted;
	if (!base.options.empty()) {
		const auto count = base.columns.PhysicalColumnCount();
		if (count > scratch.bytes / (sizeof(StorageColumn) * 4)) {
			throw OutOfMemoryException("Rocks table options schema copy exceeds metadata budget");
		}
		scratch.Take(count * sizeof(StorageColumn) * 4);
		persisted = base.Copy();
		persisted->Cast<CreateTableInfo>().options.clear();
	}
	auto &record = persisted ? persisted->Cast<CreateTableInfo>() : base;
	auto definition = Definition(record, scratch);
	definition.base_storage = overrides;
	native.SetReadWrite();
	auto &storage = native.Storage();
	storage.BeginStatement();
	try {
		const auto object = storage.CreateTable(definition);
		StoreInfo(storage, BufferManager::GetBufferManager(Owner().GetAttached()),
		          Owner().Domain()->Options().max_metadata_bytes, object, record);
		storage.SetCatalogName(oid, base.GetTableName(), object);
		storage.FinishStatement();
		native.RefreshReadView(transaction.GetContext());
		return Owner().Table(native, shared_from_this(), object).get();
	} catch (...) {
		storage.Rollback();
		throw;
	}
}
void RocksSchemaEntry::DropEntry(ClientContext &context, DropInfo &info) {
	if (info.type != CatalogType::TABLE_ENTRY) {
		Unsupported("dropping this object type");
	}
	auto &native = Owner().TransactionFor(context);
	auto permit = native.AcquireWrite(context);
	auto &storage = native.Storage();
	const auto &name = info.GetQualifiedName().Name();
	auto object = storage.CatalogName(oid, name);
	if (!object) {
		if (info.if_not_found == OnEntryNotFound::RETURN_NULL) {
			return;
		}
		throw CatalogException("Table %s does not exist", name);
	}
	native.SetReadWrite();
	storage.BeginStatement();
	try {
		storage.DropTable(*object);
		storage.SetCatalogName(oid, name, std::nullopt);
		storage.SetCatalogRecord(*object, std::nullopt);
		storage.FinishStatement();
		native.RefreshReadView(context);
	} catch (...) {
		storage.Rollback();
		throw;
	}
}
void RocksSchemaEntry::Alter(CatalogTransaction transaction, AlterInfo &info) {
	if (info.type != AlterType::ALTER_TABLE) {
		Unsupported("ALTER");
	}
	auto &table_info = info.Cast<AlterTableInfo>();
	if (table_info.alter_table_type != AlterTableType::SET_TABLE_OPTIONS &&
	    table_info.alter_table_type != AlterTableType::RESET_TABLE_OPTIONS) {
		Unsupported("ALTER");
	}
	auto &context = transaction.GetContext();
	auto &native = NativeTransaction(transaction);
	auto permit = native.AcquireWrite(context);
	auto &storage = native.Storage();
	const auto &name = info.GetQualifiedName().Name();
	const auto object = storage.CatalogName(oid, name);
	if (!object) {
		if (info.if_not_found == OnEntryNotFound::RETURN_NULL) {
			return;
		}
		throw CatalogException("Table %s does not exist", name);
	}
	auto overrides = storage.Table(*object).definition.base_storage;
	if (table_info.alter_table_type == AlterTableType::SET_TABLE_OPTIONS) {
		overrides = BindBaseOptions(context, table_info.Cast<SetTableOptionsInfo>().table_options, overrides);
	} else {
		for (const auto &option : table_info.Cast<ResetTableOptionsInfo>().table_options) {
			overrides.*domain_detail::FindBasePolicyOption(option.GetIdentifierName()).override = std::nullopt;
		}
	}
	native.SetReadWrite();
	storage.BeginStatement();
	try {
		storage.SetBaseStoragePolicy(*object, overrides);
		storage.FinishStatement();
		native.InvalidateEntry(*object);
		native.RefreshReadView(context);
	} catch (...) {
		storage.Rollback();
		throw;
	}
}
optional_ptr<CatalogEntry> RocksSchemaEntry::CreateIndex(CatalogTransaction, CreateIndexInfo &, TableCatalogEntry &) {
	Unsupported("CREATE INDEX");
}
optional_ptr<CatalogEntry> RocksSchemaEntry::CreateFunction(CatalogTransaction, CreateFunctionInfo &) {
	Unsupported("CREATE FUNCTION");
}
optional_ptr<CatalogEntry> RocksSchemaEntry::CreateView(CatalogTransaction, CreateViewInfo &) {
	Unsupported("CREATE VIEW");
}
optional_ptr<CatalogEntry> RocksSchemaEntry::CreateSequence(CatalogTransaction, CreateSequenceInfo &) {
	Unsupported("CREATE SEQUENCE");
}
optional_ptr<CatalogEntry> RocksSchemaEntry::CreateType(CatalogTransaction, CreateTypeInfo &) {
	Unsupported("CREATE TYPE");
}

RocksTableEntry::RocksTableEntry(RocksCatalog &catalog, shared_ptr<RocksSchemaEntry> schema, ObjectId object,
                                 CreateTableInfo &info, shared_ptr<StorageReservation> budget,
                                 const BaseStorageOverrides &base_storage)
    : TableCatalogEntry(catalog, *schema, info), schema_owner(std::move(schema)), budget(std::move(budget)),
      columns(std::move(info.columns)), base_storage(base_storage) {
	oid = object;
}
unique_ptr<CreateInfo> RocksTableEntry::GetInfo() const {
	auto result = TableCatalogEntry::GetInfo();
	auto &options = result->Cast<CreateTableInfo>().options;
	for (const auto &option : domain_detail::BASE_POLICY_OPTIONS) {
		const auto &value = base_storage.*option.override;
		if (value) {
			options.emplace(option.name, ConstantExpression::Integer(int64_t(*value)));
		}
	}
	return result;
}
const ColumnList &RocksTableEntry::GetColumns() const {
	return columns;
}
unique_ptr<BaseStatistics> RocksTableEntry::GetStatistics(ClientContext &, column_t) {
	return nullptr;
}
TableStorageInfo RocksTableEntry::GetStorageInfo(ClientContext &context) {
	const auto table = Owner().TransactionFor(context).ReadView(context)->Table(oid);
	TableStorageInfo result;
	IndexInfo primary;
	primary.is_unique = true;
	primary.is_primary = true;
	primary.is_foreign = false;
	primary.column_set.insert(table.definition.primary_key_column - 1);
	result.index_info.push_back(std::move(primary));
	return result;
}
RocksCatalog &RocksTableEntry::Owner() {
	return catalog.Cast<RocksCatalog>();
}
virtual_column_map_t RocksTableEntry::GetVirtualColumns() const {
	virtual_column_map_t result;
	result.emplace(COLUMN_IDENTIFIER_ROW_ID, TableColumn("rowid", LogicalType::BLOB));
	result.emplace(COLUMN_IDENTIFIER_EMPTY, TableColumn("__empty", LogicalType::BOOLEAN));
	return result;
}

shared_ptr<StorageExtension> CreateRocksStorageExtension() {
	auto extension = make_shared_ptr<StorageExtension>();
	extension->storage_info = make_shared_ptr<RocksStorageInfo>();
	extension->attach = [](optional_ptr<StorageExtensionInfo> storage_info, ClientContext &context,
	                       AttachedDatabase &db, const string &, AttachInfo &info,
	                       AttachOptions &options) -> unique_ptr<Catalog> {
		if (info.path.empty() || info.path == ":memory:" || !options.options.empty()) {
			Unsupported("in-memory attachment or extra ATTACH options");
		}
		auto &fs = FileSystem::GetFileSystem(*context.db);
		StorageOptions storage_options;
		storage_options.read_only = options.access_mode == AccessMode::READ_ONLY;
		auto &config = DBConfig::GetConfig(*context.db);
		storage_options.base_storage_source = [&config] { return domain_detail::ReadNodeBasePolicy(config); };
		NativeDeltaOptions native_options;
		native_options.native_resources =
		    static_cast<RocksStorageInfo &>(*storage_info).Native(BufferManager::GetBufferManager(*context.db));
		auto domain = make_shared_ptr<StorageDomain>(fs, BufferManager::GetBufferManager(*context.db), info.path, 1,
		                                             storage_options, native_options);
		auto maintenance = static_cast<RocksStorageInfo &>(*storage_info)
		                       .Maintain(*context.db, domain, native_options.native_resources);
		return make_uniq<RocksCatalog>(db, std::move(domain), info.path, std::move(maintenance));
	};
	extension->create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
	                                           Catalog &catalog) -> unique_ptr<TransactionManager> {
		return make_uniq<RocksTransactionManager>(db, catalog.Cast<RocksCatalog>().Domain());
	};
	return extension;
}

} // namespace rocks_storage
} // namespace duckdb
