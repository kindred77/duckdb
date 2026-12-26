#include "duckdb/rocksdb/storage_domain.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/rocksdb/native_delta_options.hpp"
#include "duckdb/common/shared_ptr_ipp.hpp"
#include "storage_domain_internal.hpp"
#include "prepared_batch.hpp"
#include "catalog_names.hpp"
#include "reclamation.hpp"
#include "host_native_resources.hpp"
#include "workspace_limit.h"
#include "column_statistics.hpp"
#include "duckdb/rocksdb/base_codec.hpp"
#include "duckdb/rocksdb/row_target_codec.hpp"
#include "duckdb/common/types/vector_buffer.hpp"
#include "duckdb/common/vector_operations/null_selection.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "utf8proc_wrapper.hpp"
#include <array>
#include <random>
#include <exception>
#include <chrono>
#include <type_traits>
#include <iterator>

namespace duckdb {
namespace rocks_storage {

using namespace domain_detail;
BaseStoragePolicy ResolveBaseStoragePolicy(const BaseStoragePolicy &defaults, const BaseStorageOverrides &overrides) {
	ValidateBaseStorageOverrides(overrides);
	auto result = defaults;
	const auto fields = BasePolicyFields(overrides);
	const auto targets = BasePolicyFields(result);
	for (idx_t index = 0; index < fields.size(); ++index) {
		if (*fields[index]) {
			*targets[index] = **fields[index];
		}
		Require(*targets[index] <= uint64_t(INT64_MAX) && (index == 9 || *targets[index] > 0),
		        "Invalid Base storage policy value");
	}
	Require(result.fragmentation_percent <= 100 && result.l0_max_bytes >= 112 && result.l1_max_bytes >= 112 &&
	            result.l0_target_bytes <= result.l0_max_bytes && result.l1_target_bytes <= result.l1_max_bytes &&
	            result.l0_target_bytes <= result.l1_target_bytes && result.l0_max_bytes <= result.l1_max_bytes,
	        "Inconsistent Base file size policy");
	return result;
}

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
	struct TableFence {
		TableId table;
		CommitVersion version;
		bool exclusive;
	};
	vector<TableFence> table_fences;
	vector<RowGroupCoordinate> group_fences;
	vector<std::pair<string, uint64_t>> manifest_fences;
	const char *reason = "";
	bool consumed = false;
};
namespace {
// Caller holds the existing logical publication gate through lookup and confirmation.
std::optional<CommitOutcome> ConfirmOperation(DomainCore &domain, const OperationRequest &request) {
	const auto receipt = domain.FindReceipt(request.operation_id);
	if (!receipt) {
		return std::nullopt;
	}
	if (receipt->request_digest != request.request_digest) {
		throw TransactionException("Operation ID is bound to a different request");
	}
	Reservation buffer(domain.manager, 0), metadata(domain.manager, 1024);
	PreparedWriteBatch confirmation(buffer, metadata, 0, domain.options.max_metadata_bytes);
	confirmation.PutRecord(OperationReceiptKey(domain.catalog, request.operation_id), EncodeOperationReceipt(*receipt));
	confirmation.Freeze();
	bool submitted = false;
	try {
		const auto status = domain.Write(confirmation, [&] { submitted = true; });
		if (status.ok()) {
			return receipt->outcome;
		}
	} catch (...) {
		if (!submitted) {
			throw;
		}
	}
	return CommitOutcome {CommitState::UNKNOWN, receipt->outcome.transaction_id, 0};
}
} // namespace

struct StorageReadBatch::DeferredTargets {
	DeferredTargets(RowIdentity identity, RowLocation location, Vector primary, vector<uint32_t> ordinals,
	                idx_t key_bytes)
	    : identity(std::move(identity)), location(location), primary(std::move(primary)), ordinals(std::move(ordinals)),
	      key_bytes(key_bytes) {
	}
	RowIdentity identity;
	RowLocation location;
	Vector primary;
	vector<uint32_t> ordinals;
	idx_t key_bytes;
};

struct StorageReadBatch::State {
	unique_ptr<Reservation> metadata;
	std::shared_ptr<const void> owner;
	std::shared_ptr<State> parent;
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
    : state(std::move(other.state)), deferred_targets(std::move(other.deferred_targets)),
      targets(std::move(other.targets)), metrics(other.metrics) {
	data.Move(other.data);
}
StorageReadBatch &StorageReadBatch::operator=(StorageReadBatch &&other) noexcept {
	if (this != &other) {
		data.Destroy();
		data.Move(other.data);
		targets = std::move(other.targets);
		metrics = other.metrics;
		deferred_targets = std::move(other.deferred_targets);
		state = std::move(other.state);
	}
	return *this;
}

void StorageReadBatch::SetValidatedTargets(RowIdentity identity, RowLocation location, Vector primary,
                                           vector<uint32_t> ordinals, idx_t key_bytes) {
	Require(targets.empty() && !deferred_targets && primary.size() == ordinals.size() &&
	            (primary.GetType() == LogicalType::BIGINT || primary.GetType() == LogicalType::VARCHAR),
	        "Deferred target source differs from its validated primary values");
	deferred_targets =
	    make_uniq<DeferredTargets>(std::move(identity), location, std::move(primary), std::move(ordinals), key_bytes);
}

idx_t StorageReadBatch::TargetCount() const {
	return deferred_targets ? deferred_targets->primary.size() : targets.size();
}

idx_t StorageReadBatch::EncodedTargetSize(idx_t row) const {
	Require(row < TargetCount(), "Row target is outside its captured batch");
	if (!deferred_targets) {
		return targets[row].position_proof.empty() ? ROW_TARGET_FIXED_BYTES + targets[row].PayloadBytes()
		                                           : POSITION_TARGET_BYTES;
	}
	const auto &primary = deferred_targets->primary;
	const auto bytes = primary.GetType() == LogicalType::BIGINT ? EncodedPrimaryKeySize(int64_t(0))
	                                                            : primary.Values<string_t>()[row].GetValue().GetSize();
	return ROW_TARGET_FIXED_BYTES + bytes;
}

string StorageReadBatch::EncodeTarget(idx_t row) const {
	Require(row < TargetCount(), "Row target is outside its captured batch");
	if (!deferred_targets) {
		return EncodeRowTarget(targets[row]);
	}
	const auto &source = *deferred_targets;
	string key;
	if (source.primary.GetType() == LogicalType::BIGINT) {
		key = EncodePrimaryKey(source.primary.Values<int64_t>()[row].GetValue());
	} else {
		const auto value = source.primary.Values<string_t>()[row].GetValue();
		key = EncodePrimaryKey(std::string_view(value.GetData(), value.GetSize()));
	}
	return EncodeRowTarget({{source.identity.catalog_id, source.identity.table_id, std::move(key)},
	                        {source.location.tablet_id, source.location.row_group_id, source.ordinals[row]}});
}

void StorageReadBatch::EncodeTargetInto(idx_t row, std::span<char> destination) const {
	Require(row < TargetCount(), "Row target is outside its captured batch");
	if (!deferred_targets) {
		EncodeRowTargetInto(targets[row], destination);
		return;
	}
	const auto &source = *deferred_targets;
	const RowLocation location {source.location.tablet_id, source.location.row_group_id, source.ordinals[row]};
	if (source.primary.GetType() == LogicalType::BIGINT) {
		auto values = source.primary.Values<int64_t>();
		const auto key = EncodePrimaryKey(values[row].GetValue());
		EncodeRowTargetInto(source.identity.catalog_id, source.identity.table_id, key, location, destination);
	} else {
		auto values = source.primary.Values<string_t>();
		const auto key = values[row].GetValue();
		EncodeRowTargetInto(source.identity.catalog_id, source.identity.table_id,
		                    std::string_view(key.GetData(), key.GetSize()), location, destination);
	}
}

void StorageReadBatch::EncodeTargetsInto(BufferManager &manager, Vector &column, idx_t count,
                                         optional_ptr<const SelectionVector> selection) const {
	Require(column.GetType() == LogicalType::BLOB && column.GetVectorType() == VectorType::FLAT_VECTOR &&
	            column.GetBufferRef() && count <= TargetCount(),
	        "Row targets require a flat BLOB vector and a valid batch size");
	auto encode = [&](auto size_at, auto encode_at) {
		idx_t largest = 0;
		for (idx_t index = 0; index < count; ++index) {
			const auto slot = selection ? selection->get_index(index) : index;
			Require(slot < TargetCount() && (!selection || slot < column.size()), "Invalid selected row target");
			largest = MaxValue<idx_t>(largest, size_at(slot));
		}
		StorageReservation scratch(manager, largest * 2 + 256);
		if (selection) {
			auto writer = FlatVector::ScatterWriter<string_t>(column);
			for (idx_t index = 0; index < count; ++index) {
				const auto slot = selection->get_index(index);
				auto &encoded = writer[slot].EmptyString(size_at(slot));
				encode_at(slot, std::span<char>(encoded.GetDataWriteable(), encoded.GetSize()));
				encoded.Finalize();
				FlatVector::ValidityMutable(column).SetValid(slot);
			}
		} else {
			auto writer = FlatVector::Writer<string_t>(column, count);
			auto &validity = FlatVector::ValidityMutable(column);
			if (!validity.AllValid()) {
				validity.SetAllValid(count);
			}
			for (idx_t row = 0; row < count; ++row) {
				auto &encoded = writer.WriteEmptyString(size_at(row));
				encode_at(row, std::span<char>(encoded.GetDataWriteable(), encoded.GetSize()));
				encoded.Finalize();
			}
		}
	};
	if (!deferred_targets) {
		encode([&](idx_t row) { return EncodedTargetSize(row); },
		       [&](idx_t row, std::span<char> destination) { EncodeRowTargetInto(targets[row], destination); });
		return;
	}
	const auto &source = *deferred_targets;
	auto write = [&](idx_t row, std::string_view key, std::span<char> destination) {
		const RowLocation location {source.location.tablet_id, source.location.row_group_id, source.ordinals[row]};
		EncodeRowTargetInto(source.identity.catalog_id, source.identity.table_id, key, location, destination);
	};
	if (source.primary.GetType() == LogicalType::BIGINT) {
		auto values = source.primary.Values<int64_t>();
		const auto size = ROW_TARGET_FIXED_BYTES + EncodedPrimaryKeySize(int64_t(0));
		encode([&](idx_t) { return size; },
		       [&](idx_t row, std::span<char> destination) {
			       write(row, EncodePrimaryKey(values[row].GetValue()), destination);
		       });
	} else {
		auto values = source.primary.Values<string_t>();
		encode([&](idx_t row) { return ROW_TARGET_FIXED_BYTES + values[row].GetValue().GetSize(); },
		       [&](idx_t row, std::span<char> destination) {
			       const auto key = values[row].GetValue();
			       write(row, std::string_view(key.GetData(), key.GetSize()), destination);
		       });
	}
}

idx_t StorageReadBatch::TargetPrefixBytes(idx_t offset, idx_t &count, idx_t overhead, idx_t limit) const {
	Require(offset <= TargetCount() && count <= TargetCount() - offset, "Invalid target slice");
	auto prefix = [&](auto size_at) {
		idx_t bytes = 0, safe = 0;
		for (; safe < count; ++safe) {
			const auto payload = Add(overhead, size_at(offset + safe), limit);
			if (payload > limit - bytes) {
				break;
			}
			bytes += payload;
		}
		Require(safe > 0, "Scan target has no native metadata row capacity");
		count = safe;
		return bytes;
	};
	if (!deferred_targets) {
		return prefix([&](idx_t row) { return targets[row].PayloadBytes(); });
	}
	if (deferred_targets->primary.GetType() == LogicalType::BIGINT) {
		const auto width = Add(overhead, EncodedPrimaryKeySize(int64_t(0)), limit);
		count = MinValue<idx_t>(count, limit / width);
		Require(count > 0, "Scan target has no native metadata row capacity");
		return count * width;
	}
	auto values = deferred_targets->primary.Values<string_t>();
	return prefix([&](idx_t row) { return values[row].GetValue().GetSize(); });
}

namespace {
struct ReadOwnerHolder final : AuxiliaryDataHolder {
	explicit ReadOwnerHolder(std::shared_ptr<const void> owner) : owner(std::move(owner)) {
	}
	std::shared_ptr<const void> owner;
};
} // namespace
void StorageReadBatch::Pin(Vector &vector) const {
	if (state) {
		vector.AddAuxiliaryData(make_uniq<ReadOwnerHolder>(state));
	}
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
NativeReclaimStats StorageDomain::ReclaimNative(const NativeReclaimOptions &options) {
	return domain_detail::ReclaimNative(state->core, options);
}
const StorageOptions &StorageDomain::Options() const {
	return state->core->options;
}
bool StorageDomain::HasTable(TableId table) const {
	auto &core = *state->core;
	std::lock_guard<std::mutex> guard(core.gate);
	Require(table > 0 && table != UINT64_MAX, "Invalid storage table ID");
	Require(!core.recovery, "Storage domain requires recovery before table lookup");
	// The registered maintenance owner covers this fixed point-lookup scratch.
	rocksdb::PinnableSlice value;
	const auto status =
	    core.db->Get({}, core.db->DefaultColumnFamily(), Key(KeyDomain::TABLE_METADATA, core.catalog, table), &value);
	if (status.IsNotFound()) {
		return false;
	}
	CheckRead(status);
	Require(value.size() <= core.options.max_metadata_bytes, "Storage table metadata exceeds budget");
	return true;
}
BaseStoragePolicy StorageDomain::BaseStorageDefaults() const {
	return state->core->BaseStorageDefaults();
}
unique_ptr<StorageSnapshot> StorageDomain::CaptureSnapshot() {
	return make_uniq<StorageSnapshot>(*this);
}
unique_ptr<StorageTransaction> StorageDomain::Begin() {
	return make_uniq<StorageTransaction>(*this);
}
unique_ptr<StorageTransaction> StorageDomain::BeginMaintenance(TableId table, TabletId tablet, std::stop_token stop) {
	return unique_ptr<StorageTransaction>(new StorageTransaction(*this, table, tablet, stop));
}
CommitOutcome StorageDomain::ResolveCommit(uint64_t id) const {
	auto &core = *state->core;
	std::lock_guard<std::mutex> guard(core.gate);
	return core.ResolveCommit(id);
}
std::optional<OperationReceipt> StorageDomain::FindReceipt(std::string_view id) const {
	auto &core = *state->core;
	std::lock_guard<std::mutex> guard(core.gate);
	return core.FindReceipt(id);
}
CommitOutcome StorageDomain::ExecuteOperation(const OperationRequest &request,
                                              const std::function<void(StorageTransaction &)> &prepare,
                                              std::stop_token stop_token,
                                              const std::function<void()> &interrupt_check) {
	ValidateOperationId(request.operation_id);
	Require(bool(prepare), "Operation transaction preparation is missing");
	if (stop_token.stop_requested()) {
		throw InterruptException("Storage operation cancelled");
	}
	if (interrupt_check) {
		interrupt_check();
	}
	auto &domain = *state->core;
	Reservation request_memory(domain.manager, 1024);
	const auto owned_request = request;
	{
		std::lock_guard<std::mutex> guard(domain.gate);
		if (const auto receipt = ConfirmOperation(domain, owned_request)) {
			return *receipt;
		}
	}
	auto transaction = Begin();
	auto &core = *transaction->state->core;
	core.Charge(1024);
	core.operation_request = owned_request;
	try {
		prepare(*transaction);
		auto prepared = transaction->PrepareCommit();
		return transaction->Commit(*prepared, stop_token, interrupt_check);
	} catch (...) {
		transaction->Rollback();
		throw;
	}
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
bool StorageDomain::TakeDeltaPressure() {
	return state->core->delta_pressure.exchange(false, std::memory_order_relaxed);
}

bool StorageDomain::HasDiskWritePressure() const {
	return state->core->DiskPressure();
}
uint64_t StorageDomain::ManagedBaseFileCount(TableId table, TabletId tablet) const {
	auto &core = *state->core;
	std::lock_guard<std::mutex> guard(core.gate);
	return core.CurrentBaseFileCount(table, tablet);
}
bool StorageDomain::HasBaseFilePressure(TableId table, TabletId tablet) const {
	auto &core = *state->core;
	std::lock_guard<std::mutex> guard(core.gate);
	return core.BaseFilePressure(table, tablet);
}
bool StorageDomain::HasPendingWritePressure(TableId table, TabletId tablet) const {
	auto &core = *state->core;
	std::lock_guard<std::mutex> guard(core.gate);
	return core.pending_stalls.count({table, tablet}) != 0;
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
	charge(core.finished.tablet_heads.size() * 256);
	for (const auto &entry : core.finished.catalog) {
		charge(256 + (entry.second ? entry.second->size() : 0));
	}
	for (const auto &entry : core.finished.catalog_names) {
		charge(256 + entry.first.size());
	}
	for (const auto &entry : core.finished.synopses) {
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
			if (base.pending) {
				charge(base.pending->pages.size() * sizeof(PendingBaseRef::Page) * 2);
			}
		}
	}
	charge(core.finished.base_replacements.size() * (sizeof(RowGroupCoordinate) * 2 + 128));
	for (const auto &entry : core.finished.compactions) {
		charge(256 + sizeof(MetadataChanges::Compaction) +
		       entry.second.group.pages.size() * sizeof(StoragePageEntry) * 6);
	}
	state->overlay_metadata = make_uniq<Reservation>(core.snapshot->domain->manager, bytes);
	state->overlay_owner = core.reservation;
	state->overlay = make_uniq<MetadataChanges>(core.finished);
}
TabletMetadata StorageSnapshot::TabletHead(TableId table, TabletId tablet) const {
	const auto schema = Table(table);
	Require(std::find(schema.definition.tablets.begin(), schema.definition.tablets.end(), tablet) !=
	            schema.definition.tablets.end(),
	        "Unknown storage tablet");
	return ReadTabletHead(*state->core, state->overlay.get(), table, tablet);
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
		core.Invalidate();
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
		core.Invalidate();
		throw;
	}
}
const SnapshotDescriptor &StorageSnapshot::Descriptor() const {
	return state->core->descriptor;
}
std::optional<StorageSourceIdentity> StorageSnapshot::GetSourceIdentity() const {
	if (state->overlay) {
		return std::nullopt;
	}
	auto &core = *state->core;
	StorageSourceIdentity identity;
	CheckRead(core.domain->db->GetDbIdentity(identity.database_id));
	Require(!identity.database_id.empty() && identity.database_id.size() <= 256, "Invalid Native database identity");
	identity.descriptor = core.descriptor;
	identity.native_sequence = core.snapshot->GetSequenceNumber();
	return identity;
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
std::optional<BaseFileState> StorageSnapshot::GetBaseFileState(const BaseFileRef &reference, TabletId tablet) const {
	Require(!state->overlay, "Base file state requires a committed snapshot");
	Require(reference.catalog_id == state->core->domain->catalog && tablet > 0 && tablet != UINT64_MAX,
	        "Invalid Base file state namespace");
	ValidateBaseFileRef(reference);
	const auto value = ReadBaseReferences(*state->core, reference, tablet);
	if (!value) {
		return std::nullopt;
	}
	return BaseFileState {value->reference, value->tablet, value->count, value->level, value->commit_ms};
}
uint64_t StorageSnapshot::GetPendingBaseBytes() const {
	Require(!state->overlay, "Pending byte counters require a committed snapshot");
	const auto &core = *state->core;
	return DecodePendingBytes(core.domain->GetRequired(core.Reads(), PendingBytesKey(core.domain->catalog)));
}
uint64_t StorageSnapshot::GetPendingBaseBytes(TableId table) const {
	Require(!state->overlay, "Pending byte counters require a committed snapshot");
	Table(table);
	const auto &core = *state->core;
	return DecodePendingBytes(core.domain->GetRequired(core.Reads(), PendingBytesKey(core.domain->catalog, table)));
}
uint64_t StorageSnapshot::GetPendingBaseBytes(TableId table, TabletId tablet) const {
	Require(!state->overlay, "Pending byte counters require a committed snapshot");
	const auto definition = Table(table).definition;
	Require(std::find(definition.tablets.begin(), definition.tablets.end(), tablet) != definition.tablets.end(),
	        "Unknown pending byte counter tablet");
	const auto &core = *state->core;
	return DecodePendingBytes(
	    core.domain->GetRequired(core.Reads(), PendingBytesKey(core.domain->catalog, table, tablet)));
}
PendingBaseStats StorageSnapshot::GetPendingBaseStats(TableId table, TabletId tablet, RowGroupId row_group) const {
	Require(!state->overlay, "Pending Base statistics require a committed snapshot");
	auto &core = *state->core;
	core.RowGroup(table, tablet, row_group);
	Reservation scratch(core.domain->manager, 0);
	const auto bases = core.Bases({table, tablet, row_group}, scratch);
	PendingBaseStats result;
	result.bytes = PendingBytes(bases);
	for (const auto &entry : bases) {
		if (!entry.pending) {
			continue;
		}
		Require(entry.pending->commit_ms > 0, "Pending Base source is missing its commit time");
		++result.source_count;
		if (!result.oldest_commit_ms || entry.pending->commit_ms < result.oldest_commit_ms) {
			result.oldest_commit_ms = entry.pending->commit_ms;
		}
	}
	return result;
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
		if (!entry.pending) {
			result.push_back(entry.reference);
		}
	}
	if (state->overlay) {
		auto found = state->overlay->bases.find({table, tablet, row_group});
		if (found != state->overlay->bases.end()) {
			for (const auto &entry : found->second) {
				if (!entry.pending) {
					result.push_back(entry.reference);
				}
			}
		}
	}
	return result;
}
StorageReadBatch StorageSnapshot::Read(TableId table, TabletId tablet, RowGroupId row_group, idx_t first, idx_t count,
                                       std::span<const uint32_t> columns, bool targets) const {
	StorageReadBatch result;
	result.state = std::make_shared<StorageReadBatch::State>();
	result.state->metadata =
	    make_uniq<Reservation>(state->core->domain->manager, state->core->domain->options.max_metadata_bytes);
	ReadData(*state->core, state->overlay.get(), Table(table), tablet, RowGroup(table, tablet, row_group), first, count,
	         columns, targets, result, *result.state->metadata);
	return result;
}
std::optional<RowTarget> StorageSnapshot::Lookup(TableId table, TabletId tablet, std::string_view key) const {
	const auto definition = Table(table).definition;
	Require(definition.primary_key_column, "Primary lookup requires a primary key");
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

namespace {
using CursorCharge = std::shared_ptr<migration::storage_common::WorkspaceMemoryReservation>;
CursorCharge ReserveCursor(const std::shared_ptr<migration::WorkspaceLimit> &workspace, idx_t bytes) {
	using namespace migration::storage_common;
	WorkspaceMemoryReservationBuilder bound(workspace, false);
	auto status = bound.addBytes(bytes);
	if (!status.isOk()) {
		throw InvalidInputException("%s", status.message());
	}
	OperationContext context;
	context.workspaceWait = WorkspaceWaitPolicy::kNoWait;
	auto result = bound.reserve(context);
	if (!result.isOk()) {
		if (workspace->cancelled()) {
			throw InterruptException("Storage scan cancelled");
		}
		throw OutOfMemoryException("Storage scan workspace is occupied: %s", result.status().message());
	}
	return std::make_shared<WorkspaceMemoryReservation>(std::move(result).value());
}
void ValidateScanPredicate(const StorageTableDefinition &schema, const ColumnPredicate &predicate) {
	const auto column = std::find_if(schema.columns.begin(), schema.columns.end(), [&](const StorageColumn &column) {
		return column.column_id == predicate.column_id;
	});
	Require(column != schema.columns.end(), "Invalid scan predicate column");
	ValidateColumnPredicate(*column, predicate);
}

} // namespace

namespace {
class DiscoveryScan {
public:
	DiscoveryScan(shared_ptr<SnapshotCore> snapshot, const ReadRequestOptions &options, KeyRange range)
	    : snapshot(std::move(snapshot)), bounds(std::move(range)), stop(options.stop_token) {
		workspace = std::make_shared<migration::WorkspaceLimit>(this->snapshot->domain->read_workspace,
		                                                        options.max_workspace_bytes, stop);
		control = ReserveCursor(workspace, 65536);
		lower = bounds.lower;
		upper = bounds.upper;
		auto reads = this->snapshot->Reads();
		reads.fill_cache = false;
		reads.iterate_lower_bound = &lower;
		reads.iterate_upper_bound = &upper;
		iterator = this->snapshot->domain->NewIterator(reads);
		iterator->SeekToFirst();
		CheckRead(iterator->status());
		if (!iterator->Valid()) {
			Close();
		}
	}
	template <class T, class DECODE>
	std::optional<T> Next(DECODE decode) {
		return Advance<T>([&] {
			Require(iterator->value().size() <= 65536 / 4, "Base discovery value exceeds workspace");
			return decode(*snapshot, iterator->key().ToStringView(), iterator->value().ToStringView());
		});
	}
	template <class T, class DECODE>
	std::optional<T> NextKey(DECODE decode) {
		return Advance<T>([&] { return decode(*snapshot, iterator->key().ToStringView()); });
	}
	bool HasMore() const {
		return !done;
	}

private:
	template <class T, class DECODE>
	std::optional<T> Advance(DECODE decode) {
		if (failure) {
			std::rethrow_exception(failure);
		}
		if (done) {
			return std::nullopt;
		}
		try {
			if (stop.stop_requested()) {
				throw InterruptException("Base discovery cancelled");
			}
			auto result = decode();
			iterator->Next();
			CheckRead(iterator->status());
			if (!iterator->Valid()) {
				Close();
			}
			return result;
		} catch (...) {
			failure = std::current_exception();
			Close();
			throw;
		}
	}
	void Close() {
		iterator.reset();
		snapshot.reset();
		lower = {};
		upper = {};
		bounds = {};
		control.reset();
		workspace.reset();
		done = true;
	}
	shared_ptr<SnapshotCore> snapshot;
	KeyRange bounds;
	rocksdb::Slice lower, upper;
	std::stop_token stop;
	std::shared_ptr<migration::WorkspaceLimit> workspace;
	CursorCharge control;
	std::unique_ptr<rocksdb::Iterator> iterator;
	std::exception_ptr failure;
	bool done = false;
};
KeyRange DiscoveryRange(const string &prefix, const string &after = {}) {
	KeyRange range {prefix + after, prefix};
	++range.upper.back();
	return range;
}
void CheckDiscoveryOptions(const ReadRequestOptions &options) {
	if (options.stop_token.stop_requested()) {
		throw InterruptException("Base discovery cancelled");
	}
	Require(options.max_workspace_bytes && options.max_workspace_bytes <= uint64_t(INT64_MAX),
	        "Invalid Base discovery workspace");
}
void CheckL0Scope(TableId table, TabletId tablet) {
	Require(table > 0 && table < UINT64_MAX && tablet > 0 && tablet < UINT64_MAX, "Invalid L0 file scope");
}
} // namespace

struct BaseFileCursor::State {
	State(const StorageSnapshot &view, const ReadRequestOptions &options, ObjectId after, TableId table = 0,
	      TabletId tablet = 0, BaseFileLevel level = BaseFileLevel::L0)
	    : table(table), tablet(tablet), level(level) {
		const auto core = view.state->core;
		prefix = table ? LevelBaseFilePrefix(core->domain->catalog, table, tablet, level)
		               : BaseReferencePrefix(core->domain->catalog);
		auto range = DiscoveryRange(prefix, after ? Number(after + 1) : string());
		if (table) {
			range.upper = LevelBaseFilePrefix(core->domain->catalog, table, tablet + 1, level);
		}
		scan = make_uniq<DiscoveryScan>(core, options, std::move(range));
	}
	TableId table;
	TabletId tablet;
	BaseFileLevel level;
	string prefix;
	unique_ptr<DiscoveryScan> scan;
};
BaseFileCursor::BaseFileCursor(unique_ptr<State> state) : state(std::move(state)) {
}
BaseFileCursor::~BaseFileCursor() = default;
std::optional<BaseFileState> BaseFileCursor::Next() {
	auto &s = *state;
	return s.scan->Next<BaseFileState>([&](const SnapshotCore &core, std::string_view key, std::string_view bytes) {
		Require(key.size() == s.prefix.size() + 8 && key.substr(0, s.prefix.size()) == s.prefix,
		        "Invalid Base file discovery key");
		const auto object = ReadNumber(key.substr(s.prefix.size()));
		Require(object > 0 && object < UINT64_MAX, "Invalid Base file discovery object");
		rocksdb::PinnableSlice point;
		if (s.table) {
			Require(bytes == std::string_view("YHLI\0\1", 6), "Invalid L0 file index");
			CheckRead(core.domain->db->Get(core.Reads(), core.domain->db->DefaultColumnFamily(),
			                               BaseReferenceKey(core.domain->catalog, object), &point));
			Require(point.size() <= 65536 / 4, "Base file discovery value exceeds workspace");
			bytes = point.ToStringView();
		}
		const auto value = DecodeBaseReferences(bytes);
		Require(value.reference.catalog_id == core.domain->catalog && value.reference.object_id == object,
		        "Base file discovery identity mismatch");
		Require(!s.table || (value.reference.table_id == s.table && value.tablet == s.tablet &&
		                     value.level == s.level && value.count),
		        "L0 file index identity mismatch");
		ValidateLevelReferenceState(core, value);
		return BaseFileState {value.reference, value.tablet, value.count, value.level, value.commit_ms};
	});
}
unique_ptr<BaseFileCursor> StorageSnapshot::OpenBaseFileScan(const ReadRequestOptions &options, ObjectId after) const {
	CheckDiscoveryOptions(options);
	Require(!state->overlay && after < UINT64_MAX, "Invalid Base file discovery request");
	return unique_ptr<BaseFileCursor>(new BaseFileCursor(make_uniq<BaseFileCursor::State>(*this, options, after)));
}
BaseFileUsage StorageSnapshot::GetL0BaseFileUsage(TableId table, TabletId tablet) const {
	CheckL0Scope(table, tablet);
	Require(!state->overlay, "L0 file usage requires a committed snapshot");
	return ReadLevelBaseUsage(*state->core, table, tablet);
}
unique_ptr<BaseFileCursor> StorageSnapshot::OpenL0BaseFileScan(TableId table, TabletId tablet,
                                                               const ReadRequestOptions &options,
                                                               ObjectId after) const {
	return OpenBaseFileScan(table, tablet, BaseFileLevel::L0, options, after);
}
unique_ptr<BaseFileCursor> StorageSnapshot::OpenBaseFileScan(TableId table, TabletId tablet, BaseFileLevel level,
                                                             const ReadRequestOptions &options, ObjectId after) const {
	CheckL0Scope(table, tablet);
	CheckDiscoveryOptions(options);
	Require(!state->overlay && after < UINT64_MAX && (level == BaseFileLevel::L0 || level == BaseFileLevel::L1),
	        "Invalid scoped Base file discovery request");
	return unique_ptr<BaseFileCursor>(
	    new BaseFileCursor(make_uniq<BaseFileCursor::State>(*this, options, after, table, tablet, level)));
}

struct L0BaseCompactionCursor::State {
	State(const StorageSnapshot &view, const ReadRequestOptions &options, TableId table, TabletId tablet) {
		prefix = LevelCompactionPrefix(view.state->core->domain->catalog);
		scan = make_uniq<DiscoveryScan>(view.state->core, options,
		                                DiscoveryRange(prefix, table ? Number(table) + Number(tablet + 1) : string()));
	}
	string prefix;
	unique_ptr<DiscoveryScan> scan;
};
L0BaseCompactionCursor::L0BaseCompactionCursor(unique_ptr<State> state) : state(std::move(state)) {
}
L0BaseCompactionCursor::~L0BaseCompactionCursor() = default;
std::optional<L0BaseCompactionCandidate> L0BaseCompactionCursor::Next() {
	auto &s = *state;
	return s.scan->Next<L0BaseCompactionCandidate>(
	    [&](const SnapshotCore &core, std::string_view key, std::string_view bytes) {
		    Require(key.size() == s.prefix.size() + 16 && key.substr(0, s.prefix.size()) == s.prefix &&
		                bytes == std::string_view("YHLC\0\1", 6),
		            "Invalid L0 scope discovery record");
		    const auto table = ReadNumber(key.substr(s.prefix.size(), 8));
		    const auto tablet = ReadNumber(key.substr(s.prefix.size() + 8));
		    CheckL0Scope(table, tablet);
		    const auto usage = ReadLevelBaseUsage(core, table, tablet);
		    Require(usage.files >= 2, "L0 scope discovery is inconsistent");
		    return L0BaseCompactionCandidate {table, tablet, usage};
	    });
}
unique_ptr<L0BaseCompactionCursor> StorageSnapshot::OpenL0BaseCompactionScan(const ReadRequestOptions &options,
                                                                             TableId table, TabletId tablet) const {
	CheckDiscoveryOptions(options);
	Require(!state->overlay && ((!table && !tablet) || (table && tablet && table < UINT64_MAX && tablet < UINT64_MAX)),
	        "Invalid L0 scope discovery continuation");
	return unique_ptr<L0BaseCompactionCursor>(
	    new L0BaseCompactionCursor(make_uniq<L0BaseCompactionCursor::State>(*this, options, table, tablet)));
}
struct RowGroupCompactionCursor::State {
	State(const StorageSnapshot &view, const ReadRequestOptions &options,
	      const std::optional<RowGroupCompactionCandidate> &after) {
		const auto core = view.state->core;
		auto range = CatalogDomainRange(KeyDomain::ROW_GROUP_INDEX, core->domain->catalog);
		if (after) {
			range.lower =
			    RowGroupKey(core->domain->catalog, after->table_id, after->tablet_id, after->row_group_id + 1);
		}
		scan = make_uniq<DiscoveryScan>(core, options, std::move(range));
	}
	unique_ptr<DiscoveryScan> scan;
};
RowGroupCompactionCursor::RowGroupCompactionCursor(unique_ptr<State> state) : state(std::move(state)) {
}
RowGroupCompactionCursor::~RowGroupCompactionCursor() = default;
std::optional<RowGroupCompactionCandidate> RowGroupCompactionCursor::Next() {
	return state->scan->NextKey<RowGroupCompactionCandidate>([](const SnapshotCore &core, std::string_view key) {
		Require(key.size() == STORAGE_NAMESPACE_BYTES + 8, "Invalid compaction discovery key size");
		const auto scope = DecodeNamespace(key.substr(0, STORAGE_NAMESPACE_BYTES));
		const auto group = ReadNumber(key.substr(STORAGE_NAMESPACE_BYTES));
		Require(scope.domain == KeyDomain::ROW_GROUP_INDEX && scope.catalog_id == core.domain->catalog && group > 0 &&
		            group < UINT32_MAX,
		        "Invalid compaction discovery identity");
		return RowGroupCompactionCandidate {scope.table_id, scope.tablet_id, group};
	});
}
unique_ptr<RowGroupCompactionCursor>
StorageSnapshot::OpenRowGroupCompactionScan(const ReadRequestOptions &options,
                                            std::optional<RowGroupCompactionCandidate> after) const {
	CheckDiscoveryOptions(options);
	Require(!state->overlay, "Compaction discovery requires a committed snapshot");
	if (after) {
		CheckL0Scope(after->table_id, after->tablet_id);
		Require(after->row_group_id > 0 && after->row_group_id < UINT32_MAX,
		        "Invalid compaction discovery continuation");
	}
	return unique_ptr<RowGroupCompactionCursor>(
	    new RowGroupCompactionCursor(make_uniq<RowGroupCompactionCursor::State>(*this, options, after)));
}

unique_ptr<BaseFileRowGroupCursor> StorageSnapshot::OpenBaseFileRowGroups(const BaseFileRef &reference, TabletId tablet,
                                                                          const ReadRequestOptions &options) const {
	return OpenBaseFileRowGroups(reference, tablet, options, UINT64_MAX);
}
unique_ptr<BaseFileRowGroupCursor> StorageSnapshot::OpenBaseFileRowGroups(const BaseFileRef &reference, TabletId tablet,
                                                                          const ReadRequestOptions &options,
                                                                          uint64_t max_input_bytes) const {
	if (options.stop_token.stop_requested()) {
		throw InterruptException("Base file RG discovery cancelled");
	}
	Require(!state->overlay && options.max_workspace_bytes > 65536 &&
	            options.max_workspace_bytes <= uint64_t(INT64_MAX),
	        "Invalid Base file RG discovery workspace");
	const auto file = GetBaseFileState(reference, tablet);
	Require(file && file->references > 0, "Base file discovery requires live reference state");
	auto &core = *state->core;
	{
		rocksdb::PinnableSlice table;
		const auto status =
		    core.domain->db->Get(core.Reads(), core.domain->db->DefaultColumnFamily(),
		                         Key(KeyDomain::TABLE_METADATA, core.domain->catalog, reference.table_id), &table);
		Require(!status.IsNotFound(), "Base file discovery table was retired");
		CheckRead(status);
	}
	core.Head(reference.table_id, tablet);
	struct Owner {
		shared_ptr<StorageSnapshot::State> snapshot;
		CursorCharge charge;
	};
	auto workspace = std::make_shared<migration::WorkspaceLimit>(state->core->domain->read_workspace,
	                                                             options.max_workspace_bytes, options.stop_token);
	auto base = state->core->domain->BaseOptions(state->core->domain->options.base.max_page_bytes);
	base.max_metadata_bytes = MinValue<idx_t>(base.max_metadata_bytes, options.max_workspace_bytes - 65536);
	auto owner = std::make_shared<Owner>();
	owner->snapshot = state;
	owner->charge = ReserveCursor(workspace, 65536 + base.max_metadata_bytes);
	return unique_ptr<BaseFileRowGroupCursor>(
	    new BaseFileRowGroupCursor(state->core->domain->fs, state->core->domain->manager, state->core->domain->root,
	                               reference, base, options.stop_token, std::move(owner), max_input_bytes));
}

namespace {
uint64_t CountFileReferences(const SnapshotCore &core, const BaseFileRef &reference, TabletId tablet, RowGroupId group,
                             idx_t scratch_bytes, uint64_t max_input_bytes, std::stop_token stop, uint64_t &input) {
	auto &domain = *core.domain;
	if (stop.stop_requested()) {
		throw InterruptException("Base file fragmentation cancelled");
	}
	auto reads = core.Reads();
	reads.fill_cache = false;
	rocksdb::PinnableSlice row, manifest, generation;
	const auto row_status = domain.db->Get(reads, domain.db->DefaultColumnFamily(),
	                                       RowGroupKey(domain.catalog, reference.table_id, tablet, group), &row);
	const auto manifest_status =
	    domain.db->Get(reads, domain.db->DefaultColumnFamily(),
	                   ManifestKey(domain.catalog, reference.table_id, tablet, group), &manifest);
	if (!row_status.IsNotFound()) {
		CheckRead(row_status);
	}
	if (!manifest_status.IsNotFound()) {
		CheckRead(manifest_status);
	}
	Require(row_status.IsNotFound() == manifest_status.IsNotFound(), "Base footprint manifest or RG is missing");
	if (row_status.IsNotFound()) {
		return uint64_t(0);
	}
	input = Add(input, Add(row.size(), manifest.size(), max_input_bytes), max_input_bytes);
	CheckRead(domain.db->Get(reads, domain.db->DefaultColumnFamily(),
	                         ManifestGenerationKey(domain.catalog, reference.table_id, tablet, group), &generation));
	input = Add(input, generation.size(), max_input_bytes);
	const auto version = ReadNumber(generation.ToStringView());
	Require(version > 0 && version <= core.descriptor.manifest_version, "Invalid Base footprint manifest generation");
	Require(manifest.size() <= scratch_bytes / 16, "Base footprint manifest exceeds workspace");
	uint64_t count = 0;
	for (const auto &entry : DecodeManifest(manifest.ToStringView())) {
		Require(entry.Catalog() == domain.catalog && entry.Table() == reference.table_id &&
		            entry.scope.row_group_id == group && entry.commit_version <= core.descriptor.commit_version,
		        "Base footprint manifest identity mismatch");
		if (!entry.pending && entry.Object() == reference.object_id) {
			Require(entry.reference == reference, "Base footprint file identity mismatch");
			count = Add(count, 1, UINT64_MAX - 1);
		}
	}
	return count;
}
} // namespace

BaseFileFragmentation StorageSnapshot::GetBaseFileFragmentation(const BaseFileRef &reference, TabletId tablet,
                                                                const StatsOptions &limits) const {
	Require(!state->overlay && limits.max_groups && limits.max_input_bytes && limits.max_workspace_bytes > 65536 &&
	            limits.max_workspace_bytes <= uint64_t(INT64_MAX) && !limits.after_group_id &&
	            limits.through_group_id == UINT32_MAX && !limits.collect_base_layout && !limits.collect_delta_layout &&
	            !limits.collect_visible_rows && !limits.collect_synopsis,
	        "Invalid Base fragmentation request");
	if (limits.stop_token.stop_requested()) {
		throw InterruptException("Base file fragmentation cancelled");
	}
	auto &core = *state->core;
	auto &domain = *core.domain;
	const auto file = GetBaseFileState(reference, tablet);
	Require(file && file->references > 0, "Zero Base references require the original reclamation proof");
	const auto scratch_bytes =
	    MinValue<uint64_t>(domain.options.max_metadata_bytes, (limits.max_workspace_bytes - 65536) / 2);
	Reservation scratch(domain.manager, scratch_bytes);
	ReadRequestOptions request {limits.max_workspace_bytes - scratch_bytes, limits.stop_token};
	auto cursor = OpenBaseFileRowGroups(reference, tablet, request, limits.max_input_bytes);
	auto result = cursor->Inspect(limits.max_groups, limits.max_input_bytes, [&](RowGroupId group, uint64_t &input) {
		return CountFileReferences(core, reference, tablet, group, scratch_bytes, limits.max_input_bytes,
		                           limits.stop_token, input);
	});
	Require(result.reference_count == file->references, "Base footprint reference count mismatch");
	return result;
}

struct PendingBaseCursor::State {
	State(const StorageSnapshot &view, const ReadRequestOptions &options,
	      std::optional<PendingBaseCandidate> scope = std::nullopt,
	      std::optional<PendingBaseCandidate> after = std::nullopt)
	    : snapshot(view.state), stop_token(options.stop_token) {
		workspace = std::make_shared<migration::WorkspaceLimit>(snapshot->core->domain->read_workspace,
		                                                        options.max_workspace_bytes, stop_token);
		control = ReserveCursor(workspace, 65536);
		if (scope) {
			bounds = NamespaceRange(
			    {KeyDomain::PENDING_BASE, snapshot->core->domain->catalog, scope->table_id, scope->tablet_id});
			if (scope->row_group_id) {
				bounds.lower += Number(scope->row_group_id + 1);
			}
		} else {
			bounds = CatalogDomainRange(KeyDomain::PENDING_BASE, snapshot->core->domain->catalog);
			if (after) {
				bounds.lower =
				    Key(KeyDomain::PENDING_BASE, snapshot->core->domain->catalog, after->table_id, after->tablet_id) +
				    Number(after->row_group_id + 1);
			}
		}
		lower = bounds.lower;
		upper = bounds.upper;
		auto reads = snapshot->core->Reads();
		reads.fill_cache = false;
		reads.iterate_lower_bound = &lower;
		reads.iterate_upper_bound = &upper;
		iterator = snapshot->core->domain->NewIterator(reads);
		iterator->SeekToFirst();
		CheckRead(iterator->status());
	}
	void Close() {
		iterator.reset();
		snapshot.reset();
		lower = {};
		upper = {};
		bounds = {};
		control.reset();
		workspace.reset();
		done = true;
	}
	std::shared_ptr<migration::WorkspaceLimit> workspace;
	CursorCharge control;
	shared_ptr<StorageSnapshot::State> snapshot;
	KeyRange bounds;
	rocksdb::Slice lower, upper;
	std::unique_ptr<rocksdb::Iterator> iterator;
	std::stop_token stop_token;
	std::exception_ptr failure;
	bool done = false;
};

PendingBaseCursor::PendingBaseCursor(unique_ptr<State> state) : state(std::move(state)) {
}
PendingBaseCursor::~PendingBaseCursor() = default;
std::optional<PendingBaseCandidate> PendingBaseCursor::Next() {
	auto &s = *state;
	if (s.failure) {
		std::rethrow_exception(s.failure);
	}
	if (s.done) {
		return std::nullopt;
	}
	try {
		if (s.stop_token.stop_requested()) {
			throw InterruptException("Pending Base discovery cancelled");
		}
		if (!s.iterator->Valid()) {
			CheckRead(s.iterator->status());
			s.Close();
			return std::nullopt;
		}
		const auto key = s.iterator->key().ToStringView();
		Require(key.size() == STORAGE_NAMESPACE_BYTES + 20, "Invalid pending Base key length");
		const auto name = DecodeNamespace(key.substr(0, STORAGE_NAMESPACE_BYTES));
		Reader fields(key.substr(STORAGE_NAMESPACE_BYTES));
		const auto group = fields.Get(8), object = fields.Get(8);
		const auto column = uint32_t(fields.Get(4));
		fields.End();
		Require(name.domain == KeyDomain::PENDING_BASE && name.catalog_id == s.snapshot->core->domain->catalog &&
		            key == PendingBaseKey(name.catalog_id, name.table_id, name.tablet_id, group, object, column),
		        "Invalid pending Base key identity");
		const PendingBaseCandidate result {name.table_id, name.tablet_id, group};
		// Skip every page set and column of this RG without accessing their values.
		s.iterator->Seek(Key(KeyDomain::PENDING_BASE, name.catalog_id, name.table_id, name.tablet_id) +
		                 Number(group + 1));
		CheckRead(s.iterator->status());
		if (!s.iterator->Valid()) {
			s.Close();
		}
		return result;
	} catch (...) {
		s.failure = std::current_exception();
		s.Close();
		throw;
	}
}
unique_ptr<PendingBaseCursor> StorageSnapshot::OpenPendingBaseScan(const ReadRequestOptions &options) const {
	if (options.stop_token.stop_requested()) {
		throw InterruptException("Pending Base discovery cancelled");
	}
	Require(!state->overlay, "Pending Base discovery requires a committed snapshot");
	Require(options.max_workspace_bytes > 0 && options.max_workspace_bytes <= uint64_t(INT64_MAX),
	        "Invalid pending Base discovery workspace");
	return unique_ptr<PendingBaseCursor>(new PendingBaseCursor(make_uniq<PendingBaseCursor::State>(*this, options)));
}

unique_ptr<PendingBaseCursor> StorageSnapshot::OpenPendingBaseScanAfter(const PendingBaseCandidate &after,
                                                                        const ReadRequestOptions &options) const {
	if (options.stop_token.stop_requested()) {
		throw InterruptException("Pending Base discovery cancelled");
	}
	Require(!state->overlay && options.max_workspace_bytes > 0 && options.max_workspace_bytes <= uint64_t(INT64_MAX) &&
	            after.table_id > 0 && after.table_id < UINT64_MAX && after.tablet_id > 0 &&
	            after.tablet_id < UINT64_MAX && after.row_group_id > 0 && after.row_group_id <= UINT32_MAX,
	        "Invalid pending Base discovery continuation");
	return unique_ptr<PendingBaseCursor>(
	    new PendingBaseCursor(make_uniq<PendingBaseCursor::State>(*this, options, std::nullopt, after)));
}

unique_ptr<PendingBaseCursor> StorageSnapshot::OpenPendingBaseScan(TableId table, TabletId tablet,
                                                                   const ReadRequestOptions &options,
                                                                   RowGroupId after_group) const {
	if (options.stop_token.stop_requested()) {
		throw InterruptException("Pending Base discovery cancelled");
	}
	Require(!state->overlay && options.max_workspace_bytes > 0 && options.max_workspace_bytes <= uint64_t(INT64_MAX) &&
	            after_group <= UINT32_MAX,
	        "Invalid scoped pending Base discovery request");
	const auto definition = Table(table).definition;
	Require(std::find(definition.tablets.begin(), definition.tablets.end(), tablet) != definition.tablets.end(),
	        "Unknown pending Base discovery tablet");
	return unique_ptr<PendingBaseCursor>(new PendingBaseCursor(
	    make_uniq<PendingBaseCursor::State>(*this, options, PendingBaseCandidate {table, tablet, after_group})));
}

std::shared_ptr<migration::storage_common::WorkspaceMemoryAdmission>
StorageSnapshot::CreateReadWorkspace(const ReadRequestOptions &options) const {
	Require(options.max_workspace_bytes != 0, "Invalid shared read workspace limit");
	if (options.stop_token.stop_requested()) {
		throw InterruptException("Shared read workspace cancelled");
	}
	return std::make_shared<migration::WorkspaceLimit>(state->core->domain->read_workspace, options.max_workspace_bytes,
	                                                   options.stop_token);
}

std::shared_ptr<migration::storage_common::WorkspaceMemoryAdmission> StorageSnapshot::CreateScanTaskWorkspace(
    const ReadRequestOptions &options,
    const std::shared_ptr<migration::storage_common::WorkspaceMemoryAdmission> &scan_workspace,
    uint64_t peak_workspace_bytes) const {
	auto scope = std::dynamic_pointer_cast<migration::WorkspaceLimit>(scan_workspace);
	Require(scope && scope->hasParent(state->core->domain->read_workspace) && peak_workspace_bytes &&
	            options.max_workspace_bytes,
	        "Invalid scan task parent or peak");
	if (options.stop_token.stop_requested() || scope->cancelled()) {
		throw InterruptException("Scan task workspace cancelled");
	}
	if (peak_workspace_bytes > options.max_workspace_bytes ||
	    peak_workspace_bytes > scope->maximumWorkspaceMemoryBytes()) {
		throw OutOfMemoryException("Scan task peak exceeds capacity");
	}
	auto task = migration::WorkspaceLimit::CreateWithCapacity(scope, peak_workspace_bytes, options.stop_token);
	if (!task.isOk()) {
		if (task.status().error() == migration::storage_common::StorageError::kCancelled) {
			throw InterruptException("Scan task workspace cancelled");
		}
		throw OutOfMemoryException("Scan task workspace is occupied: %s", task.status().message());
	}
	return std::move(task).value();
}

void StorageDomain::Analyze(TableId table_id, TabletId tablet, const AnalyzeOptions &limits) {
	Require(limits.max_workspace_bytes && limits.batch_rows, "Invalid column analysis limits");
	auto &domain = *state->core;
	Require(!domain.options.read_only, "Read-only Rocks storage cannot analyze");
	auto view = CaptureSnapshot();
	const auto table = view->Table(table_id);
	const auto head = view->TabletHead(table_id, tablet);
	auto workspace = std::make_shared<migration::WorkspaceLimit>(domain.read_workspace, limits.max_workspace_bytes,
	                                                             limits.stop_token);
	const uint64_t per_column = statistics::COLUMN_WORKSPACE + uint64_t(limits.distinct_bytes_per_column);
	if (limits.max_workspace_bytes <= 65536 ||
	    table.definition.columns.size() > (limits.max_workspace_bytes - 65536) / per_column) {
		throw OutOfMemoryException("Column analysis accumulator exceeds workspace");
	}
	auto charge = ReserveCursor(workspace, 65536 + table.definition.columns.size() * per_column);
	if (charge->bytes() >= limits.max_workspace_bytes) {
		throw OutOfMemoryException("Column analysis has no scan workspace");
	}
	statistics::Accumulator accumulator(table.definition, limits.distinct_bytes_per_column);
	ScanReadPlan plan;
	plan.batch_rows = limits.batch_rows;
	auto cursor =
	    view->OpenColumnScan(table_id, tablet, plan, {limits.max_workspace_bytes - charge->bytes(), limits.stop_token});
	uint64_t rows = 0;
	while (auto batch = cursor->Next()) {
		if (batch->data.size() > limits.max_rows - rows) {
			throw OutOfMemoryException("Column analysis exceeds row work budget");
		}
		accumulator.Add(batch->data);
		rows += batch->data.size();
	}
	cursor.reset();
	auto values = accumulator.Finish();
	values.source_sequence = view->state->core->snapshot->GetSequenceNumber();
	Require(values.source_sequence != UINT64_MAX, "Statistics sequence capacity");
	values.snapshot_sequence = values.source_sequence + 1;
	values.publication_revision = head.publication_revision;
	auto encoded = statistics::Encode(table.definition, values, domain.manager.GetBufferAllocator());
	Require(encoded.size() <= domain.options.max_metadata_bytes, "Statistics record exceeds metadata budget");
	rocksdb::WriteBatch batch;
	Check(batch.Put(Key(KeyDomain::TABLET_METADATA, domain.catalog, table_id, tablet) + 'A', encoded));
	std::lock_guard<std::mutex> guard(domain.gate);
	if (limits.stop_token.stop_requested()) {
		throw InterruptException("Column analysis cancelled");
	}
	if (domain.db->GetLatestSequenceNumber() != values.source_sequence) {
		throw TransactionException("Data changed during column analysis");
	}
	Check(domain.Write(batch));
}

std::optional<AnalyzedStatistics> StorageSnapshot::GetColumnStatistics(TableId table_id, TabletId tablet,
                                                                       const ReadRequestOptions &limits) const {
	Require(limits.max_workspace_bytes, "Invalid statistics read limits");
	auto &core = *state->core;
	auto &domain = *core.domain;
	const auto table = Table(table_id);
	const auto head = TabletHead(table_id, tablet);
	auto workspace = std::make_shared<migration::WorkspaceLimit>(domain.read_workspace, limits.max_workspace_bytes,
	                                                             limits.stop_token);
	if (limits.stop_token.stop_requested()) {
		throw InterruptException("Statistics read cancelled");
	}
	auto reads = core.Reads();
	reads.fill_cache = false;
	rocksdb::PinnableSlice bytes;
	const auto status = domain.db->Get(reads, domain.db->DefaultColumnFamily(),
	                                   Key(KeyDomain::TABLET_METADATA, domain.catalog, table_id, tablet) + 'A', &bytes);
	if (status.IsNotFound()) {
		return std::nullopt;
	}
	CheckRead(status);
	Require(bytes.size() <= domain.options.max_metadata_bytes, "Statistics record exceeds metadata budget");
	if (limits.max_workspace_bytes < 65536 ||
	    table.definition.columns.size() > (limits.max_workspace_bytes - 65536) / statistics::COLUMN_WORKSPACE) {
		throw OutOfMemoryException("Statistics read exceeds workspace");
	}
	const auto fixed = 65536 + table.definition.columns.size() * statistics::COLUMN_WORKSPACE;
	if (bytes.size() > (limits.max_workspace_bytes - fixed) / 4) {
		throw OutOfMemoryException("Statistics record exceeds workspace");
	}
	const auto bound = fixed + bytes.size() * 4;
	struct Owner {
		CursorCharge charge;
		vector<ColumnStatistics> columns;
	};
	auto charge = ReserveCursor(workspace, bound);
	auto values = statistics::Decode(table.definition, bytes.ToStringView(), domain.manager.GetBufferAllocator());
	if (state->overlay || values.snapshot_sequence != core.snapshot->GetSequenceNumber() ||
	    values.publication_revision != head.publication_revision) {
		return std::nullopt;
	}
	auto owner = std::make_shared<Owner>();
	owner->charge = std::move(charge);
	owner->columns = std::move(values.columns);
	AnalyzedStatistics result;
	result.owner = owner;
	result.columns = owner->columns;
	result.row_count = values.row_count;
	result.snapshot_sequence = values.snapshot_sequence;
	result.source_sequence = values.source_sequence;
	result.publication_revision = values.publication_revision;
	return result;
}

TabletStats StorageSnapshot::GetStats(
    TableId table_id, TabletId tablet, const StatsOptions &limits,
    const std::shared_ptr<migration::storage_common::WorkspaceMemoryAdmission> &shared_workspace) const {
	Require(limits.max_groups && limits.max_input_bytes && limits.max_workspace_bytes, "Invalid original stats limits");
	auto &core = *state->core;
	auto &domain = *core.domain;
	std::shared_ptr<migration::storage_common::WorkspaceMemoryAdmission> parent = domain.read_workspace;
	if (shared_workspace) {
		auto shared = std::dynamic_pointer_cast<migration::WorkspaceLimit>(shared_workspace);
		Require(shared && (shared->hasParent(parent) || shared->hasPrepaidScanParent(parent)),
		        "Shared stats authority belongs to another runtime");
		parent = shared;
	}
	auto workspace = std::make_shared<migration::WorkspaceLimit>(parent, limits.max_workspace_bytes, limits.stop_token);
	auto check = [&]() {
		if (workspace->cancelled()) {
			throw InterruptException("Storage statistics cancelled");
		}
	};
	check();
	auto capacity = [](bool condition, const char *message) {
		if (!condition) {
			throw OutOfMemoryException(message);
		}
	};
	const auto table = Table(table_id);
	Require(std::find(table.definition.tablets.begin(), table.definition.tablets.end(), tablet) !=
	            table.definition.tablets.end(),
	        "Unknown storage tablet");
	const auto head = ReadTabletHead(core, state->overlay.get(), table_id, tablet);
	TabletStats stats;
	stats.next_group_id = limits.after_group_id;
	stats.through_group_id = MinValue(limits.through_group_id, head.next_group_id - 1);
	if (limits.collect_visible_rows) {
		stats.visible_row_count = 0;
	}
	struct LayoutStorage {
		CursorCharge charge;
		std::vector<BaseScanPageLayout> pages;
		std::vector<DeltaScanChunkLayout> deltas;
		std::vector<ScanSynopsisRange> ranges;
		uint64_t payload = 0;
	};
	std::shared_ptr<LayoutStorage> layout;
	idx_t fixed = 0;
	if (limits.collect_base_layout || limits.collect_delta_layout || limits.collect_synopsis) {
		auto charge = ReserveCursor(workspace, sizeof(LayoutStorage) + 1024);
		layout = std::make_shared<LayoutStorage>();
		layout->charge = std::move(charge);
		fixed = layout->charge->bytes();
	}
	auto grow = [&](idx_t bytes) {
		if (!bytes) {
			return;
		}
		check();
		auto status = layout->charge->tryGrow(bytes, workspace->context());
		if (!status.isOk()) {
			check();
			throw OutOfMemoryException("Stats layout workspace is occupied: %s", status.message());
		}
	};
	auto shrink = [&](idx_t bytes) {
		if (bytes) {
			const auto status = layout->charge->shrink(bytes);
			Require(status.isOk(), "Stats layout charge underflow");
		}
	};
	auto reserve = [&](auto &values, idx_t needed) {
		using Element = typename std::remove_reference_t<decltype(values)>::value_type;
		capacity(needed <= values.max_size(), "Stats layout record capacity");
		if (needed <= values.capacity()) {
			return;
		}
		const auto previous = values.capacity();
		const auto target = MaxValue(needed, previous <= values.max_size() / 2 ? previous * 2 : needed);
		capacity(target <= UINT64_MAX / sizeof(Element) / 2, "Stats layout byte capacity");
		grow(target * sizeof(Element) * 2);
		values.reserve(target);
		const auto actual = layout->pages.capacity() * sizeof(BaseScanPageLayout) +
		                    layout->deltas.capacity() * sizeof(DeltaScanChunkLayout) +
		                    layout->ranges.capacity() * sizeof(ScanSynopsisRange) + layout->payload;
		capacity(actual <= layout->charge->bytes() - fixed, "Stats layout allocator capacity");
		shrink(layout->charge->bytes() - fixed - actual);
	};
	const MetadataChanges empty;
	const auto &overlay = state->overlay ? *state->overlay : empty;
	const auto bounds = NamespaceRange({KeyDomain::ROW_GROUP_INDEX, domain.catalog, table_id, tablet});
	rocksdb::Slice lower(bounds.lower), upper(bounds.upper);
	auto reads = core.Reads();
	reads.fill_cache = false;
	reads.iterate_lower_bound = &lower;
	reads.iterate_upper_bound = &upper;
	std::unique_ptr<rocksdb::Iterator> groups(domain.NewIterator(reads));
	const auto start = limits.after_group_id ? bounds.lower + Number(limits.after_group_id) : bounds.lower;
	groups->Seek(start);
	if (limits.after_group_id && groups->Valid() && groups->key() == start) {
		groups->Next();
	}
	auto private_group = overlay.row_groups.upper_bound({table_id, tablet, limits.after_group_id});
	auto private_valid = [&]() {
		return private_group != overlay.row_groups.end() && std::get<0>(private_group->first) == table_id &&
		       std::get<1>(private_group->first) == tablet;
	};
	while (groups->Valid() || private_valid()) {
		check();
		uint64_t native_id = UINT64_MAX;
		if (groups->Valid()) {
			const auto key = groups->key().ToStringView();
			Require(key.size() == bounds.lower.size() + 8, "Invalid stats group directory key");
			native_id = ReadNumber(key.substr(bounds.lower.size()));
			Require(native_id > 0 && native_id < UINT32_MAX, "Invalid stats group identity");
		}
		const auto id = MinValue(native_id, private_valid() ? std::get<2>(private_group->first) : UINT64_MAX);
		if (id > stats.through_group_id) {
			break;
		}
		const RowGroupCoordinate coordinate {table_id, tablet, id};
		const auto compact = overlay.compactions.find(coordinate);
		const bool native = native_id == id;
		const bool staged = private_valid() && std::get<2>(private_group->first) == id;
		auto advance = [&]() {
			if (native) {
				groups->Next();
			}
			if (staged) {
				++private_group;
			}
		};
		if (compact != overlay.compactions.end() && compact->second.retired) {
			advance();
			continue;
		}
		optional_ptr<const StorageRowGroupInfo> private_info;
		if (compact != overlay.compactions.end()) {
			private_info = &compact->second.group;
		} else if (staged) {
			private_info = &private_group->second;
		}
		const auto descriptor_bytes =
		    private_info ? Add(40, private_info->pages.size() * 20, UINT64_MAX) : groups->value().size();
		const auto descriptor_input = Add(bounds.lower.size() + 8, descriptor_bytes, UINT64_MAX);
		if (stats.group_count >= limits.max_groups || descriptor_input > limits.max_input_bytes - stats.input_bytes) {
			capacity(stats.group_count > 0, "Stats descriptor exceeds input budget");
			stats.has_more = true;
			break;
		}
		capacity(descriptor_bytes <= (UINT64_MAX - 65536) / 16, "Stats descriptor workspace capacity");
		auto group_charge = ReserveCursor(workspace, 65536 + descriptor_bytes * 16);
		const auto group =
		    private_info ? *private_info : DecodeRowGroup(groups->value().ToStringView(), id, head.delta_page_rows);
		if (layout || limits.collect_visible_rows) {
			const auto valid = migration::codec::ValidateGroup(table.definition.columns.size(), group);
			Require(valid.ok(), valid.ok() ? "" : valid.error().message.c_str());
		}
		uint64_t group_input = descriptor_input, visible = group.row_count;
		bool incomplete = false;
		auto input = [&](uint64_t bytes) {
			if (bytes > limits.max_input_bytes - stats.input_bytes - group_input) {
				capacity(stats.group_count > 0, "Stats complete group exceeds input budget");
				incomplete = true;
				return false;
			}
			group_input += bytes;
			return true;
		};
		if (limits.collect_visible_rows) {
			const auto key = BitmapKey(domain.catalog, table_id, tablet, id);
			rocksdb::PinnableSlice stored;
			const auto status = domain.db->Get(reads, domain.db->DefaultColumnFamily(), key, &stored);
			if (!status.IsNotFound()) {
				CheckRead(status);
			}
			const auto found = overlay.deleted.find(coordinate);
			auto operands = [&](auto consume) {
				if (status.ok()) {
					consume(stored.ToStringView());
				}
				if (found != overlay.deleted.end()) {
					for (const auto &value : found->second) {
						consume(std::string_view(*value));
					}
				}
			};
			uint64_t bytes = key.size();
			operands([&](std::string_view value) { bytes = Add(bytes, value.size(), UINT64_MAX); });
			if (input(bytes)) {
				migration::PositionSetResourceUsage usage;
				uint64_t chain_bytes = 0, count = 0;
				operands([&](std::string_view value) {
					const auto payload = migration::codec::InspectDeleteBitmapEnvelope(
					    rocksdb::Slice(value.data(), value.size()), uint32_t(id));
					Require(payload.ok(), "Invalid stats bitmap envelope");
					const auto item = migration::InspectPositionSet(payload.value(), uint32_t(group.row_count));
					Require(item.ok() && migration::AddPositionSetChainInput(usage, chain_bytes, count, item.value(),
					                                                         value.size()),
					        "Invalid stats bitmap usage");
				});
				if (count) {
					auto bitmap_charge = ReserveCursor(workspace, Add(Add(65536, usage.decoded_bytes * 8, UINT64_MAX),
					                                                  usage.containers * 65536, UINT64_MAX));
					migration::DeleteBitmap bitmap(uint32_t(id), uint32_t(group.row_count));
					operands([&](std::string_view value) {
						auto decoded = migration::codec::DecodeDeleteBitmap(rocksdb::Slice(value.data(), value.size()),
						                                                    uint32_t(id), uint32_t(group.row_count));
						Require(decoded.ok() && bitmap.UnionWith(decoded.value()).ok(), "Invalid stats bitmap union");
					});
					visible -= bitmap.cardinality();
				}
			}
		}
		const auto page_start = layout ? layout->pages.size() : 0;
		const auto delta_start = layout ? layout->deltas.size() : 0;
		const auto range_start = layout ? layout->ranges.size() : 0;
		const auto payload_start = layout ? layout->payload : 0;
		if (!incomplete && limits.collect_base_layout) {
			capacity(group.pages.size() <= layout->pages.max_size() - page_start, "Stats Base page capacity");
			reserve(layout->pages, page_start + group.pages.size());
			for (const auto &page : group.pages) {
				layout->pages.push_back({uint32_t(id), page.column_id, page.page_ordinal, page.first_row_ordinal,
				                         page.row_count, page.page_bytes});
			}
		}
		if (!incomplete && limits.collect_delta_layout &&
		    (compact == overlay.compactions.end() || compact->second.base_only)) {
			const auto delta_bounds = DeltaGroupRange(domain.catalog, table_id, tablet, id);
			rocksdb::Slice delta_lower(delta_bounds.lower), delta_upper(delta_bounds.upper);
			auto delta_reads = core.Reads();
			delta_reads.fill_cache = false;
			delta_reads.iterate_lower_bound = &delta_lower;
			delta_reads.iterate_upper_bound = &delta_upper;
			std::unique_ptr<rocksdb::Iterator> deltas(domain.NewIterator(delta_reads));
			deltas->SeekToFirst();
			const bool empty_native = !deltas->Valid();
			auto staged_delta = overlay.deltas.lower_bound(delta_bounds.lower);
			auto delta_valid = [&]() {
				return staged_delta != overlay.deltas.end() && staged_delta->first < delta_bounds.upper;
			};
			while (deltas->Valid() || delta_valid()) {
				check();
				const bool use_private =
				    delta_valid() && (!deltas->Valid() || staged_delta->first <= deltas->key().ToStringView());
				const auto key = use_private ? std::string_view(staged_delta->first) : deltas->key().ToStringView();
				const auto value = use_private ? staged_delta->second->record.View() : deltas->value().ToStringView();
				if (!input(Add(key.size(), value.size(), UINT64_MAX))) {
					break;
				}
				const auto decoded_key = DecodeTableDeltaKey(key, table.definition.primary_key_column != 0);
				Require(decoded_key.row_group_id == id, "Stats Delta outside group");
				const auto envelope = InspectColumnDeltaEnvelope(
				    decoded_key, value, {head.delta_page_rows, group.row_count, decoded_key.column_id},
				    table.definition.columns.size());
				reserve(layout->deltas, layout->deltas.size() + 1);
				const auto first = uint32_t(decoded_key.row_range * head.delta_page_rows);
				layout->deltas.push_back({uint32_t(id), decoded_key.column_id, uint32_t(decoded_key.row_range), first,
				                          envelope.end_row - first, value.size()});
				if (deltas->Valid() && deltas->key().ToStringView() == key) {
					deltas->Next();
				}
				if (use_private) {
					++staged_delta;
				}
			}
			CheckRead(deltas->status());
			if (empty_native) {
				core.RememberEmptyDeltaGroup(coordinate);
			}
		}
		if (!incomplete && limits.collect_synopsis) {
			// Adjacent pages can alternate fixed-width values and strings. Keep one bounded buffer for each.
			DataChunk fixed_endpoints, string_endpoints;
			// At most four endpoints share one validity byte. Published ranges own their Values.
			std::array<uint8_t, 1> validity {};
			const auto reuse = synopsis::DecodeScratchEnabled();
			// Page keys are consecutive within a column. Bound extra leases independently of schema width.
			const auto range_keys = SynopsisGroupRange(domain.catalog, table_id, tablet, id);
			Require(id > 0 && id < UINT32_MAX, "Invalid synopsis group identity");
			auto synopsis_key = range_keys.lower;
			rocksdb::Slice range_lower(range_keys.lower), range_upper(range_keys.upper);
			auto page_reads = core.Reads();
			page_reads.iterate_lower_bound = &range_lower;
			page_reads.iterate_upper_bound = &range_upper;
			std::array<std::unique_ptr<rocksdb::Iterator>, 2> streams;
			auto append = [&](uint32_t ordinal, uint32_t page, uint32_t rows) {
				if (incomplete) {
					return;
				}
				check();
				const auto &column = table.definition.columns[ordinal];
				auto &endpoints = column.type.id() == LogicalTypeId::VARCHAR ? string_endpoints : fixed_endpoints;
				optional_ptr<rocksdb::Iterator> pages;
				if (ordinal < streams.size() && page != synopsis::GROUP_PAGE && group.page_set_count > 1 &&
				    overlay.synopses.empty()) {
					auto &stream = streams[ordinal];
					if (page == 0) {
						stream = domain.NewIterator(page_reads);
						if (stream->status().IsBusy()) {
							stream.reset();
						}
					}
					pages = stream.get();
				}
				uint64_t bytes = 0;
				synopsis_key.resize(range_keys.lower.size());
				AppendSynopsisSuffix(synopsis_key, ordinal, page);
				auto summary =
				    ReadSynopsisByKey(core, state->overlay.get(), nullptr, column, synopsis_key, id, ordinal, page,
				                      rows, nullptr, &bytes, true, reuse ? &endpoints : nullptr, validity, pages);
				if (!input(bytes)) {
					return;
				}
				reserve(layout->ranges, layout->ranges.size() + 1);
				ScanSynopsisRange range;
				range.group_id = uint32_t(id);
				range.column_ordinal = ordinal;
				range.page_ordinal = page;
				range.row_count = rows;
				range.type = column.type;
				range.nullable = column.nullable;
				idx_t payload = 0;
				if (summary.coverage == synopsis::Coverage::SUPPORTED) {
					const auto endpoint_bytes = [](const std::optional<Value> &endpoint) -> idx_t {
						return endpoint && endpoint->type().id() == LogicalTypeId::VARCHAR
						           ? StringValue::Get(*endpoint).capacity() + 1
						           : 0;
					};
					payload = Add(endpoint_bytes(summary.minimum), endpoint_bytes(summary.maximum), UINT64_MAX);
					grow(payload);
					range.values.emplace();
					range.values->has_null = summary.has_null;
					range.values->minimum = std::move(summary.minimum);
					range.values->maximum = std::move(summary.maximum);
				}
				layout->ranges.push_back(std::move(range));
				layout->payload += payload;
			};
			for (uint32_t ordinal = 0; ordinal < table.definition.columns.size(); ++ordinal) {
				append(ordinal, synopsis::GROUP_PAGE, uint32_t(group.row_count));
			}
			for (const auto &page : group.pages) {
				append(page.column_id, page.page_ordinal, page.row_count);
			}
		}
		if (incomplete) {
			if (layout) {
				layout->pages.resize(page_start);
				layout->deltas.resize(delta_start);
				layout->ranges.resize(range_start);
				shrink(layout->payload - payload_start);
				layout->payload = payload_start;
			}
			stats.has_more = true;
			break;
		}
		if (stats.visible_row_count) {
			*stats.visible_row_count += visible;
		}
		++stats.group_count;
		stats.page_count += group.page_set_count;
		stats.row_count += group.row_count;
		stats.page_bytes += group.bytes;
		stats.input_bytes += group_input;
		stats.next_group_id = uint32_t(id);
		advance();
	}
	CheckRead(groups->status());
	check();
	if (limits.collect_base_layout) {
		stats.base_layout = BaseScanLayout {head.publication_revision, head.delta_page_rows, layout, layout->pages};
	}
	if (limits.collect_delta_layout) {
		stats.delta_layout = DeltaScanLayout {head.publication_revision, head.delta_page_rows, layout, layout->deltas};
	}
	if (limits.collect_synopsis) {
		stats.synopsis_layout =
		    ScanSynopsisLayout {head.publication_revision, core.snapshot->GetSequenceNumber(), layout, layout->ranges};
	}
	return stats;
}

struct ColumnScanCursor::State {
	struct Page {
		StorageReadBatch batch;
		CursorCharge charge;
		vector<uint32_t> ordinals;
		idx_t first, count, offset = 0;
		uint32_t ordinal;
	};
	struct PreparedPage {
		CursorCharge charge;
		unique_ptr<ReadDataCache> sources;
	};
	struct LatePage {
		CursorCharge charge;
		unique_ptr<ReadDataCache> sources;
		idx_t source_floor = 0;
	};
	struct PredicateBinding {
		StorageColumn column;
		ColumnPredicate predicate;
		bool non_null_match = false;
		bool validate_source = true;
	};
	enum class Mode { UNSET, ORDINARY, STAGED };
	std::optional<ScanReadMetrics> metrics_state;
	ScanReadMetrics *Metrics() {
		return metrics_state ? &*metrics_state : nullptr;
	}
	struct DataPhase {
		ScanReadMetrics *total;
		ScanDataReadWork *phase = nullptr;
		ScanDataReadWork before;
		DataPhase(ScanReadMetrics *metrics, bool late) : total(metrics) {
			if (!total || !total->stages) {
				return;
			}
			phase = late ? &total->stages->late : &total->stages->early;
			before = {total->base_gets,           total->base_bytes,         total->delta_gets,
			          total->delta_bytes,         total->base_pages_decoded, total->base_rows_decoded,
			          total->delta_pages_decoded, total->delta_rows_decoded};
		}
		DataPhase(const DataPhase &) = delete;
		DataPhase &operator=(const DataPhase &) = delete;
		~DataPhase() {
			if (!phase) {
				return;
			}
			phase->base_gets += total->base_gets - before.base_gets;
			phase->base_bytes += total->base_bytes - before.base_bytes;
			phase->delta_gets += total->delta_gets - before.delta_gets;
			phase->delta_bytes += total->delta_bytes - before.delta_bytes;
			phase->base_pages_decoded += total->base_pages_decoded - before.base_pages_decoded;
			phase->base_rows_decoded += total->base_rows_decoded - before.base_rows_decoded;
			phase->delta_pages_decoded += total->delta_pages_decoded - before.delta_pages_decoded;
			phase->delta_rows_decoded += total->delta_rows_decoded - before.delta_rows_decoded;
		}
	};
	struct Candidate {
		StorageReadBatch batch;
		vector<uint32_t> ordinals;
		ScanPageToken token;
		idx_t first, count;
	};
	static const StorageTableInfo &BindTableSchema(const StorageSnapshot &snapshot, TableId table) {
		if (snapshot.state->overlay) {
			const auto found = snapshot.state->overlay->tables.find(table);
			if (found != snapshot.state->overlay->tables.end()) {
				Require(found->second.has_value(), "Storage table was dropped");
				return *found->second;
			}
		}
		return snapshot.state->core->TableReference(table);
	}
	State(const StorageSnapshot &snapshot, TableId table, TabletId tablet, const ReadRequestOptions &options,
	      const std::shared_ptr<migration::storage_common::WorkspaceMemoryAdmission> &shared_workspace)
	    : snapshot(snapshot), table(table), tablet(tablet), options(options),
	      table_schema(BindTableSchema(snapshot, table)) {
		std::shared_ptr<migration::storage_common::WorkspaceMemoryAdmission> parent =
		    snapshot.state->core->domain->read_workspace;
		if (shared_workspace) {
			auto scope = std::dynamic_pointer_cast<migration::WorkspaceLimit>(shared_workspace);
			Require(scope && (scope->hasParent(parent) || scope->hasPrepaidScanParent(parent)),
			        "Shared scan authority belongs to another runtime");
			parent = std::move(scope);
		}
		workspace =
		    std::make_shared<migration::WorkspaceLimit>(parent, options.max_workspace_bytes, options.stop_token);
	}
	~State() {
		ReleaseCachedGroup();
	}
	void ReleaseCachedGroup() const {
		if (group) {
			snapshot.state->core->ReleaseRowGroupCache({table, tablet, group->row_group_id});
		}
	}
	void Check() const {
		if (failure) {
			std::rethrow_exception(failure);
		}
		if (workspace->cancelled()) {
			throw InterruptException("Storage scan cancelled");
		}
	}
	void Fail() {
		failure = std::current_exception();
		pending.reset();
		prepared_page.reset();
		late_page.reset();
		page.reset();
		page_ordinals_charge.reset();
		synopsis_values.Destroy();
		deleted.reset();
		group_metadata.reset();
		ReleaseCachedGroup();
		group.reset();
		group_charge.reset();
	}
	std::optional<RowGroupId> NextGroup() {
		auto &core = *snapshot.state->core;
		if (after_group >= range.through_group_id) {
			return std::nullopt;
		}
		auto bounds = NamespaceRange({KeyDomain::ROW_GROUP_INDEX, core.domain->catalog, table, tablet});
		bounds.upper = RowGroupKey(core.domain->catalog, table, tablet, uint64_t(range.through_group_id) + 1);
		const auto seek = RowGroupKey(core.domain->catalog, table, tablet, after_group);
		rocksdb::Slice lower(bounds.lower), upper(bounds.upper);
		auto reads = core.Reads();
		reads.iterate_lower_bound = &lower;
		reads.iterate_upper_bound = &upper;
		std::unique_ptr<rocksdb::Iterator> iterator(core.domain->NewIterator(reads));
		std::optional<RowGroupId> found;
		const auto &overlay = snapshot.state->overlay;
		auto retired = [&](RowGroupId id) {
			if (!overlay) {
				return false;
			}
			const auto compact = overlay->compactions.find({table, tablet, id});
			return compact != overlay->compactions.end() && compact->second.retired;
		};
		for (iterator->Seek(seek); iterator->Valid(); iterator->Next()) {
			Check();
			auto key = iterator->key().ToStringView();
			Require(key.size() == bounds.lower.size() + 8, "Invalid scan rowgroup key");
			const auto id = ReadNumber(key.substr(bounds.lower.size()));
			if (id > after_group && !retired(id)) {
				found = id;
				break;
			}
		}
		CheckRead(iterator->status());
		iterator.reset();
		if (overlay) {
			auto entry = overlay->row_groups.upper_bound({table, tablet, after_group});
			for (; entry != overlay->row_groups.end() && std::get<0>(entry->first) == table &&
			       std::get<1>(entry->first) == tablet;
			     ++entry) {
				const auto id = std::get<2>(entry->first);
				if (id > range.through_group_id) {
					break;
				}
				if (!retired(id) && (!found || id < *found)) {
					found = id;
					break;
				}
			}
		}
		return found;
	}
	struct PageSynopses {
		PageSynopses(const SnapshotCore &core, TableId table, TabletId tablet, RowGroupId id)
		    : keys(SynopsisGroupRange(core.domain->catalog, table, tablet, id)), lower(keys.lower), upper(keys.upper) {
			auto reads = core.Reads();
			reads.iterate_lower_bound = &lower;
			reads.iterate_upper_bound = &upper;
			stream = core.domain->NewIterator(reads);
			if (stream->status().IsBusy()) {
				stream.reset();
			}
		}
		KeyRange keys;
		rocksdb::Slice lower, upper;
		std::unique_ptr<rocksdb::Iterator> stream;
	};
	bool MayRead(optional_ptr<const StoragePageEntry> page_entry, optional_ptr<rocksdb::Iterator> pages = nullptr) {
		if (!allow_pruning || predicates.empty()) {
			return true;
		}
		const bool whole_group = !page_entry;
		const auto ordinal = whole_group ? synopsis::GROUP_PAGE : page_entry->page_ordinal;
		if (whole_group) {
			std::fill(page_probe_needed.begin(), page_probe_needed.end(), uint8_t(1));
			for (auto &binding : predicates) {
				binding.non_null_match = false;
			}
		}
		bool counted = false;
		const auto &schema = table_schema.get();
		for (idx_t index = 0; index < predicate_ordinals.size(); ++index) {
			Check();
			if (!whole_group && !page_probe_needed[index]) {
				continue;
			}
			if (!counted) {
				if (auto *m = Metrics()) {
					if (whole_group) {
						++m->group_synopsis_checks;
					} else {
						++m->page_synopsis_checks;
					}
				}
				counted = true;
			}
			const auto physical = predicate_ordinals[index];
			const auto &column = schema.definition.columns[physical];
			auto summary =
			    ReadSynopsis(*snapshot.state->core, snapshot.state->overlay.get(), nullptr, column, table, tablet,
			                 group->row_group_id, physical, ordinal,
			                 whole_group ? uint32_t(group->row_count) : page_entry->row_count, Metrics(), nullptr, true,
			                 synopsis::DecodeScratchEnabled() ? &synopsis_values : nullptr, synopsis_bytes, pages);
			bool all_pages_candidates = whole_group && synopsis::GroupPageProofEnabled();
			for (auto &binding : predicates) {
				if (binding.column.column_id != column.column_id) {
					continue;
				}
				if (!synopsis::MayMatch(column, summary, binding.predicate)) {
					return false;
				}
				if (whole_group && synopsis::FilterProofEnabled()) {
					binding.non_null_match = synopsis::AllNonNullValuesMatch(column, summary, binding.predicate);
				}
				if (all_pages_candidates) {
					all_pages_candidates = synopsis::EveryPageMayMatch(column, summary, binding.predicate);
				}
			}
			if (whole_group) {
				page_probe_needed[index] = !all_pages_candidates;
			}
		}
		return true;
	}
	void ProbeDeltaRange() const {
		// A single seek can replace repeated missing Gets on a long scan.
		if (include_targets || snapshot.state->overlay || read_columns.empty() ||
		    MinValue<idx_t>(group->page_set_count, range.past_last_page_ordinal) < idx_t(next_page) + 32) {
			return;
		}
		auto &core = *snapshot.state->core;
		const RowGroupCoordinate key {table, tablet, group->row_group_id};
		if (core.HasEmptyDeltaGroup(key)) {
			return;
		}
		Check();
		const auto bounds = DeltaGroupRange(core.domain->catalog, table, tablet, group->row_group_id);
		rocksdb::Slice lower(bounds.lower), upper(bounds.upper);
		auto reads = core.Reads();
		reads.iterate_lower_bound = &lower;
		reads.iterate_upper_bound = &upper;
		reads.fill_cache = false;
		auto deltas = core.domain->NewIterator(reads);
		if (deltas->status().ok()) {
			deltas->SeekToFirst();
		}
		const auto status = deltas->status();
		if (status.IsBusy() || status.IsMemoryLimit()) {
			return;
		}
		CheckRead(status);
		if (!deltas->Valid()) {
			core.RememberEmptyDeltaGroup(key);
		}
	}
	bool Advance(unique_ptr<FileHandle> &opened) {
		if (done) {
			return false;
		}
		while (!group || first == group->row_count) {
			Check();
			deleted.reset();
			group_metadata.reset();
			ReleaseCachedGroup();
			group.reset();
			group_charge.reset();
			auto id = NextGroup();
			if (!id) {
				done = true;
				return false;
			}
			opened.reset();
			group = snapshot.state->overlay ? snapshot.RowGroup(table, tablet, *id)
			                                : snapshot.state->core->RowGroup(table, tablet, *id, &opened);
			if (auto *m = Metrics()) {
				++m->groups_considered;
			}
			after_group = *id;
			next_page = range.first_page_ordinal;
			const auto start = migration::codec::FindGroupPage(*group, 0, next_page);
			Require(start || next_page >= group->page_set_count, "Scan range has no original primary page");
			first = start ? start->first_row_ordinal : group->row_count;
			const auto limit = options.max_workspace_bytes;
			const auto descriptor_bytes = Add(40, group->pages.size() * 20, limit);
			Require(descriptor_bytes <= limit / 16 && group->row_count <= limit / 64, "Scan group exceeds workspace");
			const auto bound = Add(Add(65536, descriptor_bytes * 16, limit), group->row_count * 64, limit);
			group_charge = ReserveCursor(workspace, bound);
			if (first == group->row_count) {
				continue;
			}
			if (!MayRead(nullptr)) {
				if (auto *m = Metrics()) {
					++m->groups_skipped;
					const auto end = range.past_last_page_ordinal < group->page_set_count
					                     ? migration::codec::FindGroupPage(*group, 0, range.past_last_page_ordinal)
					                     : nullptr;
					m->rows_pruned += (end ? end->first_row_ordinal : group->row_count) - first;
				}
				first = group->row_count;
				continue;
			}
			auto &core = *snapshot.state->core;
			probe_delta = true;
			group_metadata = make_uniq<Reservation>(core.domain->manager, core.domain->options.max_metadata_bytes);
			deleted.emplace(ReadDeleted(core, snapshot.state->overlay.get(), table, tablet, *group, *group_metadata,
			                            true, nullptr, [&](idx_t bytes) {
				                            Require(bytes <= limit / 16 &&
				                                        (!bytes || group_charge->tryGrow(bytes * 16, {}).isOk()),
				                                    "Scan bitmap exceeds workspace");
			                            }));
		}
		return true;
	}
	void BuildReadProjection(const vector<uint32_t> &columns) {
		read_columns = columns;
		if (pruning_only) {
			return;
		}
		for (const auto &binding : predicates) {
			const auto &predicate = binding.predicate;
			if (std::find(read_columns.begin(), read_columns.end(), predicate.column_id) == read_columns.end()) {
				read_columns.push_back(predicate.column_id);
			}
		}
	}
	void FilterAndProject(Page &loaded, const vector<uint32_t> &columns) {
		auto &batch = loaded.batch;
		const auto rows = batch.data.size();
		if (!rows || predicates.empty() || pruning_only) {
			return;
		}
		ScanReadTimer filter_time(Metrics(), &ScanReadMetrics::filter_project_ns);
		if (auto *m = Metrics()) {
			m->predicate_rows += rows;
		}
		SelectionVector selected;
		idx_t remaining = rows;
		for (const auto &binding : predicates) {
			const auto &predicate = binding.predicate;
			Check();
			const auto index =
			    std::find(read_columns.begin(), read_columns.end(), predicate.column_id) - read_columns.begin();
			auto &column = batch.data.data[index];
			if (binding.validate_source && !binding.column.nullable) {
				auto validity = column.Validity();
				if (validity.CanHaveNull()) {
					for (idx_t row = 0; row < remaining; ++row) {
						Check();
						if (auto *m = Metrics()) {
							++m->predicate_source_null_checks;
						}
						Require(validity.IsValid(selected.get_index(row)), "NULL in nonnullable scan predicate column");
					}
				}
			}
			const bool null_test = !predicate.value || binding.non_null_match;
			const bool select_null = !binding.non_null_match && predicate.operation == PredicateOperator::IS_NULL;
			SelectionVector validated;
			idx_t retained = 0;
			if (binding.validate_source && column.GetType().id() == LogicalTypeId::VARCHAR) {
				ScanReadTimer text_time(Metrics(), &ScanReadMetrics::predicate_utf8_ns);
				auto values = column.Values<string_t>();
				if (null_test && !select_null && values.CanHaveNull()) {
					validated.Initialize(remaining);
				}
				for (idx_t row = 0; row < remaining; ++row) {
					Check();
					const auto source_row = selected.get_index(row);
					auto value = values[source_row];
					if (value.IsValid()) {
						if (auto *m = Metrics()) {
							++m->predicate_source_utf8_checks;
						}
						const auto text = value.GetValue();
						Require(Utf8Proc::IsValid(text.GetData(), text.GetSize()),
						        "Scan predicate column has invalid UTF8 text");
						if (validated.IsSet()) {
							validated.set_index(retained++, source_row);
						}
					}
				}
			}
			if (auto *m = Metrics()) {
				if (binding.non_null_match) {
					m->predicate_null_checks += remaining;
				} else {
					m->predicate_evaluations += remaining;
				}
			}
			if (validated.IsSet()) {
				selected.Initialize(validated);
				remaining = retained;
				if (!remaining) {
					break;
				}
				continue;
			}
			if (null_test && column.Validity().CannotHaveNull()) {
				if (select_null) {
					remaining = 0;
					break;
				}
				continue;
			}
			auto input = Vector::Ref(column);
			input.Slice(selected, remaining);
			SelectionVector next(remaining);
			if (!null_test) {
				Vector constant(*predicate.value, count_t(remaining));
				switch (predicate.operation) {
				case PredicateOperator::EQUAL:
					remaining = VectorOperations::Equals(input, constant, selected.IsSet() ? &selected : nullptr,
					                                     remaining, &next, nullptr);
					break;
				case PredicateOperator::LESS:
					remaining = VectorOperations::LessThan(input, constant, selected.IsSet() ? &selected : nullptr,
					                                       remaining, &next, nullptr);
					break;
				case PredicateOperator::LESS_OR_EQUAL:
					remaining = VectorOperations::LessThanEquals(
					    input, constant, selected.IsSet() ? &selected : nullptr, remaining, &next, nullptr);
					break;
				case PredicateOperator::GREATER:
					remaining = VectorOperations::GreaterThan(input, constant, selected.IsSet() ? &selected : nullptr,
					                                          remaining, &next, nullptr);
					break;
				case PredicateOperator::GREATER_OR_EQUAL:
					remaining = VectorOperations::GreaterThanEquals(
					    input, constant, selected.IsSet() ? &selected : nullptr, remaining, &next, nullptr);
					break;
				default:
					throw InternalException("Unvalidated scan comparison");
				}
			} else if (select_null) {
				remaining -= NullSelection::Select(input, selected, remaining, nullptr, &next);
			} else {
				remaining = NullSelection::Select(input, selected, remaining, &next, nullptr);
			}
			selected.Initialize(next);
			if (!remaining) {
				break;
			}
		}
		// Step discards empty pages without exposing their columns or row targets.
		if (!remaining) {
			batch.data.Reset();
			Check();
			return;
		}
		// BuildReadProjection appends hidden predicate columns after the requested columns.
		if (columns.size() != read_columns.size()) {
			vector<LogicalType> types;
			types.reserve(columns.size());
			for (idx_t column = 0; column < columns.size(); ++column) {
				types.push_back(batch.data.data[column].GetType());
			}
			DataChunk output;
			output.InitializeEmpty(types);
			for (idx_t column = 0; column < columns.size(); ++column) {
				output.data[column].Reference(batch.data.data[column]);
			}
			output.SetChildCardinality(rows);
			batch.data.Move(output);
		}
		if (remaining == rows) {
			Check();
			return;
		}
		for (auto &column : batch.data.data) {
			column.Slice(selected, remaining);
		}
		batch.data.SetChildCardinality(remaining);
		if (loaded.ordinals.empty()) {
			// A contiguous ordinary read has no row locations to compact after filtering.
			Require(batch.targets.empty() && !batch.deferred_targets, "Missing scan target ordinals");
			Check();
			return;
		}
		for (idx_t row = 0; row < remaining; ++row) {
			const auto source = selected.get_index(row);
			loaded.ordinals[row] = loaded.ordinals[source];
			if (!batch.targets.empty() && row != source) {
				batch.targets[row] = std::move(batch.targets[source]);
			}
		}
		loaded.ordinals.resize(remaining);
		if (!batch.targets.empty()) {
			batch.targets.resize(remaining);
		}
		if (batch.deferred_targets) {
			auto &source = *batch.deferred_targets;
			for (idx_t row = 0; row < remaining; ++row) {
				source.ordinals[row] = source.ordinals[selected.get_index(row)];
			}
			source.primary.Slice(selected, remaining);
			source.ordinals.resize(remaining);
		}
		Check();
	}

	StorageReadBatch Read(const StorageRowGroupInfo &source, idx_t begin, idx_t count, const vector<uint32_t> &columns,
	                      bool targets, std::optional<std::span<const uint32_t>> selection = std::nullopt,
	                      bool full_page = false, CursorCharge *page_charge = nullptr,
	                      unique_ptr<FileHandle> opened = nullptr) {
		Check();
		auto &core = *snapshot.state->core;
		const auto &schema = table_schema.get();
		const auto maximum = workspace->maximumWorkspaceMemoryBytes();
		const auto occupied = workspace->workspaceMemoryBytes();
		if (occupied > maximum) {
			throw OutOfMemoryException("Storage scan workspace exceeds current capacity");
		}
		const bool prepared = full_page && prepared_page.has_value();
		const bool reuse = !full_page && late_page.has_value();
		const auto available = reuse ? maximum : maximum - occupied;
		idx_t base_scratch = 0;
		const bool sequential = full_page && !prepared;
		bool transfer_base = false;
		auto work =
		    ReadPageWorkspaceBound(schema, source, begin, columns, targets, selection ? selection->size() : count, 1,
		                           prepared || sequential ? UINT64_MAX : available, sequential, &base_scratch);
		if (sequential && work > available) {
			if (!snapshot.state->overlay && !targets && !columns.empty() && count &&
			    available >= core.domain->options.max_transaction_bytes && (!selection || !selection->empty())) {
				ScanReadTimer proof_time(Metrics(), &ScanReadMetrics::read_manifest_ns);
				const auto proof_limit = core.domain->options.max_transaction_bytes;
				auto proof_charge = ReserveCursor(workspace, proof_limit);
				Reservation proof(core.domain->manager, 0);
				if (auto *metrics = Metrics()) {
					++metrics->base_manifest_fetches;
				}
				const auto entries = core.Bases({table, tablet, source.row_group_id}, &proof,
				                                BaseReadScope {source.row_group_id, count, begin});
				if (auto *metrics = Metrics()) {
					metrics->base_manifest_entries_copied += entries.size();
				}
				Require(proof.bytes <= proof_limit, "Base transfer proof exceeds workspace");
				if (entries.size() == 1) {
					const auto &entry = entries[0];
					transfer_base = !entry.pending && !entry.prepared && begin >= entry.scope.first_row &&
					                begin - entry.scope.first_row <= entry.scope.row_count &&
					                count <= entry.scope.row_count - (begin - entry.scope.first_row) &&
					                std::all_of(columns.begin(), columns.end(), [&](uint32_t id) {
						                return std::binary_search(entry.columns.begin(), entry.columns.end(), id);
					                });
				}
			}
			// A complete immutable Base chunk moves into staging without a second output allocation.
			work =
			    ReadPageWorkspaceBound(schema, source, begin, columns, targets, selection ? selection->size() : count,
			                           transfer_base ? 0 : 1, available, true, &base_scratch);
		}
		auto charge = prepared ? prepared_page->charge : reuse ? late_page->charge : ReserveCursor(workspace, work);
		Require(work <= charge->bytes(), "Prepared page exceeds its admitted work");
		std::optional<LatePage> preparation;
		optional_ptr<LatePage> access;
		if (!full_page) {
			if (reuse) {
				access = &*late_page;
			} else {
				preparation.emplace();
				access = &*preparation;
				access->charge = charge;
				access->source_floor = ReadPageWorkspaceBound(schema, source, begin, columns, targets, 0, 1, maximum);
				// A late read of the last candidate batch cannot reuse newly cached Base pages or Delta indexes.
				if (page && page->offset < page->batch.data.size()) {
					access->sources = make_uniq<ReadDataCache>(charge);
				}
			}
		}
		StorageReadBatch result;
		result.state = std::make_shared<StorageReadBatch::State>();
		result.state->metadata = make_uniq<Reservation>(
		    core.domain->manager, full_page ? work : MinValue<idx_t>(core.domain->options.max_metadata_bytes, work));
		auto &metadata = *result.state->metadata;
		// Uncached Base scratch is released before the Delta phase starts.
		idx_t delta_scratch = base_scratch;
		auto delta = [&](idx_t bytes, idx_t rows) {
			Check();
			auto growth = Add(rows * 512, bytes * 20, options.max_workspace_bytes);
			idx_t scratch = 0;
			if (full_page && !prepared) {
				// Uncached Delta pages are decoded and copied sequentially; only output survives each visit.
				scratch = Add(rows * 512, bytes * 16, options.max_workspace_bytes);
				growth =
				    Add(bytes * 4, scratch > delta_scratch ? scratch - delta_scratch : 0, options.max_workspace_bytes);
			}
			const auto status = charge->tryGrow(growth, {});
			if (!status.isOk()) {
				throw OutOfMemoryException(
				    "Storage scan Delta exceeds workspace: %s (requested=%llu, page=%llu, used=%llu, limit=%llu)",
				    status.message(), uint64_t(growth), uint64_t(charge->bytes()),
				    uint64_t(workspace->workspaceMemoryBytes()), uint64_t(maximum));
			}
			delta_scratch = MaxValue(delta_scratch, scratch);
			if (access) {
				access->source_floor = Add(access->source_floor, growth, maximum);
			}
		};
		ReadData(core, snapshot.state->overlay.get(), schema, tablet, source, begin, count, columns, targets, result,
		         metadata, false, selection, delta, selection.has_value(), true,
		         prepared ? prepared_page->sources.get()
		         : access ? access->sources.get()
		                  : nullptr,
		         Metrics(), false, defer_row_targets && full_page, transfer_base, std::move(opened),
		         snapshot.state->overlay || include_targets ? nullptr : &cursor_page_limit,
		         full_page && !selection ? &*deleted : nullptr);
		idx_t keep = Add(65536, (result.data.size() + 1) * MaxValue<idx_t>(columns.size(), 1) * 256,
		                 options.max_workspace_bytes);
		for (auto &column : result.data.data) {
			const auto payload = ColumnPageDecodedSize(column, 0, result.data.size(), options.max_workspace_bytes);
			Require(payload <= options.max_workspace_bytes / 4, "Scan output exceeds workspace");
			keep = Add(keep, payload * 4, options.max_workspace_bytes);
		}
		for (const auto &target : result.targets) {
			keep = Add(keep, ROW_TARGET_FIXED_BYTES + target.PayloadBytes() * 4, options.max_workspace_bytes);
		}
		if (result.deferred_targets) {
			const auto &deferred = *result.deferred_targets;
			Require(deferred.primary.size() <= options.max_workspace_bytes / ROW_TARGET_FIXED_BYTES &&
			            deferred.key_bytes <= options.max_workspace_bytes / 4,
			        "Deferred target source exceeds workspace");
			keep = Add(keep, deferred.primary.size() * ROW_TARGET_FIXED_BYTES, options.max_workspace_bytes);
			keep = Add(keep, deferred.key_bytes * 4, options.max_workspace_bytes);
		}
		Require(keep <= charge->bytes(), "Scan retained output exceeds admitted page");
		if (prepared) {
			prepared_page->sources.reset();
		}
		if (preparation && page && page->offset < page->batch.data.size()) {
			const auto extra_rows = count - selection->size();
			const auto width = MaxValue<idx_t>(columns.size() + idx_t(targets), 1) * 256;
			if (extra_rows <= maximum / width) {
				const auto extra = extra_rows * width;
				if (!extra || charge->tryGrow(extra, {}).isOk()) {
					late_page = std::move(preparation);
				}
			}
		}
		if (!full_page && late_page) {
			// Copied output can detach only while the conservative full source floor remains covered.
			if (keep <= charge->bytes() && late_page->source_floor <= charge->bytes() - keep) {
				auto detached = std::make_shared<migration::storage_common::WorkspaceMemoryReservation>();
				Require(charge->transferTo(*detached, keep).isOk(), "Invalid late output lease transfer");
				result.state->owner = std::move(detached);
			} else {
				late_page->source_floor = MaxValue(late_page->source_floor, idx_t(charge->bytes()));
				result.state->owner = charge;
			}
		} else {
			preparation.reset();
			if (keep < charge->bytes()) {
				Require(charge->shrink(charge->bytes() - keep).isOk(), "Invalid retained scan charge");
			}
			result.state->owner = charge;
		}
		for (auto &column : result.data.data) {
			result.Pin(column);
		}
		if (page_charge) {
			*page_charge = charge;
		}
		Check();
		return result;
	}
	std::optional<StorageReadBatch> Step(const vector<uint32_t> &columns, bool targets,
	                                     optional_ptr<vector<uint32_t>> ordinals, bool prepare_only = false) {
		std::optional<PageSynopses> skipped;
		bool previous_skipped = false;
		unique_ptr<FileHandle> opened;
		for (;;) {
			Check();
			if (page && page->offset == page->batch.data.size()) {
				first = page->first + page->count;
				next_page = page->ordinal + 1;
				late_page.reset();
				page.reset();
				page_ordinals_charge.reset();
			}
			if (!page) {
				if (group && first == group->row_count) {
					skipped.reset();
					previous_skipped = false;
				}
				if (!Advance(opened)) {
					return std::nullopt;
				}
				const auto entry = migration::codec::FindGroupPage(*group, 0, next_page);
				Require(entry && entry->first_row_ordinal == first, "Scan range has no original primary page");
				if (entry->page_ordinal >= range.past_last_page_ordinal) {
					first = group->row_count;
					continue;
				}
				if (!prepared_page) {
					if (auto *m = Metrics()) {
						++m->pages_considered;
						m->candidate_rows += entry->row_count;
					}
					if (!MayRead(entry, skipped ? skipped->stream.get() : nullptr)) {
						if (auto *m = Metrics()) {
							++m->pages_skipped;
							m->rows_pruned += entry->row_count;
						}
						first += entry->row_count;
						++next_page;
						// Avoid an iterator seek for each isolated miss when pages alternate.
						if (previous_skipped && !skipped && predicate_ordinals.size() == 1 &&
						    next_page + 1 < MinValue<idx_t>(group->page_set_count, range.past_last_page_ordinal) &&
						    (!snapshot.state->overlay || snapshot.state->overlay->synopses.empty())) {
							skipped.emplace(*snapshot.state->core, table, tablet, group->row_group_id);
						}
						previous_skipped = true;
						continue;
					}
					previous_skipped = false;
					skipped.reset();
					// Release the synopsis iterator before probing the first surviving page.
					if (probe_delta) {
						probe_delta = false;
						ProbeDeltaRange();
					}
					if (auto *m = Metrics()) {
						m->candidate_rows_after_pruning += entry->row_count;
					}
					if (prepare_only) {
						const auto &schema = table_schema.get();
						const auto work = ReadPageWorkspaceBound(
						    schema, *group, first, read_columns, targets, entry->row_count, 1,
						    workspace->maximumWorkspaceMemoryBytes() - workspace->workspaceMemoryBytes());
						PreparedPage prepared;
						prepared.charge = ReserveCursor(workspace, work);
						prepared.sources = make_uniq<ReadDataCache>(prepared.charge, false);
						PrepareReadData(
						    *snapshot.state->core, snapshot.state->overlay.get(), schema, tablet, *group, first,
						    entry->row_count, read_columns, targets, *prepared.sources,
						    [&](idx_t bytes, idx_t rows) {
							    Check();
							    const auto growth = Add(rows * 512, bytes * 20, options.max_workspace_bytes);
							    const auto grown = prepared.charge->tryGrow(growth, workspace->context());
							    if (!grown.isOk()) {
								    throw OutOfMemoryException("Task Delta preflight exceeds workspace: %s",
								                               grown.message());
							    }
						    },
						    Metrics(), [&] { Check(); });
						prepared_page = std::move(prepared);
					}
				}
				if (prepare_only) {
					return std::nullopt;
				}
				auto loaded = make_uniq<Page>();
				loaded->first = entry->first_row_ordinal;
				loaded->count = entry->row_count;
				loaded->ordinal = entry->page_ordinal;
				CursorCharge ordinal_charge;
				std::optional<std::span<const uint32_t>> selected;
				// Ordinary all-visible reads already have a contiguous range and no ordinal consumer.
				if (ordinals || targets || prepared_page || read_columns.empty() || deleted->cardinality()) {
					ordinal_charge = ReserveCursor(workspace, (entry->row_count + 1ull) * sizeof(uint32_t) * 2);
					auto visible = deleted->SelectVisibleOrdinals(entry->first_row_ordinal, entry->row_count);
					Require(visible.ok(), "Invalid scan page visibility");
					loaded->ordinals = std::move(visible.value());
					selected = read_columns.empty() && !targets ? std::span<const uint32_t> {}
					                                            : std::span<const uint32_t>(loaded->ordinals);
				}
				loaded->batch = Read(*group, loaded->first, loaded->count, read_columns, targets, selected, true,
				                     &loaded->charge, std::move(opened));
				prepared_page.reset();
				if (read_columns.empty() && !targets) {
					loaded->batch.data.SetChildCardinality(loaded->ordinals.size());
				}
				if (auto *m = Metrics()) {
					m->visible_rows += loaded->batch.data.size();
				}
				FilterAndProject(*loaded, columns);
				if (auto *m = Metrics()) {
					m->matched_rows += loaded->batch.data.size();
				}
				// Ordinals belong to the cursor page; returned candidates copy their admitted slice.
				page_ordinals_charge = std::move(ordinal_charge);
				page = std::move(loaded);
				if (!page->batch.data.size()) {
					continue;
				}
			}
			const auto &domain_options = snapshot.state->core->domain->options;
			const auto &schema = table_schema.get();
			const auto width = ReadMetadataBytesPerRow(domain_options, schema.definition, columns, targets) +
			                   (ordinals ? sizeof(uint32_t) * 2 : 0);
			const auto capacity = domain_options.max_metadata_bytes / width;
			Require(capacity > 0, "Scan has no native metadata row capacity");
			auto count = MinValue<idx_t>(batch_rows, MinValue<idx_t>(capacity, page->batch.data.size() - page->offset));
			idx_t target_bytes = 0;
			if (targets) {
				target_bytes = page->batch.TargetPrefixBytes(
				    page->offset, count, Add(width, sizeof(string), domain_options.max_metadata_bytes),
				    domain_options.max_metadata_bytes);
			}
			const auto projected =
			    columns.size() -
			    idx_t(std::find(columns.begin(), columns.end(), schema.definition.primary_key_column) != columns.end());
			const auto bound =
			    Add(65536, Add((count + 1) * (projected + 1) * 16, target_bytes, options.max_workspace_bytes),
			        options.max_workspace_bytes);
			StorageReadBatch result;
			result.state = std::make_shared<StorageReadBatch::State>();
			try {
				result.state->owner = ReserveCursor(workspace, bound);
			} catch (const OutOfMemoryException &) {
				if (!late_page) {
					throw;
				}
				late_page.reset();
				result.state->owner = ReserveCursor(workspace, bound);
			}
			result.state->parent = page->batch.state;
			result.data.InitializeEmpty(page->batch.data.GetTypes());
			result.data.Reference(page->batch.data);
			result.data.Slice(page->offset, count);
			if (targets) {
				result.state->metadata = make_uniq<Reservation>(snapshot.state->core->domain->manager, target_bytes);
				// Transfer complete batches without retaining excess capacity from a filtered page.
				auto &deferred = page->batch.deferred_targets;
				const bool whole = !page->offset && count == page->batch.TargetCount();
				if (whole && deferred && deferred->ordinals.capacity() == count) {
					result.deferred_targets = std::move(deferred);
				} else if (deferred) {
					const auto &source = *deferred;
					auto primary = Vector::Ref(source.primary);
					if (page->offset || count != primary.size()) {
						primary.Slice(source.primary, page->offset, page->offset + count);
					}
					vector<uint32_t> locations(source.ordinals.begin() + page->offset,
					                           source.ordinals.begin() + page->offset + count);
					result.SetValidatedTargets(source.identity, source.location, std::move(primary),
					                           std::move(locations), target_bytes - count * (width + sizeof(string)));
				} else if (whole && page->batch.targets.capacity() == count) {
					result.targets = std::move(page->batch.targets);
				} else {
					// Each page slot is returned once; the batch takes ownership of its encoded key.
					auto begin = page->batch.targets.begin() + page->offset;
					result.targets.insert(result.targets.end(), std::make_move_iterator(begin),
					                      std::make_move_iterator(begin + count));
				}
			}
			if (ordinals) {
				ordinals->assign(page->ordinals.begin() + page->offset, page->ordinals.begin() + page->offset + count);
			}
			if (!page->offset) {
				result.metrics = page->batch.metrics;
			}
			for (auto &column : result.data.data) {
				result.Pin(column);
			}
			last_first = page->first;
			last_count = page->count;
			last_page = page->ordinal;
			Check();
			page->offset += count;
			if (auto *m = mode == Mode::STAGED ? nullptr : Metrics()) {
				m->returned_rows += count;
				++m->output_batches;
			}
			return result;
		}
	}
	StorageSnapshot snapshot;
	TableId table;
	TabletId tablet;
	// The cursor never changes its snapshot, table or tablet.
	uint64_t cursor_page_limit = 0;
	ReadRequestOptions options;
	reference<const StorageTableInfo> table_schema;
	std::shared_ptr<migration::WorkspaceLimit> workspace;
	CursorCharge control, group_charge, page_ordinals_charge;
	unique_ptr<Reservation> group_metadata;
	std::optional<migration::DeleteBitmap> deleted;
	unique_ptr<Page> page;
	std::optional<LatePage> late_page;
	std::optional<PreparedPage> prepared_page;
	std::optional<idx_t> reserved_task_peak;
	vector<uint32_t> output_columns, early_columns, projection, read_columns;
	vector<PredicateBinding> predicates;
	vector<uint32_t> predicate_ordinals;
	vector<uint8_t> page_probe_needed;
	bool probe_delta = false;
	DataChunk synopsis_values;
	std::array<uint8_t, synopsis::MAX_ENCODED_BYTES> synopsis_bytes {};
	bool allow_pruning = false;
	bool pruning_only = false;
	idx_t batch_rows = 0, first = 0, last_first = 0, last_count = 0;
	uint32_t next_page = 0, last_page = 0;
	ColumnScanRange range;
	RowGroupId after_group = 0;
	std::optional<StorageRowGroupInfo> group;
	std::shared_ptr<Candidate> pending;
	ScanPageToken token;
	Mode mode = Mode::UNSET;
	std::exception_ptr failure;
	bool include_targets = false, defer_row_targets = false, done = false, read_started = false;
};

ColumnScanCursor::ColumnScanCursor(unique_ptr<State> state) : state(std::move(state)) {
}
ColumnScanCursor::~ColumnScanCursor() = default;
idx_t ColumnScanCursor::TryCompactOutput(DataChunk &output) {
	auto &s = *state;
	s.Check();
	if (s.mode != State::Mode::ORDINARY || s.include_targets || !s.page || !s.page->charge ||
	    s.page->offset != s.page->batch.data.size() || output.size() >= s.page->count || !output.size() ||
	    std::none_of(output.data.begin(), output.data.end(),
	                 [](const Vector &column) { return column.GetType().id() == LogicalTypeId::VARCHAR; })) {
		return 0;
	}
	const auto limit = s.options.max_workspace_bytes;
	idx_t bound = Add(65536, (output.size() + 1) * output.ColumnCount() * 256, limit);
	for (auto &column : output.data) {
		const auto payload = ColumnPageDecodedSize(column, 0, output.size(), limit);
		Require(payload <= limit / 4, "Compact scan output exceeds workspace");
		bound = Add(bound, payload * 4, limit);
	}
	const auto source = s.page->charge->bytes();
	if (bound >= source || bound >= source - bound) {
		return 0;
	}
	try {
		auto owner = std::make_shared<StorageReadBatch::State>();
		owner->owner = ReserveCursor(s.workspace, bound);
		auto &manager = s.snapshot.state->core->domain->manager;
		owner->metadata = make_uniq<Reservation>(manager, bound);
		DataChunk compact;
		compact.Initialize(manager.GetBufferAllocator(), output.GetTypes(), MaxValue<idx_t>(output.size(), 1));
		for (idx_t column = 0; column < output.ColumnCount(); ++column) {
			VectorOperations::Copy(output.data[column], compact.data[column], output.size(), 0, 0);
			compact.data[column].AddAuxiliaryData(make_uniq<ReadOwnerHolder>(owner));
		}
		compact.SetChildCardinality(output.size());
		s.Check();
		output.Move(compact);
		return bound;
	} catch (const OutOfMemoryException &) {
		s.Check();
		return 0;
	}
}
const ScanReadMetrics *ColumnScanCursor::metrics() const {
	return state->metrics_state ? &*state->metrics_state : nullptr;
}
const vector<uint32_t> &ColumnScanCursor::projection() const {
	return state->projection;
}
std::optional<StorageReadBatch> ColumnScanCursor::Next() {
	auto &s = *state;
	try {
		s.Check();
		Require(s.mode != State::Mode::STAGED, "Cannot mix ordinary and staged scan APIs");
		s.mode = State::Mode::ORDINARY;
		s.read_started = true;
		return s.Step(s.output_columns, s.include_targets, nullptr);
	} catch (...) {
		s.Fail();
		throw;
	}
}
ColumnScanTaskPreparation ColumnScanCursor::PrepareFullPageTask() {
	auto &s = *state;
	if (s.failure) {
		std::rethrow_exception(s.failure);
	}
	const auto &range = s.range;
	Require(range.after_group_id != UINT32_MAX && range.through_group_id == range.after_group_id + 1 &&
	            range.first_page_ordinal != UINT32_MAX &&
	            range.past_last_page_ordinal == range.first_page_ordinal + 1 && !s.read_started &&
	            s.mode != State::Mode::STAGED,
	        "Task preparation requires an unread single Full page");
	try {
		s.Check();
		if (s.reserved_task_peak) {
			return {*s.reserved_task_peak, true};
		}
		s.mode = State::Mode::ORDINARY;
		s.Step(s.output_columns, s.include_targets, nullptr, true);
		if (s.done) {
			return {0, true};
		}
		Require(s.prepared_page && s.group, "Task preflight did not retain its page");
		const auto page = migration::codec::FindGroupPage(*s.group, 0, s.next_page);
		Require(page && page->first_row_ordinal == s.first, "Task page directory missing");
		const auto table = s.snapshot.Table(s.table);
		const auto &options = s.snapshot.state->core->domain->options;
		const auto width = ReadMetadataBytesPerRow(options, table.definition, s.output_columns, s.include_targets);
		const auto key_bytes = !table.definition.primary_key_column                           ? POSITION_PROOF_BYTES
		                       : table.definition.columns.front().type == LogicalType::BIGINT ? 8ULL
		                                                                                      : 1024ULL;
		const auto row_width = s.include_targets ? width + sizeof(string) + key_bytes : width;
		const auto capacity = MinValue<idx_t>(s.batch_rows, options.max_metadata_bytes / row_width);
		if (!capacity) {
			return {UINT64_MAX, false};
		}
		const auto rows = uint64_t(page->row_count), batches = (rows + capacity - 1) / capacity;
		const auto projected =
		    s.output_columns.size() - idx_t(std::find(s.output_columns.begin(), s.output_columns.end(),
		                                              table.definition.primary_key_column) != s.output_columns.end());
		migration::storage_common::WorkspaceMemoryReservationBuilder bound(s.workspace, false);
		bound.addBytes(s.workspace->workspaceMemoryBytes());
		bound.addItems(rows + 1, sizeof(uint32_t) * 2);
		bound.addItems(batches, 65536);
		bound.addItems(rows + batches, (projected + 1) * 16);
		if (s.include_targets) {
			bound.addItems(rows, row_width);
		}
		if (!bound.addBytes(0).isOk()) {
			return {UINT64_MAX, false};
		}
		const auto peak = bound.estimatedBytes();
		if (peak > s.workspace->maximumWorkspaceMemoryBytes()) {
			return {peak, false};
		}
		const auto status = s.workspace->tryReserveCapacity(peak);
		if (!status.isOk()) {
			s.Check();
			if (status.error() == migration::storage_common::StorageError::kNoSpace ||
			    status.error() == migration::storage_common::StorageError::kBackpressure) {
				return {peak, false};
			}
			throw InvalidInputException("Invalid task capacity conversion: %s", status.message());
		}
		s.reserved_task_peak = peak;
		return {peak, true};
	} catch (...) {
		s.Fail();
		throw;
	}
}

std::optional<ScanCandidateBatch> ColumnScanCursor::NextCandidates() {
	auto &s = *state;
	try {
		s.Check();
		Require(!s.defer_row_targets, "Deferred target material is available only to ordinary scans");
		Require(s.mode != State::Mode::ORDINARY && !s.pending, "Candidate requires its previous token consumed");
		if (s.mode == State::Mode::UNSET) {
			std::random_device entropy;
			for (auto &byte : s.token.authority) {
				byte = std::byte(entropy() & 0xff);
			}
			s.mode = State::Mode::STAGED;
			s.BuildReadProjection(s.early_columns);
			if (auto *m = s.Metrics()) {
				m->stages.emplace();
			}
		}
		State::DataPhase phase(s.Metrics(), false);
		auto pending = std::make_shared<State::Candidate>();
		auto batch = s.Step(s.early_columns, false, &pending->ordinals);
		if (!batch) {
			return std::nullopt;
		}
		Require(s.token.sequence != UINT64_MAX && s.group->row_group_id <= UINT32_MAX,
		        "Invalid scan candidate identity");
		++s.token.sequence;
		s.token.group_id = uint32_t(s.group->row_group_id);
		s.token.page_ordinal = s.last_page;
		pending->token = s.token;
		pending->first = s.last_first;
		pending->count = s.last_count;
		pending->batch = std::move(*batch);
		ScanCandidateBatch result;
		result.owner = pending;
		result.token = pending->token;
		result.early.state = pending->batch.state;
		result.early.data.InitializeEmpty(pending->batch.data.GetTypes());
		result.early.data.Reference(pending->batch.data);
		result.early.metrics = pending->batch.metrics;
		result.row_ordinals = pending->ordinals;
		s.pending = std::move(pending);
		if (auto *m = s.Metrics()) {
			++m->stages->candidate_batches;
			m->stages->candidate_rows += result.early.data.size();
		}
		return result;
	} catch (...) {
		s.Fail();
		throw;
	}
}
StorageReadBatch ColumnScanCursor::ReadSelected(const ScanPageToken &token, std::span<const uint32_t> selection) {
	auto &s = *state;
	try {
		s.Check();
		Require(s.pending && s.pending->token == token, "Scan token is not pending on this cursor");
		for (idx_t i = 0; i < selection.size(); ++i) {
			Require((!i || selection[i - 1] < selection[i]) &&
			            std::binary_search(s.pending->ordinals.begin(), s.pending->ordinals.end(), selection[i]),
			        "Selection is not an ordered candidate subset");
		}
		State::DataPhase phase(s.Metrics(), true);
		if (selection.empty()) {
			if (auto *m = s.Metrics()) {
				++m->stages->selected_batches;
				++m->stages->empty_selections;
			}
			s.pending.reset();
			return StorageReadBatch {};
		}
		struct SelectedOwner {
			CursorCharge charge;
			std::shared_ptr<State::Candidate> early;
			StorageReadBatch late;
		};
		auto owner = std::make_shared<SelectedOwner>();
		owner->early = s.pending;
		idx_t output_bound = Add(65536,
		                         (s.pending->batch.data.size() + selection.size() + 1) *
		                             MaxValue<idx_t>(s.output_columns.size(), 1) * 256,
		                         s.options.max_workspace_bytes);
		for (auto &column : s.pending->batch.data.data) {
			const auto payload =
			    ColumnPageDecodedSize(column, 0, s.pending->batch.data.size(), s.options.max_workspace_bytes);
			Require(payload <= s.options.max_workspace_bytes / 4, "Selected early output exceeds workspace");
			output_bound = Add(output_bound, payload * 4, s.options.max_workspace_bytes);
		}
		owner->charge = ReserveCursor(s.workspace, output_bound);
		vector<uint32_t> late_columns;
		for (auto id : s.output_columns) {
			if (std::find(s.early_columns.begin(), s.early_columns.end(), id) == s.early_columns.end()) {
				late_columns.push_back(id);
			}
		}
		if (!late_columns.empty() || s.include_targets) {
			owner->late =
			    s.Read(*s.group, s.pending->first, s.pending->count, late_columns, s.include_targets, selection);
		}
		SelectionVector packed(selection.size());
		for (idx_t row = 0; row < selection.size(); ++row) {
			packed.set_index(
			    row, idx_t(std::lower_bound(s.pending->ordinals.begin(), s.pending->ordinals.end(), selection[row]) -
			               s.pending->ordinals.begin()));
		}
		vector<LogicalType> types;
		const auto schema = s.snapshot.Table(s.table);
		for (auto id : s.output_columns) {
			const auto column = std::find_if(schema.definition.columns.begin(), schema.definition.columns.end(),
			                                 [&](const StorageColumn &column) { return column.column_id == id; });
			types.push_back(column->type);
		}
		StorageReadBatch result;
		result.state = std::make_shared<StorageReadBatch::State>();
		result.state->owner = owner->charge;
		result.state->parent = owner->late.state;
		result.data.InitializeEmpty(types);
		for (idx_t column = 0; column < s.output_columns.size(); ++column) {
			auto early = std::find(s.early_columns.begin(), s.early_columns.end(), s.output_columns[column]);
			if (early != s.early_columns.end()) {
				auto slice = Vector::Ref(s.pending->batch.data.data[early - s.early_columns.begin()]);
				slice.Slice(packed, selection.size());
				result.data.data[column].Reference(slice);
			} else {
				const auto late = std::find(late_columns.begin(), late_columns.end(), s.output_columns[column]) -
				                  late_columns.begin();
				result.data.data[column].Reference(owner->late.data.data[late]);
			}
		}
		result.data.SetChildCardinality(selection.size());
		result.targets = std::move(owner->late.targets);
		result.metrics = owner->late.metrics;
		for (auto &column : result.data.data) {
			result.Pin(column);
		}
		s.Check();
		if (auto *m = s.Metrics()) {
			m->returned_rows += result.data.size();
			++m->output_batches;
			++m->stages->selected_batches;
		}
		s.pending.reset();
		return result;
	} catch (...) {
		s.Fail();
		throw;
	}
}
unique_ptr<ColumnScanCursor> StorageSnapshot::OpenColumnScan(TableId table, TabletId tablet, const ScanReadPlan &plan,
                                                             const ReadRequestOptions &options,
                                                             bool include_targets) const {
	return OpenColumnScan(table, tablet, plan, options, {}, include_targets);
}
unique_ptr<ColumnScanCursor> StorageSnapshot::OpenColumnScan(
    TableId table, TabletId tablet, const ScanReadPlan &plan, const ReadRequestOptions &options,
    const ColumnScanRange &range, bool include_targets,
    const std::shared_ptr<migration::storage_common::WorkspaceMemoryAdmission> &shared_workspace) const {
	Profiler open_time;
	if (plan.collect_metrics) {
		open_time.Start();
	}
	if (options.stop_token.stop_requested()) {
		throw InterruptException("Storage scan cancelled");
	}
	Require(plan.batch_rows > 0 && options.max_workspace_bytes > 0 &&
	            options.max_workspace_bytes <= uint64_t(INT64_MAX),
	        "Invalid scan request limits");
	Require(!plan.defer_row_targets || include_targets, "Deferred scan targets require target output");
	Require(range.after_group_id <= range.through_group_id && range.first_page_ordinal <= range.past_last_page_ordinal,
	        "Invalid scan range");
	const auto schema = Table(table);
	Require(std::find(schema.definition.tablets.begin(), schema.definition.tablets.end(), tablet) !=
	            schema.definition.tablets.end(),
	        "Unknown scan tablet");
	auto validate = [&](const vector<uint32_t> &columns) {
		Require(columns.size() <= schema.definition.columns.size(), "Invalid scan projection");
		for (auto entry = columns.begin(); entry != columns.end(); ++entry) {
			Require(std::find(columns.begin(), entry, *entry) == entry &&
			            std::any_of(schema.definition.columns.begin(), schema.definition.columns.end(),
			                        [&](const StorageColumn &column) { return column.column_id == *entry; }),
			        "Invalid scan projection");
		}
	};
	validate(plan.output_columns);
	validate(plan.early_columns);
	for (const auto &predicate : plan.predicates) {
		ValidateScanPredicate(schema.definition, predicate);
	}
	auto cursor = unique_ptr<ColumnScanCursor>(
	    new ColumnScanCursor(make_uniq<ColumnScanCursor::State>(*this, table, tablet, options, shared_workspace)));
	auto &s = *cursor->state;
	s.control = ReserveCursor(s.workspace, 65536);
	const auto limit = options.max_workspace_bytes;
	const auto extra =
	    Add(schema.definition.columns.size(), Add(plan.output_columns.size(), plan.early_columns.size(), limit), limit);
	Require(extra <= limit / 256 && s.control->tryGrow(extra * 256, {}).isOk(), "Scan schema exceeds workspace");
	idx_t predicate_bytes = 0;
	const auto width = sizeof(ColumnScanCursor::State::PredicateBinding) + 256;
	Require(plan.predicates.size() <= limit / width, "Scan predicates exceed workspace");
	predicate_bytes = plan.predicates.size() * width;
	for (const auto &predicate : plan.predicates) {
		if (predicate.value && predicate.value->type().id() == LogicalTypeId::VARCHAR) {
			const auto bytes = StringValue::Get(*predicate.value).size();
			Require(bytes <= limit / 2, "Scan predicate scalar exceeds workspace");
			predicate_bytes = Add(predicate_bytes, bytes * 2, limit);
		}
	}
	Require(!predicate_bytes || s.control->tryGrow(predicate_bytes, {}).isOk(), "Scan predicates exceed workspace");
	s.output_columns = plan.output_columns;
	if (s.output_columns.empty() && plan.project_all_when_empty) {
		for (const auto &column : schema.definition.columns) {
			s.output_columns.push_back(column.column_id);
		}
	}
	s.early_columns = plan.early_columns;
	s.allow_pruning = plan.allow_pruning;
	s.pruning_only = plan.pruning_only;
	if (s.allow_pruning && !plan.predicates.empty()) {
		Require(s.control->tryGrow(16384, {}).isOk(), "Scan synopsis exceeds workspace");
	}
	s.predicates.reserve(plan.predicates.size());
	for (const auto &predicate : plan.predicates) {
		const auto column =
		    std::find_if(schema.definition.columns.begin(), schema.definition.columns.end(),
		                 [&](const StorageColumn &column) { return column.column_id == predicate.column_id; });
		const bool validate_source = std::none_of(s.predicates.begin(), s.predicates.end(), [&](const auto &binding) {
			return binding.predicate.column_id == predicate.column_id;
		});
		s.predicates.push_back({*column, predicate, false, validate_source});
		if (s.allow_pruning && validate_source) {
			s.predicate_ordinals.push_back(uint32_t(column - schema.definition.columns.begin()));
			s.page_probe_needed.push_back(1);
		}
	}
	s.BuildReadProjection(s.output_columns);
	for (auto id : s.output_columns) {
		if (id != schema.definition.primary_key_column) {
			s.projection.push_back(id);
		}
	}
	s.range = range;
	s.after_group = range.after_group_id;
	s.done = range.after_group_id == range.through_group_id || range.first_page_ordinal == range.past_last_page_ordinal;
	s.batch_rows = plan.batch_rows;
	s.include_targets = include_targets;
	s.defer_row_targets = plan.defer_row_targets;
	if (plan.collect_metrics) {
		s.metrics_state.emplace().cursor_open_ns = open_time.ElapsedNanos();
	}
	return cursor;
}

StorageTransaction::StorageTransaction(StorageDomain &domain) : state(make_shared_ptr<State>()) {
	state->core = make_shared_ptr<TransactionCore>(domain.state->core);
}
StorageTransaction::StorageTransaction(StorageDomain &domain, TableId table, TabletId tablet, std::stop_token stop)
    : state(make_shared_ptr<State>()) {
	state->core = make_shared_ptr<TransactionCore>(domain.state->core, std::make_pair(table, tablet), stop);
	const auto definition = state->core->snapshot->Table(table).definition;
	Require(std::find(definition.tablets.begin(), definition.tablets.end(), tablet) != definition.tablets.end(),
	        "Unknown maintenance tablet");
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
	core.statement_base_bytes.clear();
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
		const auto encoded_size = Add(Add(42, BaseOverrideBytes(definition.base_storage), limit),
		                              Add(definition.columns.size() * 6, definition.tablets.size() * 8, limit), limit);
		const auto metadata_cost =
		    TableMetadataCost(encoded_size, definition.columns.size(), definition.tablets.size(), limit);
		// Admit decoded ownership before validation sets and private schema copies allocate.
		Add(metadata_cost, 256, limit);
		core.Charge(
		    Add(metadata_cost, definition.tablets.size() * 512, core.snapshot->domain->options.max_transaction_bytes));
		ValidateDefinition(definition);
		Require(definition.primary_key_column || core.snapshot->domain->positional_tables,
		        "Rocks table requires an explicit single-column primary key");
		ResolveBaseStoragePolicy(core.snapshot->domain->BaseStorageDefaults(), definition.base_storage);
		const auto id = core.snapshot->domain->Allocate(false);
		StorageTableInfo table {id, NextVersion(core.snapshot->descriptor.schema_version), 0, definition};
		core.pending.tables.emplace(id, std::move(table));
		core.pending.schema_changed = true;
		for (auto tablet : definition.tablets) {
			TabletMetadata head;
			head.group_max_rows = uint32_t(core.snapshot->domain->options.rowgroup_max_rows);
			head.group_max_bytes = core.snapshot->domain->options.rowgroup_max_bytes;
			head.page_max_bytes = core.snapshot->domain->options.base.max_page_bytes;
			head.bitmap_merge_max_operands = core.snapshot->domain->options.bitmap_merge_max_operands;
			head.bitmap_merge_max_bytes = core.snapshot->domain->options.bitmap_merge_max_bytes;
			head.delta_page_rows = core.snapshot->domain->options.delta_rows_per_range;
			core.pending.tablet_heads.emplace(std::make_pair(id, tablet), head);
		}
		return id;
	} catch (...) {
		core.Invalidate();
		throw;
	}
}
void StorageTransaction::SetBaseStoragePolicy(TableId table_id, const BaseStorageOverrides &overrides) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	core.CheckMutation();
	try {
		ResolveBaseStoragePolicy(core.snapshot->domain->BaseStorageDefaults(), overrides);
		auto table = core.Table(table_id, true);
		const auto limit = core.snapshot->domain->options.max_metadata_bytes;
		const auto bytes =
		    Add(Add(42, BaseOverrideBytes(overrides), limit),
		        Add(table.definition.columns.size() * 6, table.definition.tablets.size() * 8, limit), limit);
		core.Charge(TableMetadataCost(bytes, table.definition.columns.size(), table.definition.tablets.size(), limit));
		table.definition.base_storage = overrides;
		core.pending.tables.insert_or_assign(table_id, std::move(table));
	} catch (...) {
		core.Invalidate();
		throw;
	}
}

void StorageTransaction::SetBitmapMergeLimits(TableId table_id, TabletId tablet, uint32_t max_operands,
                                              uint64_t max_bytes) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	core.CheckMutation();
	try {
		auto table = core.Table(table_id, true);
		const auto &definition = table.definition;
		Require(std::find(definition.tablets.begin(), definition.tablets.end(), tablet) != definition.tablets.end(),
		        "Unknown bitmap policy tablet");
		const auto limit = core.snapshot->domain->options.max_metadata_bytes;
		const auto bytes = Add(Add(42, BaseOverrideBytes(definition.base_storage), limit),
		                       Add(definition.columns.size() * 6, definition.tablets.size() * 8, limit), limit);
		core.Charge(TableMetadataCost(bytes, definition.columns.size(), definition.tablets.size(), limit));
		core.TouchTablet(table_id, tablet);
		auto &head = core.pending.tablet_heads.at({table_id, tablet});
		head.bitmap_merge_max_operands = max_operands;
		head.bitmap_merge_max_bytes = max_bytes;
		core.pending.tables.insert_or_assign(table_id, std::move(table));
	} catch (...) {
		core.Invalidate();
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
		core.Invalidate();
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
		core.Invalidate();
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
		core.Invalidate();
		throw;
	}
}
void StorageTransaction::FinishStatement() {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	core.CheckStatement();
	try {
		FinishInsertSources(core);
		core.statement_base_bytes.clear();
		for (const auto &tablet : core.pending.tablet_publications) {
			auto &head = core.pending.tablet_heads.at(tablet);
			Require(head.publication_revision != UINT64_MAX, "Tablet publication revision capacity exceeded");
			++head.publication_revision;
		}
		core.finished.Merge(core.pending);
		core.statement = false;
	} catch (...) {
		core.Invalidate();
		throw;
	}
}
void StorageTransaction::AbortStatement() {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	core.CheckStatement();
	core.pending = {};
	core.statement_base_bytes.clear();
	if (core.compaction_options && core.finished.Empty()) {
		try {
			const auto limit = core.snapshot->domain->options.max_transaction_bytes;
			Require(core.unpublished_bases.size() <= limit / TransactionCore::BASE_CREATION_METADATA_BYTES,
			        "Aborted Base ownership exceeds transaction budget");
			const auto retained = core.unpublished_bases.size() * TransactionCore::BASE_CREATION_METADATA_BYTES;
			shared_ptr<Reservation> bookkeeping;
			if (retained) {
				bookkeeping = make_shared_ptr<Reservation>(core.snapshot->domain->manager, limit);
				bookkeeping->Take(retained);
			}
			core.compaction_options.reset();
			core.reservation = std::move(bookkeeping);
			core.logical_bytes = retained;
			core.private_base_bytes = 0;
		} catch (...) {
			core.Invalidate();
			throw;
		}
	}
	core.statement = false;
}
bool StorageTransaction::HasWrites() const {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	return state->core->operation_request.has_value() || !state->core->finished.Empty() ||
	       !state->core->pending.Empty();
}
bool StorageTransaction::MaintenanceContended() const {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	return state->core->maintenance_contended;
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
		core.Invalidate();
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
		if (!entry.pending) {
			result.push_back(entry.reference);
		}
	}
	for (auto entries : {&state->core->finished.bases}) {
		const auto found = entries->find(coordinate);
		if (found != entries->end()) {
			for (const auto &entry : found->second) {
				if (!entry.pending) {
					result.push_back(entry.reference);
				}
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
	result.state = std::make_shared<StorageReadBatch::State>();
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
	Require(definition.primary_key_column, "Primary lookup requires a primary key");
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
CompactionStats StorageTransaction::StageNextCompaction(TableId table, TabletId tablet,
                                                        const CompactionOptions &options) {
	return StageNextCompactionInternal(table, tablet, options, nullptr);
}

CompactionStats StorageTransaction::StageNextCompactionInternal(TableId table, TabletId tablet,
                                                                const CompactionOptions &options,
                                                                optional_ptr<SparseDeleteWaits> waits) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	try {
		core.CheckMutation();
		Require(core.finished.Empty() && core.pending.Empty(), "Maintenance cannot mix with user writes");
		CheckDiscoveryOptions({options.max_workspace_bytes, options.stop_token});
		Require(options.max_groups && options.max_groups_examined && options.rewrite_batch_rows &&
		            options.max_input_bytes && options.max_write_batch_bytes && options.max_output_bytes &&
		            options.max_workspace_bytes > 65536,
		        "Invalid bounded compaction limits");
		Require(options.mode == CompactionMode::kAutomatic || options.mode == CompactionMode::kRewriteRows,
		        "Invalid original compaction mode");
		{
			const auto definition = core.Table(table).definition;
			Require(std::find(definition.tablets.begin(), definition.tablets.end(), tablet) != definition.tablets.end(),
			        "Unknown storage tablet");
		}
		const auto head = core.Head(table, tablet);
		CompactionStats total;
		total.next_group_id = options.after_group_id;
		total.through_group_id = MinValue(options.through_group_id, head.next_group_id - 1);
		if (total.next_group_id >= total.through_group_id) {
			return total;
		}
		auto &domain = *core.snapshot->domain;
		const auto prefix = Key(KeyDomain::ROW_GROUP_INDEX, domain.catalog, table, tablet);
		const auto upper = RowGroupKey(domain.catalog, table, tablet, uint64_t(total.through_group_id) + 1);
		while (total.groups_examined < options.max_groups_examined && total.input_bytes < options.max_input_bytes) {
			std::optional<uint32_t> group;
			{
				KeyRange range {RowGroupKey(domain.catalog, table, tablet, uint64_t(total.next_group_id) + 1), upper};
				DiscoveryScan scan(core.snapshot, {65536, options.stop_token}, std::move(range));
				group = scan.NextKey<uint32_t>([&](const SnapshotCore &, std::string_view key) {
					Require(key.size() == prefix.size() + 8 && key.substr(0, prefix.size()) == prefix,
					        "Invalid compaction rowgroup key");
					const auto id = ReadNumber(key.substr(prefix.size()));
					Require(id > total.next_group_id && id <= total.through_group_id && id < UINT32_MAX,
					        "Invalid compaction rowgroup coordinate");
					return uint32_t(id);
				});
				total.has_more = scan.HasMore();
			}
			if (!group) {
				break;
			}
			auto slice = options;
			slice.max_groups = 1;
			slice.max_input_bytes -= total.input_bytes;
			CompactionStats result;
			try {
				const RowGroupId source = *group;
				result =
				    StageCompactionData(core, table, tablet, std::span<const RowGroupId>(&source, 1), slice, waits);
			} catch (const CompactionInputCapacityException &) {
				if (!total.groups_examined) {
					throw;
				}
				total.has_more = true;
				return total;
			}
			total.input_bytes += result.input_bytes;
			++total.groups_examined;
			total.next_group_id = *group;
			total.groups_compacted = result.groups_compacted;
			total.groups_retired = result.groups_retired;
			total.column_folds = result.column_folds;
			total.row_rewrites = result.row_rewrites;
			total.input_rows = result.input_rows;
			total.output_rows = result.output_rows;
			if (result.groups_compacted) {
				core.compaction_options = options;
				break;
			}
			if (!total.has_more) {
				break;
			}
		}
		return total;
	} catch (...) {
		core.Invalidate();
		throw;
	}
}

CompactionStats StorageTransaction::StageCompaction(TableId table, TabletId tablet, RowGroupId row_group,
                                                    const CompactionOptions &options) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	try {
		return StageCompactionData(core, table, tablet, row_group, options);
	} catch (...) {
		core.Invalidate();
		throw;
	}
}

CompactionStats StorageTransaction::StageCompaction(TableId table, TabletId tablet, std::span<const RowGroupId> groups,
                                                    const CompactionOptions &options) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	try {
		Require(options.mode == CompactionMode::kRewriteRows, "Explicit RG merge requires row rewrite mode");
		return StageCompactionData(core, table, tablet, groups, options);
	} catch (...) {
		core.Invalidate();
		throw;
	}
}

namespace {
BaseFlushStats SelectBaseFlush(StorageTransaction &owner, TransactionCore &core, TableId table, TabletId tablet,
                               const CompactionOptions &options, bool include_active, bool only_due) {
	std::lock_guard<std::recursive_mutex> operation_guard(core.operation_gate);
	try {
		core.CheckMutation();
		Require(core.finished.Empty() && core.pending.Empty(), "Base flush cannot mix with other writes");
		StorageSnapshot view(owner);
		auto cursor = view.OpenPendingBaseScan(table, tablet, {options.max_workspace_bytes, options.stop_token},
		                                       options.after_group_id);
		return StageSelectedBaseFlushData(core, table, tablet, std::move(cursor), options, include_active, only_due);
	} catch (...) {
		core.Invalidate();
		throw;
	}
}
} // namespace

BaseFlushStats StorageTransaction::StageDueBaseFlush(TableId table, TabletId tablet, const CompactionOptions &options) {
	return SelectBaseFlush(*this, *state->core, table, tablet, options, false, true);
}

BaseFlushStats StorageTransaction::StageBaseFlush(TableId table, TabletId tablet, const CompactionOptions &options,
                                                  bool include_active) {
	return SelectBaseFlush(*this, *state->core, table, tablet, options, include_active, false);
}

BaseFlushStats StorageTransaction::StageBaseFlush(TableId table, TabletId tablet, RowGroupId row_group,
                                                  const CompactionOptions &options) {
	return StageBaseFlush(table, tablet, std::span<const RowGroupId>(&row_group, 1), options);
}
BaseFlushStats StorageTransaction::StageBaseFlush(TableId table, TabletId tablet,
                                                  std::span<const RowGroupId> row_groups,
                                                  const CompactionOptions &options) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	try {
		return StageBaseFlushData(core, table, tablet, row_groups, options);
	} catch (...) {
		core.Invalidate();
		throw;
	}
}

BaseFlushStats StorageTransaction::StageBaseRelocation(TableId table, TabletId tablet,
                                                       std::span<const RowGroupId> row_groups,
                                                       const CompactionOptions &options) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	try {
		return StageBaseRelocationData(core, table, tablet, row_groups, options);
	} catch (...) {
		core.Invalidate();
		throw;
	}
}

BaseFlushStats StorageTransaction::StageDueBaseRelocation(TableId table_id, TabletId tablet,
                                                          const CompactionOptions &limits, BaseFileLevel level,
                                                          ObjectId after) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	try {
		core.CheckMutation();
		Require(core.finished.Empty() && core.pending.Empty(), "Base maintenance cannot mix with other writes");
		Require(limits.mode == CompactionMode::kAutomatic && limits.max_groups && limits.max_groups_examined &&
		            limits.max_file_groups_examined.value_or(limits.max_groups_examined) && limits.max_input_bytes &&
		            limits.max_workspace_bytes > 131072 && limits.max_workspace_bytes <= uint64_t(INT64_MAX),
		        "Invalid Base aggregation limits");
		CheckL0Scope(table_id, tablet);
		auto stop = [&] {
			if (limits.stop_token.stop_requested()) {
				throw InterruptException("Base aggregation cancelled");
			}
		};
		stop();
		Require(level == BaseFileLevel::L0 || level == BaseFileLevel::L1, "Invalid Base aggregation level");
		const bool l1 = level == BaseFileLevel::L1;
		auto &domain = *core.snapshot->domain;
		StorageSnapshot view(*this);
		BaseFlushStats stats;
		const auto usage = ReadLevelBaseUsage(*core.snapshot, table_id, tablet, level);
		if (usage.files < 2) {
			return stats;
		}
		{
			rocksdb::PinnableSlice table;
			const auto status = domain.db->Get(core.snapshot->Reads(), domain.db->DefaultColumnFamily(),
			                                   Key(KeyDomain::TABLE_METADATA, domain.catalog, table_id), &table);
			if (status.IsNotFound()) {
				return stats;
			}
			CheckRead(status);
		}
		const auto table = core.snapshot->Table(table_id);
		const auto policy = ResolveBaseStoragePolicy(domain.BaseStorageDefaults(), table.definition.base_storage);
		const auto now = domain.env->NowMicros() / 1000;
		Require(now > 0 && now <= uint64_t(INT64_MAX), "Invalid Base aggregation clock");
		auto input = [&](uint64_t bytes) {
			stats.input_bytes = Add(stats.input_bytes, bytes, limits.max_input_bytes);
		};
		auto file_input = [&](const BaseFileState &file) {
			input(6 + EncodeBaseReferences({file.reference, file.tablet, file.references, file.level, file.commit_ms})
			              .size());
		};
		const auto target = l1 ? policy.l1_target_bytes : policy.l0_merge_min_bytes;
		const bool size_due = usage.bytes >= target;
		bool due = size_due;
		if (!due && !l1) {
			auto files = view.OpenBaseFileScan(table_id, tablet, level, {65536, limits.stop_token}, after);
			for (uint32_t examined = 0; examined < limits.max_groups_examined; ++examined) {
				stop();
				const auto file = files->Next();
				if (!file) {
					break;
				}
				file_input(*file);
				if (now >= file->commit_ms && now - file->commit_ms >= policy.l0_merge_wait_ms) {
					due = true;
					break;
				}
			}
		}
		if (!due) {
			return stats;
		}
		const auto selection_bytes = Add(2048, uint64_t(limits.max_groups) * 128, limits.max_workspace_bytes);
		const auto fixed = Add(selection_bytes, 131072, limits.max_workspace_bytes);
		Require(fixed < limits.max_workspace_bytes, "Base selection has no directory workspace");
		Reservation selection(domain.manager, selection_bytes);
		Reservation scratch(domain.manager, MinValue<uint64_t>(domain.options.max_metadata_bytes,
		                                                       (limits.max_workspace_bytes - fixed) / 2));
		const auto root_workspace = limits.max_workspace_bytes - selection_bytes - scratch.bytes - 65536;
		vector<RowGroupId> groups;
		groups.reserve(limits.max_groups);
		uint64_t selected_files = 0, selected_bytes = 0;
		bool rejected = false, selected_due = size_due;
		auto files = view.OpenBaseFileScan(table_id, tablet, level, {65536, limits.stop_token}, after);
		for (uint32_t examined = 0; examined < limits.max_groups_examined; ++examined) {
			stop();
			const auto file = files->Next();
			if (!file) {
				break;
			}
			file_input(*file);
			if (l1) {
				if (file->reference.file_size >= target) {
					continue;
				}
				StatsOptions inspection;
				inspection.max_groups = limits.max_file_groups_examined.value_or(limits.max_groups_examined);
				inspection.max_input_bytes = limits.max_input_bytes - stats.input_bytes;
				inspection.max_workspace_bytes = root_workspace;
				inspection.stop_token = limits.stop_token;
				const auto footprint = view.GetBaseFileFragmentation(file->reference, tablet, inspection);
				input(footprint.input_bytes);
				if (footprint.dead_bytes) {
					continue;
				}
			}
			if (selected_bytes > limits.max_input_bytes - stats.input_bytes ||
			    file->reference.file_size > limits.max_input_bytes - stats.input_bytes - selected_bytes) {
				rejected = true;
				if (selected_files >= 2) {
					break;
				}
				continue;
			}
			Require(stats.input_bytes < limits.max_input_bytes, "Base selection exhausted input budget");
			auto roots = view.OpenBaseFileRowGroups(file->reference, tablet, {root_workspace, limits.stop_token},
			                                        limits.max_input_bytes - stats.input_bytes);
			input(roots->Metrics().metadata_bytes);
			uint64_t references = 0;
			const auto previous = groups.size();
			uint32_t physical = 0;
			bool exceeded = false;
			while (const auto group = roots->Next()) {
				stop();
				if (physical == limits.max_file_groups_examined.value_or(limits.max_groups_examined)) {
					exceeded = true;
					break;
				}
				++physical;
				stats.groups_examined = uint32_t(Add(stats.groups_examined, 1, UINT32_MAX));
				const auto count = CountFileReferences(*core.snapshot, file->reference, tablet, *group, scratch.bytes,
				                                       limits.max_input_bytes, limits.stop_token, stats.input_bytes);
				references = Add(references, count, UINT64_MAX - 1);
				if (count && std::find(groups.begin(), groups.end(), *group) == groups.end()) {
					if (groups.size() == limits.max_groups) {
						exceeded = true;
						break;
					}
					groups.push_back(*group);
				}
			}
			if (exceeded) {
				groups.resize(previous);
				rejected = true;
				if (selected_files >= 2) {
					break;
				}
				continue;
			}
			Require(references == file->references && references > 0, "Base file current reference proof disagrees");
			selected_bytes = Add(selected_bytes, file->reference.file_size, limits.max_input_bytes);
			++selected_files;
			selected_due =
			    selected_due || (!l1 && now >= file->commit_ms && now - file->commit_ms >= policy.l0_merge_wait_ms);
			if (l1 && selected_files >= 2 && selected_bytes >= target) {
				break;
			}
		}
		if (selected_files < 2) {
			Require(!rejected, "Complete Base files exceed task selection budget");
			return stats;
		}
		if ((l1 && selected_bytes < target) || !selected_due) {
			return stats;
		}
		files.reset();
		scratch.Resize(0);
		Require(stats.input_bytes < limits.max_input_bytes, "Base selection exhausted input budget");
		auto write_limits = limits;
		write_limits.max_input_bytes -= stats.input_bytes;
		write_limits.max_workspace_bytes -= selection_bytes;
		auto result = StageBaseRelocationData(core, table_id, tablet, groups, write_limits);
		result.input_bytes = Add(result.input_bytes, stats.input_bytes, limits.max_input_bytes);
		result.groups_examined = stats.groups_examined;
		return result;
	} catch (...) {
		core.Invalidate();
		throw;
	}
}

BaseFlushStats StorageTransaction::StageFragmentedBaseRelocation(const BaseFileRef &reference, TabletId tablet,
                                                                 const CompactionOptions &limits) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	try {
		core.CheckMutation();
		Require(core.finished.Empty() && core.pending.Empty(), "Base file maintenance cannot mix with other writes");
		Require(limits.mode == CompactionMode::kAutomatic && limits.max_groups && limits.max_groups_examined &&
		            limits.max_file_groups_examined.value_or(limits.max_groups_examined) && limits.max_input_bytes &&
		            limits.max_workspace_bytes > 65536 && limits.max_workspace_bytes <= uint64_t(INT64_MAX),
		        "Invalid fragmented Base relocation limits");
		if (limits.stop_token.stop_requested()) {
			throw InterruptException("Fragmented Base relocation cancelled");
		}
		StorageSnapshot view(*this);
		BaseFlushStats result;
		const auto file = view.GetBaseFileState(reference, tablet);
		if (!file || !file->references) {
			return result;
		}
		auto &domain = *core.snapshot->domain;
		{
			rocksdb::PinnableSlice table;
			const auto status =
			    domain.db->Get(core.snapshot->Reads(), domain.db->DefaultColumnFamily(),
			                   Key(KeyDomain::TABLE_METADATA, domain.catalog, reference.table_id), &table);
			if (status.IsNotFound()) {
				return result;
			}
			CheckRead(status);
		}
		const auto table = core.snapshot->Table(reference.table_id);
		const auto policy = ResolveBaseStoragePolicy(domain.BaseStorageDefaults(), table.definition.base_storage);
		if (reference.file_size < policy.fragmentation_min_bytes) {
			return result;
		}
		StatsOptions inspection;
		inspection.max_groups = limits.max_file_groups_examined.value_or(limits.max_groups_examined);
		inspection.max_input_bytes = limits.max_input_bytes;
		inspection.max_workspace_bytes = limits.max_workspace_bytes;
		inspection.stop_token = limits.stop_token;
		const auto footprint = view.GetBaseFileFragmentation(reference, tablet, inspection);
		result.input_bytes = footprint.input_bytes;
		const auto required = (footprint.file_bytes / 100) * policy.fragmentation_percent +
		                      ((footprint.file_bytes % 100) * policy.fragmentation_percent + 99) / 100;
		if (!footprint.dead_bytes || footprint.dead_bytes < policy.fragmentation_min_bytes ||
		    footprint.dead_bytes < required) {
			return result;
		}
		Require(footprint.live_groups && footprint.live_groups <= limits.max_groups,
		        "Fragmented Base live RG selection exceeds task budget");
		const auto selection_bytes = Add(1024, footprint.live_groups * 128, limits.max_workspace_bytes);
		Require(limits.max_workspace_bytes - selection_bytes > 65536,
		        "Fragmented Base selection has no metadata workspace");
		Reservation selection(domain.manager, selection_bytes);
		Reservation scratch(domain.manager,
		                    MinValue<uint64_t>(domain.options.max_metadata_bytes,
		                                       (limits.max_workspace_bytes - selection_bytes - 65536) / 2));
		const auto fixed = Add(selection_bytes, scratch.bytes, limits.max_workspace_bytes);
		Require(limits.max_workspace_bytes - fixed > 65536, "Fragmented Base selection has no root workspace");
		Require(result.input_bytes < limits.max_input_bytes, "Fragmented Base metadata exhausted input budget");
		auto cursor =
		    view.OpenBaseFileRowGroups(reference, tablet, {limits.max_workspace_bytes - fixed, limits.stop_token},
		                               limits.max_input_bytes - result.input_bytes);
		result.input_bytes = Add(result.input_bytes, cursor->Metrics().metadata_bytes, limits.max_input_bytes);
		vector<RowGroupId> groups;
		groups.reserve(footprint.live_groups);
		uint64_t references = 0;
		while (const auto group = cursor->Next()) {
			if (limits.stop_token.stop_requested()) {
				throw InterruptException("Fragmented Base relocation cancelled");
			}
			const auto count = CountFileReferences(*core.snapshot, reference, tablet, *group, scratch.bytes,
			                                       limits.max_input_bytes, limits.stop_token, result.input_bytes);
			references = Add(references, count, UINT64_MAX - 1);
			if (count) {
				groups.push_back(*group);
			}
		}
		Require(groups.size() == footprint.live_groups && references == file->references,
		        "Fragmented Base selection reference proof changed");
		Require(result.input_bytes < limits.max_input_bytes, "Fragmented Base selection exhausted input budget");
		cursor.reset();
		scratch.Resize(0);
		auto write_limits = limits;
		write_limits.max_workspace_bytes -= selection_bytes;
		write_limits.max_input_bytes -= result.input_bytes;
		auto output = StageBaseRelocationData(core, reference.table_id, tablet, groups, write_limits);
		output.input_bytes = Add(output.input_bytes, result.input_bytes, limits.max_input_bytes);
		return output;
	} catch (...) {
		core.Invalidate();
		throw;
	}
}

namespace {
class ResourcePublicationPressure : public TransactionException {
public:
	ResourcePublicationPressure() : TransactionException("Storage resource hard watermark reached before WAL") {
	}
};
} // namespace
CommitOutcome StorageTransaction::Commit(PreparedCommit &prepared, std::stop_token stop_token,
                                         const std::function<void()> &interrupt_check) {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	auto &item = *prepared.state;
	Require(item.core.get() == state->core.get() && !item.consumed && !core.closed && core.prepared,
	        "Prepared commit does not belong to this active transaction");
	auto &domain = *core.snapshot->domain;
	struct MaintenanceCompletion {
		TransactionCore &core;
		~MaintenanceCompletion() {
			if (core.maintenance_guard) {
				core.closed = true;
				core.maintenance_guard.reset();
			}
		}
	} maintenance_completion {core};
	struct MaintenanceWait {
		TransactionCore &transaction;
		uint64_t count = 0;
		std::chrono::steady_clock::duration elapsed {};

		~MaintenanceWait() {
			if (!count) {
				return;
			}
			try {
				auto &db = transaction.snapshot->domain->manager.GetDatabase();
				DUCKDB_LOG_DEBUG(db, "Rocks maintenance wait transaction=%llu count=%llu wait_us=%lld", transaction.id,
				                 count, std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
			} catch (...) {
			}
		}
	} maintenance_wait {core};
	std::unique_lock<std::mutex> guard(domain.gate, std::defer_lock);
	std::stop_callback wake(stop_token, [&] { domain.pending_changed.notify_all(); });
	const auto reject = [&](const char *reason) {
		item.reason = reason;
		item.consumed = true;
		core.closed = true;
		return CommitOutcome {CommitState::REJECTED, core.id, 0};
	};
	const bool maintenance = core.compaction_options && !core.finished.compactions.empty();
	SnapshotDescriptor current {};
	uint64_t pending_before = 0, pending_bytes = 0;
	while (true) {
		if (stop_token.stop_requested()) {
			throw InterruptException("Storage commit cancelled");
		}
		if (interrupt_check) {
			interrupt_check();
		}
		if (!maintenance) {
			domain.EnsureDiskAccount();
		}
		guard.lock();
		Require(!domain.recovery, "Storage domain requires recovery");
		if (core.operation_request) {
			if (const auto receipt = ConfirmOperation(domain, *core.operation_request)) {
				item.consumed = true;
				core.closed = true;
				return *receipt;
			}
		}
		bool tablet_wait = false;
		for (auto &active : domain.maintenance_scopes) {
			const auto &scope = active.first;
			if (core.maintenance_guard && core.maintenance_guard->scope == scope) {
				continue;
			}
			const auto touches = [&](const auto &records) {
				const auto entry = records.lower_bound(RowGroupCoordinate {scope.first, scope.second, 0});
				return entry != records.end() && std::get<0>(entry->first) == scope.first &&
				       std::get<1>(entry->first) == scope.second;
			};
			tablet_wait = tablet_wait || core.finished.tablet_heads.count(scope) || touches(core.finished.row_groups) ||
			              touches(core.finished.bases) || touches(core.finished.compactions);
			for (const auto &fence : item.table_fences) {
				tablet_wait = tablet_wait || (fence.exclusive && fence.table == scope.first);
			}
			if (tablet_wait) {
				if (!core.maintenance_guard) {
					active.second = true;
				}
				break;
			}
		}
		if (tablet_wait) {
			const auto start = std::chrono::steady_clock::now();
			domain.pending_changed.wait_for(guard, std::chrono::milliseconds(25));
			maintenance_wait.elapsed += std::chrono::steady_clock::now() - start;
			++maintenance_wait.count;
			guard.unlock();
			continue;
		}
		if (core.compaction_options && core.compaction_options->stop_token.stop_requested()) {
			return reject("maintenance cancelled before publication");
		}
		current = DecodeSnapshot(domain.GetRequired({}, Key(KeyDomain::CATALOG, domain.catalog)));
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
			const auto latest = domain.Get({}, Key(KeyDomain::TABLE_METADATA, domain.catalog, entry.table));
			if (core.maintenance_guard && core.maintenance_guard->scope.first == entry.table && !entry.exclusive) {
				const auto original = core.snapshot->Table(entry.table);
				if (!latest) {
					return reject("maintenance table was dropped");
				}
				const auto current_table = domain.DecodeCatalogTable(*latest);
				if (current_table.schema_version != original.schema_version ||
				    !SameTableDefinition(current_table.definition, original.definition)) {
					return reject("maintenance table definition changed");
				}
			} else if (!latest || domain.DecodeCatalogTable(*latest).write_version != entry.version) {
				return reject("table write version changed");
			}
		}
		for (const auto &entry : item.manifest_fences) {
			const auto latest = domain.Get({}, entry.first);
			if ((latest ? ReadNumber(*latest) : 0) != entry.second) {
				return reject("row_group manifest changed");
			}
		}
		if (item.batch->HasPendingBytesChange()) {
			pending_before = DecodePendingBytes(domain.GetRequired({}, PendingBytesKey(domain.catalog)));
			Require(pending_before >= item.batch->PendingBytesRemoved(), "Pending byte counter underflow");
			pending_bytes =
			    Add(pending_before - item.batch->PendingBytesRemoved(), item.batch->PendingBytesAdded(), INT64_MAX);
			Require(pending_bytes <= pending_before ||
			            pending_bytes - pending_before < domain.native_resources->pending_node_hard_bytes(),
			        "One node pending payload reaches its hard limit");
		}
		std::optional<uint64_t> pending_table_bytes;
		if (core.maintenance_guard) {
			const auto table_before = DecodePendingBytes(
			    domain.GetRequired({}, PendingBytesKey(domain.catalog, core.maintenance_guard->scope.first)));
			Require(table_before >= item.batch->PendingBytesRemoved(), "Pending table byte counter underflow");
			pending_table_bytes =
			    Add(table_before - item.batch->PendingBytesRemoved(), item.batch->PendingBytesAdded(), INT64_MAX);
		}
		auto expansion = domain.native_resources->EstimateWrite(
		    item.batch->GetDataSize(), item.batch->Count(), item.batch->PayloadBytes(),
		    maintenance ? migration::NativeWriteKind::Maintenance : migration::NativeWriteKind::Ordinary);
		if (!expansion.ok()) {
			if (!maintenance && expansion.error().code == migration::ErrorCode::kCapacityExceeded) {
				try {
					const auto metrics = item.batch->Metrics();
					// Skip batches that cannot fit even without history-bearing puts and record charges.
					if (!item.batch->PayloadBytes() && metrics.retained_committed_delta_cells_min &&
					    metrics.possible_history_put_bytes <= metrics.serialized_bytes) {
						const auto residual = metrics.serialized_bytes - metrics.possible_history_put_bytes;
						if (domain.native_resources->EstimateWrite(residual, 0).ok()) {
							domain.delta_pressure.store(true, std::memory_order_relaxed);
						}
					}
					auto &logger = Logger::Get(domain.manager.GetDatabase());
					if (logger.ShouldLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG)) {
						logger.WriteLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG,
						                "Rocks admission transaction=%llu bytes=%llu payload=%llu mutations=%llu "
						                "delta_bytes=%llu retained_min=%llu possible_history_bytes=%llu",
						                core.id, metrics.serialized_bytes, item.batch->PayloadBytes(),
						                metrics.mutation_count, metrics.delta_put_bytes,
						                metrics.retained_committed_delta_cells_min, metrics.possible_history_put_bytes);
					}
				} catch (...) {
				}
			}
			throw InvalidInputException("Rocks native write capacity exceeded: %s", expansion.error().message);
		}
		const auto additional = expansion.value().host_bytes;
		const bool pending_wait = domain.PendingWriteMustWait(item.batch->PendingGrowths());
		const bool memory_wait =
		    !maintenance && domain.native_resources->MemoryWriteMustWait(domain.manager.GetUsedMemory(),
		                                                                 domain.manager.GetMaxMemory(), additional);
		const bool disk_wait = !maintenance && domain.DiskWriteMustWait();
		if (memory_wait) {
			const auto retained =
			    Add(Add(core.RetainedMemoryBytes(), item.buffer->bytes, UINT64_MAX), item.metadata->bytes, UINT64_MAX);
			Require(domain.native_resources->MemoryCanRecover(retained, domain.manager.GetMaxMemory(), additional),
			        "Storage write cannot reach memory recovery while retaining its prepared buffers");
		}
		if (!pending_wait && !memory_wait && !disk_wait &&
		    (!item.batch->HasPendingBytesChange() || domain.pending_account->TryAdmit(pending_bytes))) {
			struct PendingAdmission {
				DomainCore &domain;
				uint64_t before;
				bool active;
				bool submitted = false;
				~PendingAdmission() {
					if (active && (!submitted || !domain.recovery)) {
						domain.pending_account->Set(before);
					}
				}
			} pending_admission {domain, pending_before, item.batch->HasPendingBytesChange()};
			const auto version = NextVersion(current.commit_version);
			auto descriptor = current;
			descriptor.commit_version = version;
			descriptor.manifest_version = NextVersion(current.manifest_version);
			if (core.finished.schema_changed) {
				descriptor.schema_version = NextVersion(current.schema_version);
			}
			bool retry_pressure = false;
			auto unknown = [&]() {
				item.reason = "native WAL commit outcome is unknown";
				return CommitOutcome {CommitState::UNKNOWN, core.id, 0};
			};
			const auto faulted = [&] {
				return pending_admission.submitted
				           ? unknown()
				           : reject("storage domain requires recovery before native WAL submission");
			};
			try {
				const auto status = domain.Write(
				    *item.batch,
				    [&] {
					    if (!maintenance && (domain.DiskWriteMustWait() ||
					                         domain.native_resources->MemoryWriteMustWait(
					                             domain.manager.GetUsedMemory(), domain.manager.GetMaxMemory()))) {
						    throw ResourcePublicationPressure();
					    }
					    item.batch->PublishVersions(descriptor, domain.env->NowMicros() / 1000, pending_bytes,
					                                pending_table_bytes);
					    pending_admission.submitted = true;
					    item.consumed = true;
					    core.closed = true;
					    for (auto &entry : core.finished.bases) {
						    if (core.IsDropped(std::get<0>(entry.first))) {
							    continue;
						    }
						    for (auto &base : entry.second) {
							    if (base.prepared) {
								    base.prepared->Retain();
							    }
						    }
					    }
				    },
				    core.compaction_options && !core.finished.compactions.empty());
				if (!status.ok()) {
					return unknown();
				}
			} catch (const ResourcePublicationPressure &) {
				if (domain.recovery) {
					return faulted();
				}
				retry_pressure = true;
			} catch (...) {
				if (domain.recovery) {
					return faulted();
				}
				throw;
			}
			if (!retry_pressure) {
				if (item.batch->HasPendingBytesChange()) {
					domain.pending_account->Set(pending_bytes);
				}
				pending_admission.active = false;
				if (core.maintenance_guard) {
					const auto active = domain.maintenance_scopes.find(core.maintenance_guard->scope);
					core.maintenance_contended = active != domain.maintenance_scopes.end() && active->second;
				}
				return {CommitState::COMMITTED, core.id, version};
			}
		}
		domain.pending_changed.wait_for(guard, std::chrono::milliseconds(25));
		guard.unlock();
	}
}
void StorageTransaction::FinishRead() {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	core.CheckActive();
	Require(!core.statement && !HasWrites(), "Read-only completion cannot discard writes or an active statement");
	core.closed = true;
	core.maintenance_guard.reset();
}
void StorageTransaction::Rollback() noexcept {
	std::lock_guard<std::recursive_mutex> operation_guard(state->core->operation_gate);
	auto &core = *state->core;
	core.pending = {};
	core.finished = {};
	core.unpublished_bases.clear();
	core.reservation.reset();
	core.closed = true;
	core.maintenance_guard.reset();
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
		if (core.maintenance_guard) {
			const auto scope = core.maintenance_guard->scope;
			Require(core.compaction_options && !core.finished.compactions.empty() && core.finished.tables.size() == 1 &&
			            !core.finished.schema_changed,
			        "Protected maintenance requires a single tablet maintenance write");
			for (const auto &entry : core.finished.tables) {
				const auto original = core.snapshot->Table(entry.first);
				Require(entry.first == scope.first && entry.second &&
				            entry.second->schema_version == original.schema_version &&
				            SameTableDefinition(entry.second->definition, original.definition),
				        "Protected maintenance cannot change table definitions");
			}
			const auto check = [&](const auto &records) {
				for (const auto &entry : records) {
					Require(std::get<0>(entry.first) == scope.first && std::get<1>(entry.first) == scope.second,
					        "Protected maintenance cannot cross tablets");
				}
			};
			check(core.finished.row_groups);
			check(core.finished.bases);
			check(core.finished.compactions);
			for (const auto &entry : core.finished.tablet_heads) {
				Require(entry.first == scope, "Protected maintenance cannot cross tablets");
			}
		}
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
		const auto growth_slots = core.finished.tablet_heads.size();
		const auto metadata_bytes =
		    Add(Add(Add(128, stamps * sizeof(PreparedWriteBatch::Stamp) * 2, limit), fence_bytes, limit),
		        growth_slots * sizeof(PreparedWriteBatch::PendingGrowth) * 2, limit);
		state->buffer = make_uniq<Reservation>(domain.manager, 0);
		state->metadata = make_uniq<Reservation>(domain.manager, metadata_bytes);
		state->metadata->Take(fence_bytes);
		state->table_fences.reserve(core.finished.tables.size() + maintenance_count);
		state->group_fences.reserve(core.finished.row_groups.size() + maintenance_count);
		state->manifest_fences.reserve(manifest_count);
		for (const auto &entry : core.finished.compactions) {
			state->group_fences.push_back(entry.first);
			const auto table_id = std::get<0>(entry.first);
			state->table_fences.push_back({table_id, core.snapshot->Table(table_id).write_version, false});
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
					const bool exclusive = !entry.second ||
					                       entry.second->schema_version != original->second.schema_version ||
					                       !SameTableDefinition(entry.second->definition, original->second.definition);
					state->table_fences.push_back({entry.first, original->second.write_version, exclusive});
				}
			}
			for (const auto &entry : core.finished.row_groups) {
				const auto original = core.snapshot->row_groups.find(entry.first);
				if (original != core.snapshot->row_groups.end() ||
				    domain.Get(core.snapshot->Reads(),
				               RowGroupKey(domain.catalog, std::get<0>(entry.first), std::get<1>(entry.first),
				                           std::get<2>(entry.first)))) {
					state->group_fences.push_back(entry.first);
				}
			}
		}

		Require(core.private_base_bytes <= core.PrivateBaseLimit(), "Private Base budget exceeded");
		const auto payload_limit = core.compaction_options ? 0 : core.PrivateBaseLimit() - core.private_base_bytes;
		state->batch = make_uniq<PreparedWriteBatch>(*state->buffer, *state->metadata, stamps, core.BatchLimit(),
		                                             payload_limit, growth_slots);
		BuildPreparedBatch(core, *state->batch);
		Add(core.private_base_bytes, state->batch->PayloadBytes(), core.PrivateBaseLimit());
		core.CheckBaseDiskSpace(0, state->batch->GetDataSize());
		core.prepared = true;
	} catch (...) {
		core.Invalidate();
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
