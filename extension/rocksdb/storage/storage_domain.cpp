#include "duckdb/rocksdb/storage_domain.hpp"
#include "duckdb/rocksdb/native_delta_options.hpp"
#include "duckdb/common/shared_ptr_ipp.hpp"
#include "storage_domain_internal.hpp"
#include "prepared_batch.hpp"
#include "catalog_names.hpp"
#include "reclamation.hpp"

namespace duckdb {
namespace rocks_storage {

using namespace domain_detail;
struct StorageDomain::State {
	shared_ptr<DomainCore> core;
};
struct StorageSnapshot::State {
	shared_ptr<SnapshotCore> core;
	shared_ptr<Reservation> overlay_owner;
	unique_ptr<Reservation> overlay_metadata;
	unique_ptr<MetadataChanges> overlay;
};
struct StorageTransaction::State {
	shared_ptr<TransactionCore> core;
};
struct PreparedCommit::State {
	shared_ptr<TransactionCore> core;
	unique_ptr<Reservation> buffer;
	unique_ptr<Reservation> metadata;
	unique_ptr<PreparedWriteBatch> batch;
	vector<std::pair<TableId, CommitVersion>> table_fences;
	vector<RowGroupCoordinate> group_fences;
	vector<std::pair<string, uint64_t>> manifest_fences;
	const char *reason = "";
	bool consumed = false;
};
struct StorageReadBatch::State {
	unique_ptr<Reservation> metadata;
};

struct ColumnLookupResult::State {
	unique_ptr<Reservation> metadata;
};
ColumnLookupResult::ColumnLookupResult() = default;
ColumnLookupResult::~ColumnLookupResult() = default;
ColumnLookupResult::ColumnLookupResult(ColumnLookupResult &&other) noexcept
    : state(std::move(other.state)), positions(std::move(other.positions)), projection(std::move(other.projection)),
      metrics(other.metrics) {
	batch.Move(other.batch);
}
ColumnLookupResult &ColumnLookupResult::operator=(ColumnLookupResult &&other) noexcept {
	if (this != &other) {
		batch.Destroy();
		batch.Move(other.batch);
		positions = std::move(other.positions);
		projection = std::move(other.projection);
		metrics = other.metrics;
		state = std::move(other.state);
	}
	return *this;
}

StorageReadBatch::StorageReadBatch() = default;
StorageReadBatch::~StorageReadBatch() = default;
StorageReadBatch::StorageReadBatch(StorageReadBatch &&other) noexcept
    : state(std::move(other.state)), targets(std::move(other.targets)), metrics(other.metrics) {
	data.Move(other.data);
}
StorageReadBatch &StorageReadBatch::operator=(StorageReadBatch &&other) noexcept {
	if (this != &other) {
		data.Destroy();
		data.Move(other.data);
		targets = std::move(other.targets);
		metrics = other.metrics;
		state = std::move(other.state);
	}
	return *this;
}

StorageDomain::StorageDomain(FileSystem &fs, BufferManager &manager, string root, CatalogId catalog,
                             StorageOptions options)
    : StorageDomain(fs, manager, std::move(root), catalog, options, NativeDeltaOptions {}) {
}
StorageDomain::StorageDomain(FileSystem &fs, BufferManager &manager, string root, CatalogId catalog,
                             StorageOptions options, const NativeDeltaOptions &native_options)
    : state(make_shared_ptr<State>()) {
	state->core = make_shared_ptr<DomainCore>(fs, manager, std::move(root), catalog, options, native_options);
}
StorageDomain::~StorageDomain() = default;
idx_t StorageDomain::Reclaim(idx_t max_records) {
	return ReclaimFiles(state->core, max_records);
}
const StorageOptions &StorageDomain::Options() const {
	return state->core->options;
}
unique_ptr<StorageSnapshot> StorageDomain::CaptureSnapshot() {
	return make_uniq<StorageSnapshot>(*this);
}
unique_ptr<StorageTransaction> StorageDomain::Begin() {
	return make_uniq<StorageTransaction>(*this);
}
CommitOutcome StorageDomain::ResolveCommit(uint64_t id) const {
	auto &core = *state->core;
	std::lock_guard<std::mutex> guard(core.gate);
	Require(id > 0 && id != UINT64_MAX, "Invalid transaction receipt ID");
	auto value = core.Get({}, TaggedKey(KeyDomain::COMMIT_RECEIPT, core.catalog, 'R', id));
	if (value) {
		const auto version = ReadNumber(*value);
		CommitOutcome result {CommitState::COMMITTED, id, version};
		ValidateCommitOutcome(result);
		return result;
	}
	return {(!core.recovery && id <= core.opened_transaction_high) ? CommitState::REJECTED : CommitState::UNKNOWN, id,
	        0};
}
bool StorageDomain::NeedsRecovery() const {
	std::lock_guard<std::mutex> guard(state->core->gate);
	return state->core->recovery;
}
bool StorageDomain::IsFilePinned(ObjectId object) const {
	auto &core = *state->core;
	std::lock_guard<std::mutex> guard(core.pins_gate);
	const auto found = core.pins.find(object);
	return found != core.pins.end() && !found->second.expired();
}
StorageDomainMetrics StorageDomain::Metrics() const {
	auto &core = *state->core;
	std::lock_guard<std::mutex> guard(core.gate);
	return {core.db->GetLatestSequenceNumber(), core.write_attempts, core.native_resources->stats().reserved_bytes};
}
void StorageDomain::Flush() {
	auto &core = *state->core;
	std::lock_guard<std::mutex> guard(core.gate);
	Require(!core.options.read_only, "Read-only Rocks storage cannot flush");
	Require(!core.recovery, "Storage domain requires recovery");
	try {
		Check(core.db->FlushWAL(true));
		rocksdb::FlushOptions options;
		options.wait = true;
		Check(core.db->Flush(options));
	} catch (...) {
		core.recovery = true;
		throw;
	}
}

StorageSnapshot::StorageSnapshot(StorageDomain &domain) : state(make_shared_ptr<State>()) {
	state->core = make_shared_ptr<SnapshotCore>(domain.state->core);
}
StorageSnapshot::StorageSnapshot(StorageTransaction &transaction) : state(make_shared_ptr<State>()) {
	auto &core = *transaction.state->core;
	std::lock_guard<std::recursive_mutex> guard(core.operation_gate);
	core.CheckActive();
	state->core = core.snapshot;
	if (core.finished.Empty()) {
		return;
	}
	const auto limit = core.Budget();
	idx_t bytes = 512;
	auto charge = [&](idx_t amount) {
		bytes = Add(bytes, amount, limit);
	};
	for (const auto &entry : core.finished.tables) {
		charge(256 + sizeof(entry));
		if (entry.second) {
			charge(TableMetadataCost(0, entry.second->definition.columns.size(),
			                         entry.second->definition.tablets.size(), limit));
		}
	}
	charge(core.finished.row_groups.size() * (sizeof(StorageRowGroupInfo) + 256));
	for (const auto &entry : core.finished.row_groups) {
		charge(entry.second.pages.size() * sizeof(StoragePageEntry) * 2);
	}
	charge(core.finished.tablet_policies.size() * 256);
	for (const auto &entry : core.finished.catalog) {
		charge(256 + (entry.second ? entry.second->size() : 0));
	}
	for (const auto &entry : core.finished.catalog_names) {
		charge(256 + entry.first.size());
	}
	for (const auto &entry : core.finished.deltas) {
		charge(256 + entry.first.size());
	}
	for (const auto &entry : core.finished.primary) {
		charge(256 + sizeof(migration::codec::RowLocation) + entry.first.size());
	}
	for (const auto &entry : core.finished.deleted) {
		charge(256 + entry.second.size() * sizeof(shared_ptr<const string>) * 2);
	}
	for (const auto &entry : core.finished.bases) {
		charge(256);
		for (const auto &base : entry.second) {
			charge(2 * sizeof(BaseEntry) + 256 + base.reference.relative_locator.size() +
			       base.columns.size() * sizeof(uint32_t) * 2);
		}
	}
	for (const auto &entry : core.finished.compactions) {
		charge(256 + sizeof(MetadataChanges::Compaction) +
		       entry.second.group.pages.size() * sizeof(StoragePageEntry) * 6);
	}
	state->overlay_metadata = make_uniq<Reservation>(core.snapshot->domain->manager, bytes);
	state->overlay_owner = core.reservation;
	state->overlay = make_uniq<MetadataChanges>(core.finished);
}
StorageSnapshot::~StorageSnapshot() = default;
std::optional<ObjectId> StorageSnapshot::CatalogName(ObjectId parent, const Identifier &name) const {
	return LookupCatalogNameKey(
	    *state->core, state->overlay.get(), nullptr,
	    CatalogNameKey(state->core->domain->catalog, parent, name, state->core->domain->options.max_metadata_bytes));
}
vector<ObjectId> StorageSnapshot::CatalogObjects(ObjectId parent) const {
	return ListCatalogObjects(*state->core, state->overlay.get(), parent);
}
std::optional<ObjectId> StorageTransaction::CatalogName(ObjectId parent, const Identifier &name) const {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	return LookupCatalogNameKey(*core.snapshot, &core.finished, nullptr,
	                            CatalogNameKey(core.snapshot->domain->catalog, parent, name,
	                                           core.snapshot->domain->options.max_metadata_bytes));
}
vector<ObjectId> StorageTransaction::CatalogObjects(ObjectId parent) const {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	return ListCatalogObjects(*state->core->snapshot, &state->core->finished, parent);
}
ObjectId StorageTransaction::AllocateObjectId() {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	core.CheckMutation();
	try {
		core.Charge(64);
		return core.snapshot->domain->Allocate(false);
	} catch (...) {
		core.invalid = true;
		throw;
	}
}
void StorageTransaction::SetCatalogName(ObjectId parent, const Identifier &name, std::optional<ObjectId> object) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	core.CheckMutation();
	try {
		auto &domain = *core.snapshot->domain;
		const auto bytes = CatalogNameKeyBytes(parent, name, domain.options.max_metadata_bytes);
		Require(bytes <= domain.options.max_transaction_bytes / 4, "Catalog name exceeds transaction budget");
		core.Charge(Add(256, bytes * 4, domain.options.max_transaction_bytes));
		const auto key = CatalogNameKey(domain.catalog, parent, name, domain.options.max_metadata_bytes);
		if (object) {
			Require(*object > 0 && *object != UINT64_MAX && CatalogRecordExists(core, *object),
			        "Catalog name target record is missing or invalid");
			Require(parent == 0 || CatalogRecordExists(core, parent), "Catalog parent record is missing");
			const auto existing = LookupCatalogNameKey(*core.snapshot, &core.finished, &core.pending, key);
			Require(!existing || existing == object, "Duplicate catalog name");
		}
		core.pending.catalog_names.insert_or_assign(key, object);
		core.pending.schema_changed = true;
	} catch (...) {
		core.invalid = true;
		throw;
	}
}
const SnapshotDescriptor &StorageSnapshot::Descriptor() const {
	return state->core->descriptor;
}
vector<TableId> StorageSnapshot::Tables() const {
	auto result = state->core->Tables();
	if (state->overlay) {
		Reservation scratch(state->core->domain->manager, state->core->domain->options.max_metadata_bytes);
		scratch.Take(result.capacity() * sizeof(TableId));
		for (const auto &entry : state->overlay->tables) {
			auto found = std::find(result.begin(), result.end(), entry.first);
			if (!entry.second && found != result.end()) {
				result.erase(found);
			} else if (entry.second && found == result.end()) {
				scratch.Take(sizeof(TableId) * 4);
				result.push_back(entry.first);
			}
		}
		std::sort(result.begin(), result.end());
	}
	return result;
}

StorageTableInfo StorageSnapshot::Table(TableId table) const {
	if (state->overlay) {
		auto found = state->overlay->tables.find(table);
		if (found != state->overlay->tables.end()) {
			Require(found->second.has_value(), "Storage table was dropped");
			return *found->second;
		}
	}
	return state->core->Table(table);
}
StorageRowGroupInfo StorageSnapshot::RowGroup(TableId table, TabletId tablet, RowGroupId row_group) const {
	if (state->overlay) {
		Table(table);
		const auto compact = state->overlay->compactions.find({table, tablet, row_group});
		if (compact != state->overlay->compactions.end()) {
			Require(!compact->second.retired, "Storage rowgroup was retired");
			return compact->second.group;
		}
		auto found = state->overlay->row_groups.find({table, tablet, row_group});
		if (found != state->overlay->row_groups.end()) {
			return found->second;
		}
	}
	return state->core->RowGroup(table, tablet, row_group);
}
vector<RowGroupId> StorageSnapshot::RowGroups(TableId table, TabletId tablet) const {
	const auto definition = Table(table).definition;
	Require(std::find(definition.tablets.begin(), definition.tablets.end(), tablet) != definition.tablets.end(),
	        "Unknown storage tablet");
	auto &core = *state->core;
	Reservation scratch(core.domain->manager, core.domain->options.max_metadata_bytes);
	const auto bounds = NamespaceRange({KeyDomain::ROW_GROUP_INDEX, core.domain->catalog, table, tablet});
	rocksdb::Slice lower(bounds.lower), upper(bounds.upper);
	auto reads = core.Reads();
	reads.iterate_lower_bound = &lower;
	reads.iterate_upper_bound = &upper;
	std::unique_ptr<rocksdb::Iterator> iterator(core.domain->NewIterator(reads));
	std::set<RowGroupId> ids;
	for (iterator->SeekToFirst(); iterator->Valid(); iterator->Next()) {
		const auto key = iterator->key().ToStringView();
		Require(key.size() == bounds.lower.size() + 8, "Invalid rowgroup key");
		scratch.Take(128);
		ids.insert(ReadNumber(key.substr(bounds.lower.size())));
	}
	CheckRead(iterator->status());
	if (state->overlay) {
		for (const auto &entry : state->overlay->row_groups) {
			if (std::get<0>(entry.first) == table && std::get<1>(entry.first) == tablet) {
				scratch.Take(128);
				ids.insert(std::get<2>(entry.first));
			}
		}
		for (const auto &entry : state->overlay->compactions) {
			if (entry.second.retired && std::get<0>(entry.first) == table && std::get<1>(entry.first) == tablet) {
				ids.erase(std::get<2>(entry.first));
			}
		}
	}
	return vector<RowGroupId>(ids.begin(), ids.end());
}
std::optional<string> StorageSnapshot::CatalogRecord(ObjectId object) const {
	Require(object > 0 && object != UINT64_MAX, "Invalid native catalog object ID");
	if (state->overlay) {
		auto found = state->overlay->catalog.find(object);
		if (found != state->overlay->catalog.end()) {
			return found->second;
		}
	}
	return state->core->domain->Get(state->core->Reads(),
	                                TaggedKey(KeyDomain::CATALOG, state->core->domain->catalog, 'C', object));
}
vector<BaseFileRef> StorageSnapshot::BaseFiles(TableId table, TabletId tablet, RowGroupId row_group) const {
	RowGroup(table, tablet, row_group);
	vector<BaseFileRef> result;
	for (const auto &entry : state->core->Bases({table, tablet, row_group})) {
		result.push_back(entry.reference);
	}
	if (state->overlay) {
		auto found = state->overlay->bases.find({table, tablet, row_group});
		if (found != state->overlay->bases.end()) {
			for (const auto &entry : found->second) {
				result.push_back(entry.reference);
			}
		}
	}
	return result;
}
StorageReadBatch StorageSnapshot::Read(TableId table, TabletId tablet, RowGroupId row_group, idx_t first, idx_t count,
                                       std::span<const uint32_t> columns, bool targets) const {
	StorageReadBatch result;
	result.state = make_uniq<StorageReadBatch::State>();
	result.state->metadata =
	    make_uniq<Reservation>(state->core->domain->manager, state->core->domain->options.max_metadata_bytes);
	ReadData(*state->core, state->overlay.get(), Table(table), tablet, RowGroup(table, tablet, row_group), first, count,
	         columns, targets, result, *result.state->metadata);
	return result;
}
std::optional<RowTarget> StorageSnapshot::Lookup(TableId table, TabletId tablet, std::string_view key) const {
	const auto definition = Table(table).definition;
	Require(std::find(definition.tablets.begin(), definition.tablets.end(), tablet) != definition.tablets.end(),
	        "Unknown storage tablet");
	return LookupPrimary(*state->core, state->overlay.get(), nullptr, table, tablet, key);
}

ColumnLookupResult StorageSnapshot::LookupColumns(TableId table, TabletId tablet, const Vector &keys,
                                                  std::span<const uint32_t> projection,
                                                  const ReadRequestOptions &options) const {
	if (options.stop_token.stop_requested()) {
		throw InterruptException("Storage lookup cancelled");
	}
	ColumnLookupResult result;
	result.state = make_uniq<ColumnLookupResult::State>();
	result.state->metadata = make_uniq<Reservation>(state->core->domain->manager, 0);
	LookupColumnsData(*state->core, state->overlay.get(), Table(table), tablet, keys, projection, options, result,
	                  *result.state->metadata);
	return result;
}

StorageTransaction::StorageTransaction(StorageDomain &domain) : state(make_shared_ptr<State>()) {
	state->core = make_shared_ptr<TransactionCore>(domain.state->core);
}
StorageTransaction::~StorageTransaction() = default;
uint64_t StorageTransaction::TransactionId() {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	return state->core->Id();
}
void StorageTransaction::BeginStatement() {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	core.CheckActive();
	Require(!core.snapshot->domain->options.read_only, "Read-only Rocks storage cannot begin a write statement");
	Require(!core.statement, "Storage statement is already active");
	core.statement_ordinal = core.next_statement;
	core.next_statement = NextOrdinal(core.next_statement);
	core.next_piece = 0;
	core.statement = true;
}
TableId StorageTransaction::CreateTable(const StorageTableDefinition &definition) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	core.CheckMutation();
	try {
		const auto limit = core.snapshot->domain->options.max_metadata_bytes;
		Require(definition.columns.size() <= limit / 6 && definition.tablets.size() <= limit / 8,
		        "Storage schema exceeds metadata budget");
		const auto encoded_size =
		    Add(42, Add(definition.columns.size() * 6, definition.tablets.size() * 8, limit), limit);
		const auto metadata_cost =
		    TableMetadataCost(encoded_size, definition.columns.size(), definition.tablets.size(), limit);
		// Admit decoded ownership before validation sets and private schema copies allocate.
		Add(metadata_cost, 256, limit);
		core.Charge(
		    Add(metadata_cost, definition.tablets.size() * 512, core.snapshot->domain->options.max_transaction_bytes));
		ValidateDefinition(definition);
		const auto id = core.snapshot->domain->Allocate(false);
		StorageTableInfo table {id, NextVersion(core.snapshot->descriptor.schema_version), 0, definition};
		core.pending.tables.emplace(id, std::move(table));
		core.pending.schema_changed = true;
		for (auto tablet : definition.tablets) {
			core.pending.tablet_policies.emplace(
			    std::make_pair(id, tablet),
			    TabletStoragePolicy {uint32_t(core.snapshot->domain->options.rowgroup_max_rows),
			                         core.snapshot->domain->options.rowgroup_max_bytes,
			                         core.snapshot->domain->options.base.max_page_bytes,
			                         core.snapshot->domain->options.bitmap_merge_max_operands,
			                         core.snapshot->domain->options.bitmap_merge_max_bytes,
			                         core.snapshot->domain->options.delta_rows_per_range});
			core.pending.row_groups.emplace(
			    RowGroupCoordinate {id, tablet, 1},
			    StorageRowGroupInfo {1, 0, core.snapshot->domain->options.delta_rows_per_range});
		}
		return id;
	} catch (...) {
		core.invalid = true;
		throw;
	}
}
void StorageTransaction::DropTable(TableId table) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	core.CheckMutation();
	try {
		core.Table(table, true);
		core.Charge(256);
		core.pending.tables.insert_or_assign(table, std::nullopt);
		core.pending.schema_changed = true;
	} catch (...) {
		core.invalid = true;
		throw;
	}
}
void StorageTransaction::SetCatalogRecord(ObjectId object, std::optional<string> record) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	core.CheckMutation();
	try {
		Require(object > 0 && object != UINT64_MAX, "Invalid native catalog object ID");
		Require(!record || record->size() <= core.snapshot->domain->options.max_metadata_bytes,
		        "Native catalog record exceeds metadata budget");
		core.Charge(Add(record ? record->size() : 0, 256, core.snapshot->domain->options.max_transaction_bytes));
		core.pending.catalog.insert_or_assign(object, std::move(record));
		core.pending.schema_changed = true;
	} catch (...) {
		core.invalid = true;
		throw;
	}
}
void StorageTransaction::Stage(TableId table, TabletId tablet, MutationKind kind, const DataChunk &input,
                               std::span<const uint32_t> columns, std::span<const RowTarget> targets) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	try {
		StageData(core, table, tablet, kind, input, columns, targets);
	} catch (...) {
		core.invalid = true;
		throw;
	}
}
void StorageTransaction::FinishStatement() {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	core.CheckStatement();
	try {
		core.finished.Merge(core.pending);
		core.statement = false;
	} catch (...) {
		core.invalid = true;
		throw;
	}
}
void StorageTransaction::AbortStatement() {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	core.CheckStatement();
	core.pending = {};
	if (core.compaction_options && core.finished.Empty()) {
		core.compaction_options.reset();
		core.reservation.reset();
		core.logical_bytes = 0;
		core.private_base_bytes = 0;
	}
	core.statement = false;
}
bool StorageTransaction::HasWrites() const {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	return !state->core->finished.Empty() || !state->core->pending.Empty();
}
StorageWriteMetrics StorageTransaction::WriteMetrics() const {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	return state->core->write_metrics;
}
const SnapshotDescriptor &StorageTransaction::Descriptor() const {
	return state->core->snapshot->descriptor;
}
bool StorageTransaction::HasCatalogChanges() const {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	return state->core->pending.schema_changed || state->core->finished.schema_changed;
}
void StorageTransaction::SetCatalogRecordBytes(ObjectId object, std::string_view record) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	core.CheckMutation();
	try {
		Require(object > 0 && object != UINT64_MAX, "Invalid native catalog object ID");
		Require(record.size() <= core.snapshot->domain->options.max_metadata_bytes,
		        "Native catalog record exceeds metadata budget");
		core.Charge(Add(record.size(), 256, core.snapshot->domain->options.max_transaction_bytes));
		core.pending.catalog.insert_or_assign(object, string(record));
		core.pending.schema_changed = true;
	} catch (...) {
		core.invalid = true;
		throw;
	}
}
StorageTableInfo StorageTransaction::Table(TableId table) const {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	return state->core->Table(table);
}
StorageRowGroupInfo StorageTransaction::RowGroup(TableId table, TabletId tablet, RowGroupId row_group) const {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	return state->core->RowGroup(table, tablet, row_group);
}
std::optional<string> StorageTransaction::CatalogRecord(ObjectId object) const {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	auto found = core.finished.catalog.find(object);
	if (found != core.finished.catalog.end()) {
		return found->second;
	}
	Require(object > 0 && object != UINT64_MAX, "Invalid native catalog object ID");
	return core.snapshot->domain->Get(core.snapshot->Reads(),
	                                  TaggedKey(KeyDomain::CATALOG, core.snapshot->domain->catalog, 'C', object));
}
vector<BaseFileRef> StorageTransaction::BaseFiles(TableId table, TabletId tablet, RowGroupId row_group) const {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	RowGroup(table, tablet, row_group);
	vector<BaseFileRef> result;
	const RowGroupCoordinate coordinate {table, tablet, row_group};
	const auto committed = state->core->snapshot->Bases(coordinate);
	for (const auto &entry : committed) {
		result.push_back(entry.reference);
	}
	for (auto entries : {&state->core->finished.bases}) {
		const auto found = entries->find(coordinate);
		if (found != entries->end()) {
			for (const auto &entry : found->second) {
				result.push_back(entry.reference);
			}
		}
	}
	return result;
}
StorageReadBatch StorageTransaction::Read(TableId table, TabletId tablet, RowGroupId row_group, idx_t first,
                                          idx_t count, std::span<const uint32_t> columns, bool targets) const {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	Require(!state->core->invalid && !state->core->closed, "Cannot read an invalid or closed storage transaction");
	auto &snapshot = *state->core->snapshot;
	StorageReadBatch result;
	result.state = make_uniq<StorageReadBatch::State>();
	result.state->metadata =
	    make_uniq<Reservation>(snapshot.domain->manager, snapshot.domain->options.max_metadata_bytes);
	ReadData(snapshot, &state->core->finished, Table(table), tablet, RowGroup(table, tablet, row_group), first, count,
	         columns, targets, result, *result.state->metadata);
	return result;
}
std::optional<RowTarget> StorageTransaction::Lookup(TableId table, TabletId tablet, std::string_view key) const {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	Require(!state->core->invalid && !state->core->closed, "Cannot read an invalid or closed storage transaction");
	const auto definition = Table(table).definition;
	Require(std::find(definition.tablets.begin(), definition.tablets.end(), tablet) != definition.tablets.end(),
	        "Unknown storage tablet");
	return LookupPrimary(*state->core->snapshot, &state->core->finished, nullptr, table, tablet, key);
}
ColumnLookupResult StorageTransaction::LookupColumns(TableId table, TabletId tablet, const Vector &keys,
                                                     std::span<const uint32_t> projection,
                                                     const ReadRequestOptions &options) const {
	std::lock_guard<std::recursive_mutex> guard(state->core->operation_gate);
	Require(!state->core->invalid && !state->core->closed, "Cannot read an invalid or closed storage transaction");
	if (options.stop_token.stop_requested()) {
		throw InterruptException("Storage lookup cancelled");
	}
	ColumnLookupResult result;
	result.state = make_uniq<ColumnLookupResult::State>();
	result.state->metadata = make_uniq<Reservation>(state->core->snapshot->domain->manager, 0);
	LookupColumnsData(*state->core->snapshot, &state->core->finished, Table(table), tablet, keys, projection, options,
	                  result, *result.state->metadata);
	return result;
}

unique_ptr<PreparedCommit> StorageTransaction::PrepareCommit() {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	return make_uniq<PreparedCommit>(*this);
}
CompactionStats StorageTransaction::StageCompaction(TableId table, TabletId tablet, RowGroupId row_group,
                                                    const CompactionOptions &options) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	try {
		return StageCompactionData(core, table, tablet, row_group, options);
	} catch (...) {
		core.invalid = true;
		throw;
	}
}

CommitOutcome StorageTransaction::Commit(PreparedCommit &prepared) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	auto &item = *prepared.state;
	Require(item.core.get() == state->core.get() && !item.consumed && !core.closed && core.prepared,
	        "Prepared commit does not belong to this active transaction");
	auto &domain = *core.snapshot->domain;
	std::lock_guard<std::mutex> guard(domain.gate);
	Require(!domain.recovery, "Storage domain requires recovery");
	const auto reject = [&](const char *reason) {
		item.reason = reason;
		item.consumed = true;
		core.closed = true;
		return CommitOutcome {CommitState::REJECTED, core.id, 0};
	};
	if (core.compaction_options && core.compaction_options->stop_token.stop_requested()) {
		return reject("maintenance cancelled before publication");
	}
	const auto current = DecodeSnapshot(domain.GetRequired({}, Key(KeyDomain::CATALOG, domain.catalog)));
	if (current.schema_version != core.snapshot->descriptor.schema_version) {
		return reject("catalog schema changed");
	}
	for (const auto &coordinate : item.group_fences) {
		if (!domain.Get({}, RowGroupKey(domain.catalog, std::get<0>(coordinate), std::get<1>(coordinate),
		                                std::get<2>(coordinate)))) {
			return reject("rowgroup was retired");
		}
	}
	for (const auto &entry : item.table_fences) {
		const auto latest = domain.Get({}, Key(KeyDomain::TABLE_METADATA, domain.catalog, entry.first));
		if (!latest || DecodeTable(*latest).write_version != entry.second) {
			return reject("table write version changed");
		}
	}
	for (const auto &entry : item.manifest_fences) {
		const auto latest = domain.Get({}, entry.first);
		if ((latest ? ReadNumber(*latest) : 0) != entry.second) {
			return reject("row_group manifest changed");
		}
	}
	const auto version = NextVersion(current.commit_version);
	auto descriptor = current;
	descriptor.commit_version = version;
	descriptor.manifest_version = NextVersion(current.manifest_version);
	if (core.finished.schema_changed) {
		descriptor.schema_version = NextVersion(current.schema_version);
	}
	auto unknown = [&]() {
		item.reason = "native WAL commit outcome is unknown";
		return CommitOutcome {CommitState::UNKNOWN, core.id, 0};
	};
	try {
		const auto status = domain.Write(*item.batch, [&] {
			item.batch->PublishVersions(descriptor);
			item.consumed = true;
			core.closed = true;
			for (auto &entry : core.finished.bases) {
				if (core.IsDropped(std::get<0>(entry.first))) {
					continue;
				}
				for (auto &base : entry.second) {
					base.prepared->Retain();
				}
			}
		});
		if (!status.ok()) {
			return unknown();
		}
	} catch (...) {
		if (domain.recovery) {
			return unknown();
		}
		throw;
	}
	return {CommitState::COMMITTED, core.id, version};
}
void StorageTransaction::FinishRead() {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	core.CheckActive();
	Require(!core.statement && !HasWrites(), "Read-only completion cannot discard writes or an active statement");
	core.closed = true;
}
void StorageTransaction::Rollback() noexcept {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	core.pending = {};
	core.finished = {};
	core.reservation.reset();
	core.closed = true;
}

PreparedCommit::PreparedCommit(StorageTransaction &transaction) : state(make_uniq<State>()) {
	auto &core = *transaction.state->core;
	std::lock_guard<std::recursive_mutex> operation_guard(core.operation_gate);
	core.CheckActive();
	Require(!core.statement && transaction.HasWrites(), "Preparing commit requires finished write statements");

	core.Id();
	state->core = transaction.state->core;
	try {
		auto &domain = *core.snapshot->domain;
		const auto stamps = PublicationStampCount(core);
		const auto limit = domain.options.max_metadata_bytes;
		const auto table_width = sizeof(decltype(state->table_fences)::value_type) * 2;
		const auto group_width = sizeof(decltype(state->group_fences)::value_type) * 2;
		const auto maintenance_count = core.finished.compactions.size();
		const auto manifest_count = core.finished.bases.size();
		const auto manifest_width = sizeof(decltype(state->manifest_fences)::value_type) * 2 + 128;
		Require(core.finished.tables.size() <= limit / table_width &&
		            core.finished.row_groups.size() <= limit / group_width && manifest_count <= limit / manifest_width,
		        "Prepared conflict fences exceed metadata budget");
		const auto fence_bytes =
		    Add(Add((core.finished.tables.size() + maintenance_count) * table_width,
		            core.finished.row_groups.size() * group_width, limit),
		        Add(manifest_count * manifest_width, maintenance_count * group_width, limit), limit);
		const auto metadata_bytes =
		    Add(Add(128, stamps * sizeof(PreparedWriteBatch::Stamp) * 2, limit), fence_bytes, limit);
		state->buffer = make_uniq<Reservation>(domain.manager, 0);
		state->metadata = make_uniq<Reservation>(domain.manager, metadata_bytes);
		state->metadata->Take(fence_bytes);
		state->table_fences.reserve(core.finished.tables.size() + maintenance_count);
		state->group_fences.reserve(core.finished.row_groups.size() + maintenance_count);
		state->manifest_fences.reserve(manifest_count);
		for (const auto &entry : core.finished.compactions) {
			state->group_fences.push_back(entry.first);
			const auto table_id = std::get<0>(entry.first);
			state->table_fences.emplace_back(table_id, core.snapshot->Table(table_id).write_version);
		}
		for (const auto &entry : core.finished.bases) {
			if (core.IsDropped(std::get<0>(entry.first))) {
				continue;
			}
			const auto key = ManifestGenerationKey(domain.catalog, std::get<0>(entry.first), std::get<1>(entry.first),
			                                       std::get<2>(entry.first));
			const auto value = domain.Get(core.snapshot->Reads(), key);
			state->manifest_fences.emplace_back(key, value ? ReadNumber(*value) : 0);
		}
		{
			std::lock_guard<std::recursive_mutex> guard(core.snapshot->metadata_gate);
			for (const auto &entry : core.finished.tables) {
				const auto original = core.snapshot->tables.find(entry.first);
				if (original != core.snapshot->tables.end()) {
					state->table_fences.emplace_back(entry.first, original->second.write_version);
				}
			}
			for (const auto &entry : core.finished.row_groups) {
				const auto original = core.snapshot->row_groups.find(entry.first);
				if (original != core.snapshot->row_groups.end()) {
					state->group_fences.push_back(entry.first);
				}
			}
		}

		state->batch = make_uniq<PreparedWriteBatch>(*state->buffer, *state->metadata, stamps, core.BatchLimit());
		BuildPreparedBatch(core, *state->batch);
		if (core.compaction_options) {
			Add(core.private_base_bytes, state->batch->GetDataSize(), core.BatchLimit());
		}
		core.prepared = true;
	} catch (...) {
		core.invalid = true;
		throw;
	}
}
PreparedCommit::~PreparedCommit() = default;
uint64_t PreparedCommit::TransactionId() const {
	return state->core->id;
}
const char *PreparedCommit::RejectionReason() const {
	return state->reason;
}
PreparedCommitMetrics PreparedCommit::Metrics() const {
	return state->batch->Metrics();
}

} // namespace rocks_storage
} // namespace duckdb
