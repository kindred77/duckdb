#include "duckdb/rocksdb/storage_domain.hpp"
#include "duckdb/rocksdb/native_delta_options.hpp"
#include "duckdb/common/shared_ptr_ipp.hpp"
#include "storage_domain_internal.hpp"

namespace duckdb {
namespace rocks_storage {

using namespace domain_detail;
struct StorageDomain::State {
	shared_ptr<DomainCore> core;
};
struct StorageSnapshot::State {
	shared_ptr<SnapshotCore> core;
};
struct StorageTransaction::State {
	shared_ptr<TransactionCore> core;
};
struct PreparedCommit::State {
	shared_ptr<TransactionCore> core;
	const char *reason = "";
	bool consumed = false;
};
struct StorageReadBatch::State {
	unique_ptr<Reservation> metadata;
};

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
	std::lock_guard<std::mutex> guard(core.gate);
	const auto found = core.pins.find(object);
	return found != core.pins.end() && !found->second.expired();
}
StorageDomainMetrics StorageDomain::Metrics() const {
	auto &core = *state->core;
	std::lock_guard<std::mutex> guard(core.gate);
	return {core.db->GetLatestSequenceNumber(), core.write_attempts, core.native_reservation->bytes};
}
void StorageDomain::Flush() {
	auto &core = *state->core;
	std::lock_guard<std::mutex> guard(core.gate);
	Require(!core.recovery, "Storage domain requires recovery");
	Check(core.db->FlushWAL(true));
	rocksdb::FlushOptions options;
	options.wait = true;
	Check(core.db->Flush(options));
}

StorageSnapshot::StorageSnapshot(StorageDomain &domain) : state(make_shared_ptr<State>()) {
	state->core = make_shared_ptr<SnapshotCore>(domain.state->core);
}
StorageSnapshot::~StorageSnapshot() = default;
const SnapshotDescriptor &StorageSnapshot::Descriptor() const {
	return state->core->descriptor;
}
vector<TableId> StorageSnapshot::Tables() const {
	vector<TableId> result;
	for (const auto &entry : state->core->tables) {
		result.push_back(entry.first);
	}
	return result;
}
StorageTableInfo StorageSnapshot::Table(TableId table) const {
	return state->core->Table(table);
}
StorageRowsetInfo StorageSnapshot::Rowset(TableId table, TabletId tablet, RowsetId rowset) const {
	return state->core->Rowset(table, tablet, rowset);
}
std::optional<string> StorageSnapshot::CatalogRecord(ObjectId object) const {
	Require(object > 0 && object != UINT64_MAX, "Invalid native catalog object ID");
	return state->core->domain->Get(state->core->Reads(),
	                                TaggedKey(KeyDomain::CATALOG, state->core->domain->catalog, 'C', object));
}
vector<BaseFileRef> StorageSnapshot::BaseFiles(TableId table, TabletId tablet, RowsetId rowset) const {
	Rowset(table, tablet, rowset);
	vector<BaseFileRef> result;
	const auto found = state->core->bases.find({table, tablet, rowset});
	if (found != state->core->bases.end()) {
		for (const auto &entry : found->second) {
			result.push_back(entry.reference);
		}
	}
	return result;
}
StorageReadBatch StorageSnapshot::Read(TableId table, TabletId tablet, RowsetId rowset, idx_t first, idx_t count,
                                       std::span<const uint32_t> columns, bool targets) const {
	StorageReadBatch result;
	result.state = make_uniq<StorageReadBatch::State>();
	result.state->metadata =
	    make_uniq<Reservation>(state->core->domain->manager, state->core->domain->options.max_metadata_bytes);
	ReadData(*state->core, nullptr, Table(table), tablet, Rowset(table, tablet, rowset), first, count, columns, targets,
	         result, *result.state->metadata);
	return result;
}
std::optional<RowTarget> StorageSnapshot::Lookup(TableId table, TabletId tablet, std::string_view key) const {
	Rowset(table, tablet, 1);
	return LookupPrimary(*state->core, nullptr, nullptr, table, tablet, key);
}

StorageTransaction::StorageTransaction(StorageDomain &domain) : state(make_shared_ptr<State>()) {
	state->core = make_shared_ptr<TransactionCore>(domain.state->core);
}
StorageTransaction::~StorageTransaction() = default;
uint64_t StorageTransaction::TransactionId() {
	return state->core->Id();
}
void StorageTransaction::BeginStatement() {
	auto &core = *state->core;
	core.CheckActive();
	Require(!core.statement, "Storage statement is already active");
	core.statement_ordinal = core.next_statement;
	core.next_statement = NextOrdinal(core.next_statement);
	core.next_piece = 0;
	core.next_operation = 0;
	core.statement = true;
}
TableId StorageTransaction::CreateTable(const StorageTableDefinition &definition) {
	auto &core = *state->core;
	core.CheckStatement();
	try {
		ValidateDefinition(definition);
		const auto id = core.snapshot->domain->Allocate(false);
		StorageTableInfo table {id, NextVersion(core.snapshot->descriptor.schema_version), 0, definition};
		core.Charge(Add(EncodeTable(table).size(), 512 + definition.tablets.size() * 256,
		                core.snapshot->domain->options.max_transaction_bytes));
		core.pending.tables.emplace(id, std::move(table));
		core.pending.schema_changed = true;
		for (auto tablet : definition.tablets) {
			core.pending.rowsets.emplace(
			    RowsetCoordinate {id, tablet, 1},
			    StorageRowsetInfo {1, 1, 0, core.snapshot->domain->options.delta_rows_per_range});
		}
		return id;
	} catch (...) {
		core.invalid = true;
		throw;
	}
}
void StorageTransaction::DropTable(TableId table) {
	auto &core = *state->core;
	core.CheckStatement();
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
	auto &core = *state->core;
	core.CheckStatement();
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
void StorageTransaction::ReconfigureEmptyRowset(TableId table, TabletId tablet, RowsetId rowset,
                                                uint32_t rows_per_range) {
	auto &core = *state->core;
	core.CheckStatement();
	try {
		auto info = core.Rowset(table, tablet, rowset, true);
		Require(info.row_count == 0 && rows_per_range > 0, "Only an empty rowset can change its range layout");
		info.layout_epoch = NextVersion(info.layout_epoch);
		info.delta_rows_per_range = rows_per_range;
		core.Charge(512);
		core.pending.rowsets.insert_or_assign({table, tablet, rowset}, info);
		core.pending.tables.insert_or_assign(table, core.Table(table, true));
	} catch (...) {
		core.invalid = true;
		throw;
	}
}
void StorageTransaction::Stage(TableId table, TabletId tablet, MutationKind kind, const DataChunk &input,
                               std::span<const uint32_t> columns, std::span<const RowTarget> targets,
                               InsertStorage storage) {
	auto &core = *state->core;
	try {
		StageData(core, table, tablet, kind, input, columns, targets, storage);
	} catch (...) {
		core.invalid = true;
		throw;
	}
}
void StorageTransaction::FinishStatement() {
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
	auto &core = *state->core;
	core.CheckStatement();
	core.pending = {};
	core.statement = false;
}
bool StorageTransaction::HasWrites() const {
	return !state->core->finished.Empty() || !state->core->pending.Empty();
}
StorageTableInfo StorageTransaction::Table(TableId table) const {
	return state->core->Table(table);
}
StorageRowsetInfo StorageTransaction::Rowset(TableId table, TabletId tablet, RowsetId rowset) const {
	return state->core->Rowset(table, tablet, rowset);
}
std::optional<string> StorageTransaction::CatalogRecord(ObjectId object) const {
	auto &core = *state->core;
	auto found = core.finished.catalog.find(object);
	if (found != core.finished.catalog.end()) {
		return found->second;
	}
	Require(object > 0 && object != UINT64_MAX, "Invalid native catalog object ID");
	return core.snapshot->domain->Get(core.snapshot->Reads(),
	                                  TaggedKey(KeyDomain::CATALOG, core.snapshot->domain->catalog, 'C', object));
}
vector<BaseFileRef> StorageTransaction::BaseFiles(TableId table, TabletId tablet, RowsetId rowset) const {
	Rowset(table, tablet, rowset);
	vector<BaseFileRef> result;
	const RowsetCoordinate coordinate {table, tablet, rowset};
	for (auto entries : {&state->core->snapshot->bases, &state->core->finished.bases}) {
		const auto found = entries->find(coordinate);
		if (found != entries->end()) {
			for (const auto &entry : found->second) {
				result.push_back(entry.reference);
			}
		}
	}
	return result;
}
StorageReadBatch StorageTransaction::Read(TableId table, TabletId tablet, RowsetId rowset, idx_t first, idx_t count,
                                          std::span<const uint32_t> columns, bool targets) const {
	Require(!state->core->invalid && !state->core->closed, "Cannot read an invalid or closed storage transaction");
	auto &snapshot = *state->core->snapshot;
	StorageReadBatch result;
	result.state = make_uniq<StorageReadBatch::State>();
	result.state->metadata =
	    make_uniq<Reservation>(snapshot.domain->manager, snapshot.domain->options.max_metadata_bytes);
	ReadData(snapshot, &state->core->finished, Table(table), tablet, Rowset(table, tablet, rowset), first, count,
	         columns, targets, result, *result.state->metadata);
	return result;
}
std::optional<RowTarget> StorageTransaction::Lookup(TableId table, TabletId tablet, std::string_view key) const {
	Require(!state->core->invalid && !state->core->closed, "Cannot read an invalid or closed storage transaction");
	Rowset(table, tablet, 1);
	return LookupPrimary(*state->core->snapshot, &state->core->finished, nullptr, table, tablet, key);
}
unique_ptr<PreparedCommit> StorageTransaction::PrepareCommit() {
	return make_uniq<PreparedCommit>(*this);
}
CommitOutcome StorageTransaction::Commit(PreparedCommit &prepared) {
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
	const auto current = DecodeSnapshot(domain.GetRequired({}, Key(KeyDomain::CATALOG, domain.catalog)));
	if (current.schema_version != core.snapshot->descriptor.schema_version) {
		return reject("catalog schema changed");
	}
	for (const auto &entry : core.finished.rowsets) {
		const auto original = core.snapshot->rowsets.find(entry.first);
		if (original != core.snapshot->rowsets.end()) {
			const auto latest =
			    DecodeRowset(domain.GetRequired({}, RowsetKey(domain.catalog, std::get<0>(entry.first),
			                                                  std::get<1>(entry.first), std::get<2>(entry.first))));
			if (latest.layout_epoch != original->second.layout_epoch) {
				return reject("rowset layout changed");
			}
		}
	}
	for (const auto &entry : core.finished.tables) {
		const auto original = core.snapshot->tables.find(entry.first);
		if (original != core.snapshot->tables.end()) {
			const auto latest = domain.Get({}, Key(KeyDomain::TABLE_METADATA, domain.catalog, entry.first));
			if (!latest || DecodeTable(*latest).write_version != original->second.write_version) {
				return reject("table write version changed");
			}
		}
	}
	const auto version = NextVersion(current.commit_version);
	auto descriptor = current;
	descriptor.commit_version = version;
	descriptor.manifest_version = NextVersion(current.manifest_version);
	if (core.finished.schema_changed) {
		descriptor.schema_version = NextVersion(current.schema_version);
	}
	rocksdb::WriteBatch batch;
	for (const auto &entry : core.finished.tables) {
		const auto key = Key(KeyDomain::TABLE_METADATA, domain.catalog, entry.first);
		if (entry.second) {
			auto table = *entry.second;
			if (core.finished.schema_changed) {
				table.schema_version = descriptor.schema_version;
			}
			table.write_version = version;
			Check(batch.Put(key, EncodeTable(table)));
		} else {
			Check(batch.Delete(key));
		}
	}
	for (const auto &entry : core.finished.rowsets) {
		Check(batch.Put(
		    RowsetKey(domain.catalog, std::get<0>(entry.first), std::get<1>(entry.first), std::get<2>(entry.first)),
		    EncodeRowset(entry.second)));
	}
	for (const auto &entry : core.finished.catalog) {
		const auto key = TaggedKey(KeyDomain::CATALOG, domain.catalog, 'C', entry.first);
		if (entry.second) {
			Check(batch.Put(key, *entry.second));
		} else {
			Check(batch.Delete(key));
		}
	}
	for (const auto &entry : core.finished.deltas) {
		auto key = entry.second->key;
		key.commit_version = version;
		const auto bytes = entry.second->record.View();
		Check(batch.Put(EncodeDeltaKey(key), rocksdb::Slice(bytes.data(), bytes.size())));
	}
	for (const auto &entry : core.finished.primary) {
		if (entry.second) {
			Check(batch.Put(entry.first, EncodePrimaryTarget(*entry.second)));
		} else {
			Check(batch.Delete(entry.first));
		}
	}
	for (const auto &entry : core.finished.bases) {
		vector<BaseEntry> bases;
		const auto previous = core.snapshot->bases.find(entry.first);
		if (previous != core.snapshot->bases.end()) {
			bases = previous->second;
		}
		for (auto base : entry.second) {
			base.commit_version = version;
			bases.push_back(std::move(base));
		}
		const auto bytes = EncodeManifest(bases);
		Require(bytes.size() <= domain.options.max_metadata_bytes, "Base manifest exceeds metadata budget");
		Check(batch.Put(
		    ManifestKey(domain.catalog, std::get<0>(entry.first), std::get<1>(entry.first), std::get<2>(entry.first)),
		    bytes));
	}
	Check(batch.Put(Key(KeyDomain::CATALOG, domain.catalog), EncodeSnapshot(descriptor)));
	Check(batch.Put(TaggedKey(KeyDomain::COMMIT_RECEIPT, domain.catalog, 'R', core.id), Number(version)));
	Require(batch.GetDataSize() <= domain.options.max_transaction_bytes,
	        "Serialized commit exceeds transaction budget");
	item.consumed = true;
	core.closed = true;
	for (auto &entry : core.finished.bases) {
		for (auto &base : entry.second) {
			base.prepared->Retain();
		}
	}
	const auto status = domain.Write(batch);
	if (!status.ok()) {
		domain.recovery = true;
		item.reason = "native WAL commit outcome is unknown";
		return {CommitState::UNKNOWN, core.id, 0};
	}
	return {CommitState::COMMITTED, core.id, version};
}
void StorageTransaction::FinishRead() {
	auto &core = *state->core;
	core.CheckActive();
	Require(!core.statement && !HasWrites(), "Read-only completion cannot discard writes or an active statement");
	core.closed = true;
}
void StorageTransaction::Rollback() noexcept {
	auto &core = *state->core;
	core.pending = {};
	core.finished = {};
	core.reservation.reset();
	core.closed = true;
}

PreparedCommit::PreparedCommit(StorageTransaction &transaction) : state(make_uniq<State>()) {
	auto &core = *transaction.state->core;
	core.CheckActive();
	Require(!core.statement && transaction.HasWrites(), "Preparing commit requires finished write statements");
	core.Id();
	state->core = transaction.state->core;
	core.prepared = true;
}
PreparedCommit::~PreparedCommit() = default;
uint64_t PreparedCommit::TransactionId() const {
	return state->core->id;
}
const char *PreparedCommit::RejectionReason() const {
	return state->reason;
}

} // namespace rocks_storage
} // namespace duckdb
