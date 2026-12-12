#include <rocksdb/advanced_cache.h>
#include "storage_common/workspace_reservation_builder.h"
#include <rocksdb/table.h>
#include <rocksdb/fixed_thread_pool_env.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <stdexcept>

#include "bitmap_codec.h"
#include "native_resources.h"

namespace duckdb::rocks_storage::migration {
namespace {
constexpr std::uint64_t kMemtableBytes = 4ULL << 20;
constexpr int kMemtableBuffers = 2;
std::shared_ptr<rocksdb::TableFactory> MakeNativeTableFactory(
    const std::shared_ptr<rocksdb::Cache>& cache) {
    rocksdb::BlockBasedTableOptions table;
    table.block_cache = cache;
    for (const auto role : {rocksdb::CacheEntryRole::kBlockBasedTableReader,
                           rocksdb::CacheEntryRole::kFileMetadata,
                           rocksdb::CacheEntryRole::kFilterConstruction})
        table.cache_usage_options.options_overrides[role].charged =
            rocksdb::CacheEntryRoleOptions::Decision::kEnabled;
    table.cache_index_and_filter_blocks = true;
    table.pin_l0_filter_and_index_blocks_in_cache = false;
    return std::shared_ptr<rocksdb::TableFactory>(rocksdb::NewBlockBasedTableFactory(table));
}
}  // namespace

bool BudgetedMemtablesEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("YIHUDB_ROCKS_BUDGETED_MEMTABLES");
        return value ? std::strcmp(value, "0") != 0 : true;
    }();
    return enabled;
}

bool CacheShardLendingEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("YIHUDB_ROCKS_CACHE_SHARD_LENDING");
        return value ? std::strcmp(value, "0") != 0 : true;
    }();
    return enabled;
}

bool EarlyWritePreparationEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("YIHUDB_ROCKS_EARLY_WRITE_PREPARATION");
        // Opt-in until the registered benefit/no-regression experiment passes.
        return value ? std::strcmp(value, "0") != 0 : false;
    }();
    return enabled;
}

bool ConcurrentNativeWritesEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("YIHUDB_ROCKS_CONCURRENT_NATIVE_WRITES");
        // Accepted bounded concurrent admission: higher mixed throughput at the
        // existing provision. Exact zero retains the original mutex rollback.
        return value ? std::strcmp(value, "0") != 0 : true;
    }();
    return enabled;
}

bool CleanReclaimEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("YIHUDB_ROCKS_CLEAN_RECLAIM");
        // Accepted ABBA: fewer native rewrites and higher mixed throughput.
        // Exact zero retains the original rewrite-all policy for rollback.
        return value ? std::strcmp(value, "0") != 0 : true;
    }();
    return enabled;
}

std::uint64_t NativeResources::wal_bytes_limit() const {
    // Preserve the old effective RocksDB auto limit in both policy arms.
    // Otherwise changing CF slots also changes WAL retention/forced flushes.
    return 4ULL * codec::kColumnFamilyCount * kMemtableBytes * kMemtableBuffers;
}

Result<std::shared_ptr<NativeResources>> NativeResources::Create(
    std::shared_ptr<storage_common::WorkspaceMemoryAdmission> authority,
    const NativeResourceOptions& options) {
	if (!authority || !options.cache_bytes || !options.write_buffer_bytes || !options.write_headroom_bytes ||
	    !options.iterator_reserved_bytes || !options.maintenance_write_headroom_bytes ||
	    options.maintenance_write_headroom_bytes > INT64_MAX || !options.max_iterators || !options.merge_lanes ||
	    !options.io_bytes_per_second || options.io_bytes_per_second > INT64_MAX ||
	    options.cache_bytes > std::numeric_limits<std::size_t>::max() ||
	    options.write_buffer_bytes > std::numeric_limits<std::size_t>::max()) {
		return Error {ErrorCode::kInvalidArgument, "invalid native resource options"};
	}
	if (!options.disk_hard_free_percent || options.disk_hard_free_percent >= options.disk_soft_free_percent ||
	    options.disk_soft_free_percent >= options.disk_resume_free_percent || options.disk_resume_free_percent > 100) {
		return Error {ErrorCode::kInvalidArgument, "invalid disk free-space watermarks"};
	}
	if (!options.memory_resume_percent || options.memory_resume_percent >= options.memory_soft_percent ||
	    options.memory_soft_percent >= options.memory_hard_percent || options.memory_hard_percent > 100) {
		return Error {ErrorCode::kInvalidArgument, "invalid memory watermarks"};
	}
	if (!options.pending_tablet_soft_bytes || !options.pending_node_soft_bytes ||
	    options.pending_tablet_soft_bytes >= options.pending_tablet_hard_bytes ||
	    options.pending_tablet_resume_bytes >= options.pending_tablet_soft_bytes ||
	    options.pending_tablet_hard_bytes > INT64_MAX ||
	    options.pending_node_soft_bytes >= options.pending_node_hard_bytes ||
	    options.pending_node_resume_bytes >= options.pending_node_soft_bytes ||
	    options.pending_node_hard_bytes > INT64_MAX) {
		return Error {ErrorCode::kInvalidArgument, "invalid pending byte watermarks"};
	}
	if (!options.background_flush_threads || !options.background_compaction_threads ||
        options.background_flush_threads > 64 || options.background_compaction_threads > 64 ||
        !options.max_background_flushes_per_db || !options.max_background_compactions_per_db ||
        options.max_background_flushes_per_db > options.background_flush_threads ||
        options.max_background_compactions_per_db > options.background_compaction_threads)
        return Error{ErrorCode::kInvalidArgument,"invalid node background limits"};
    std::uint64_t total = std::uint64_t(options.merge_lanes) * (1ULL << 30);
    for (auto bytes :
         {options.cache_bytes, options.write_buffer_bytes,
          options.write_headroom_bytes, options.iterator_reserved_bytes}) {
        if (bytes > UINT64_MAX - total)
            return Error{ErrorCode::kInvalidArgument,
                         "native provision overflow"};
        total += bytes;
    }
    storage_common::WorkspaceMemoryReservationBuilder builder(authority,
                                                       false);
    builder.addBytes(total);
    auto reservation = builder.reserve({});
    if (!reservation.isOk()) {
        return Error {ErrorCode::kCapacityExceeded, "node native resource provision unavailable"};
    }
    std::shared_ptr<storage_common::WorkspaceMemoryAdmission> write_admission;
    if (ConcurrentNativeWritesEnabled()) {
        // A sub-ledger of the provision above, not another parent reservation.
        auto child = storage_common::createNodeMemoryAdmissionController(1, options.write_headroom_bytes);
        if (!child.isOk()) {
            return Error {child.status().error() == storage_common::StorageError::kNoSpace
                              ? ErrorCode::kCapacityExceeded
                              : ErrorCode::kInvalidArgument,
                          child.status().message()};
        }
        write_admission = std::move(child).value();
    }
    return std::shared_ptr<NativeResources>(
        new NativeResources(std::move(reservation).value(), options, std::move(write_admission), std::move(authority)));
}
NativeResources::NativeResources(storage_common::WorkspaceMemoryReservation reservation,
                                 const NativeResourceOptions &options,
                                 std::shared_ptr<storage_common::WorkspaceMemoryAdmission> write_admission,
                                 std::shared_ptr<storage_common::WorkspaceMemoryAdmission> host_admission)
    : reservation_(std::move(reservation)), options_(options), host_admission_(std::move(host_admission)),
      write_admission_(std::move(write_admission)) {
    rocksdb::LRUCacheOptions cache_options;
    cache_options.capacity = options.cache_bytes;
    cache_options.num_shard_bits = -1;
    cache_options.strict_capacity_limit = true;
    cache_options.enable_shard_capacity_lending = CacheShardLendingEnabled();
    cache_ = rocksdb::NewLRUCache(cache_options);
    table_factory_ = MakeNativeTableFactory(cache_);
    // WBM flush/stall threshold is soft: active writes and arenas may
    // overshoot.
    wbm_ = std::make_shared<rocksdb::WriteBufferManager>(
        options.write_buffer_bytes, std::shared_ptr<rocksdb::Cache>{}, true,
        rocksdb::WriteBufferFlushPolicy::kFlushLargestAcrossDBs);
    io_.reset(rocksdb::NewGenericRateLimiter(
        static_cast<std::int64_t>(options.io_bytes_per_second), 100000, 10,
        rocksdb::RateLimiter::Mode::kAllIo));
}
NativeResourceStats NativeResources::stats() const {
    return {reservation_.bytes(), cache_->GetUsage(), wbm_->memory_usage(),
            merges_.load(), iterators_.load(),
            static_cast<std::uint64_t>(io_->GetTotalBytesThrough()),
            static_cast<std::uint64_t>(io_->GetTotalRequests()),
            write_gate_refusals_.load(std::memory_order_relaxed),
            write_buffer_refusals_.load(std::memory_order_relaxed),
            write_admission_ ? write_admission_->workspaceMemoryBytes() : 0,
            write_admission_ ? write_admission_->peakWorkspaceMemoryBytes() : 0,
            options_.write_headroom_bytes};
}
Result<void> NativeResources::SetEnvironmentBeforeOpen(
    std::shared_ptr<rocksdb::Env> environment) {
    if (!environment)
        return Error{ErrorCode::kInvalidArgument, "missing runtime environment"};
    const auto native = this;
    {
        std::lock_guard lock(native->environment_mutex_);
        if (native->environment_frozen_)
            return Error{ErrorCode::kInvalidArgument, "native environment is frozen"};
        native->environment_owner_.swap(environment);
    }
    // Destruction of a replaced environment must run outside our mutex.
    return {};
}
rocksdb::Env* NativeResources::environment() {
    std::lock_guard lock(environment_mutex_);
    if (!environment_frozen_ && kUseFixedNodeBackgroundEnv) {
        auto source = environment_owner_ ? environment_owner_ :
            std::shared_ptr<rocksdb::Env>(rocksdb::Env::Default(), [](rocksdb::Env*) {});
        std::array<int,rocksdb::Env::TOTAL> limits{};
        limits[rocksdb::Env::LOW] = static_cast<int>(options_.background_compaction_threads);
        limits[rocksdb::Env::HIGH] = static_cast<int>(options_.background_flush_threads);
        std::unique_ptr<rocksdb::Env> fixed;
        auto status = rocksdb::NewFixedThreadPoolEnv(source,limits,&fixed);
        if (!status.ok()) throw std::invalid_argument(status.ToString());
        environment_owner_ = std::move(fixed);
    }
    environment_frozen_ = true;
    return environment_owner_ ? environment_owner_.get() : rocksdb::Env::Default();
}
void NativeResources::ConfigureDatabase(rocksdb::DBOptions& db) {
    db.write_buffer_manager = wbm_;
    db.max_total_wal_size = wal_bytes_limit();
    db.enforce_write_buffer_manager_during_recovery = true;
    db.rate_limiter = io_;
    db.env = environment();
    db.max_background_flushes = static_cast<int>(options_.max_background_flushes_per_db);
    db.max_background_compactions = static_cast<int>(options_.max_background_compactions_per_db);
    db.max_background_jobs = db.max_background_flushes + db.max_background_compactions;
    // Product storage does not spawn per-tablet subcompaction worker groups.
    db.max_subcompactions = 1;
}
void NativeResources::ConfigureColumnFamily(
    rocksdb::ColumnFamilyOptions& cf) const {
    // Native Clone copies CF options while deliberately sharing the existing
    // concurrent reader/metadata reservation managers and prefetch stats.
    // Enabled roles share rounding within the node's cache; actual usage and
    // strict capacity refusal remain accounted rather than disabled.
    cf.table_factory = kShareNativeTableFactory ? table_factory_->Clone()
                                              : MakeNativeTableFactory(cache_);
    cf.write_buffer_size = kMemtableBytes;
    cf.max_write_buffer_number = kMemtableBuffers;
    if (BudgetedMemtablesEnabled()) {
        // WBM tracks all resident mutable/immutable allocations across DBs.
        // Let it govern aggregate pressure instead of stopping a hot CF at two
        // slots while the node budget has room. Slots are allocated on demand.
        const auto slots = options_.write_buffer_bytes / kMemtableBytes +
                           (options_.write_buffer_bytes % kMemtableBytes != 0) + 2;
        cf.max_write_buffer_number = static_cast<int>(std::min<std::uint64_t>(
            slots, std::numeric_limits<int>::max()));
    }
}
Result<NativeResources::WriteLease> NativeResources::TryAdmitWriteBatch(const rocksdb::WriteBatch &batch,
                                                                        std::uint64_t payload_bytes,
                                                                        NativeWriteKind kind) {
	return TryAdmitWrite(batch.GetDataSize(), batch.Count(), payload_bytes, kind);
}
Result<NativeWriteExpansion> NativeResources::EstimateWrite(std::uint64_t bytes, std::uint64_t count,
                                                            std::uint64_t payload_bytes, NativeWriteKind kind) const {
	// Keep the existing numerical capacity contract. Retained memtables are
	// WBM-tracked/provisioned; this allowance covers per-CF arena transition
	// slack for each admitted write, plus encoded/index expansion below. It
	// is not a sum over every resident CF slot under the budgeted policy.
	constexpr std::uint64_t arena = std::uint64_t(codec::kColumnFamilyCount) * kMemtableBuffers * kMemtableBytes;
	if (payload_bytes > bytes) {
		return Error {ErrorCode::kInvalidArgument, "native payload exceeds batch bytes"};
	}
	const auto ordinary_bytes = bytes - payload_bytes;
	const auto limit = kind == NativeWriteKind::Maintenance ? options_.maintenance_write_headroom_bytes
	                                                        : options_.write_headroom_bytes;
	if (bytes > (UINT64_MAX - arena) / 16 || count > (UINT64_MAX - arena - bytes * 16) / 512 ||
	    arena + ordinary_bytes * 16 + count * 512 > limit) {
		return Error {ErrorCode::kCapacityExceeded, "native write expansion exceeds headroom"};
	}
	const auto expansion = arena + ordinary_bytes * 16 + count * 512;
	const auto fixed_charge = std::min(expansion, options_.write_headroom_bytes);
	return NativeWriteExpansion {fixed_charge, expansion - fixed_charge + payload_bytes * 16};
}

Result<NativeResources::WriteLease> NativeResources::TryAdmitWrite(std::uint64_t bytes, std::uint64_t count,
                                                                   std::uint64_t payload_bytes, NativeWriteKind kind) {
	auto expansion = EstimateWrite(bytes, count, payload_bytes, kind);
	if (!expansion.ok()) {
		return expansion.error();
	}
	const auto fixed_charge = expansion.value().fixed_bytes;
	const auto host_charge = expansion.value().host_bytes;
	std::unique_lock<std::mutex> lock;
	std::optional<storage_common::WorkspaceMemoryReservation> charge;
	bool admitted = false;
	if (write_admission_) {
		storage_common::WorkspaceMemoryReservationBuilder estimate(write_admission_, false);
		estimate.addBytes(fixed_charge);
		auto reserved = estimate.reserve({});
		if (reserved.isOk()) {
			charge.emplace(std::move(reserved).value());
			admitted = true;
		} else if (reserved.status().error() != storage_common::StorageError::kNoSpace) {
			return Error {ErrorCode::kCorruption, reserved.status().message()};
		}
	} else {
		lock = std::unique_lock(write_mutex_, std::try_to_lock);
		admitted = lock.owns_lock();
	}
	if (!admitted) {
		write_gate_refusals_.fetch_add(1, std::memory_order_relaxed);
		return Error {ErrorCode::kBackpressure, "native write gate busy; retry after active write"};
	}
	std::optional<storage_common::WorkspaceMemoryReservation> payload_charge;
	if (host_charge) {
		// Maintenance and payload expansion share the existing host authority;
		// the ordinary fixed provision continues to govern concurrent writes.
		storage_common::WorkspaceMemoryReservationBuilder estimate(host_admission_, false);
		estimate.addBytes(host_charge);
		auto reserved = estimate.reserve({});
		if (!reserved.isOk()) {
			if (reserved.status().error() != storage_common::StorageError::kNoSpace) {
				return Error {ErrorCode::kCorruption, reserved.status().message()};
			}
			write_gate_refusals_.fetch_add(1, std::memory_order_relaxed);
			return Error {ErrorCode::kBackpressure, "native write expansion exceeds available host capacity"};
		}
		payload_charge.emplace(std::move(reserved).value());
	}
	if (wbm_->memory_usage() >= options_.write_buffer_bytes) {
		write_buffer_refusals_.fetch_add(1, std::memory_order_relaxed);
		return Error {ErrorCode::kBackpressure, "native write buffer busy; retry after flush"};
	}
	return WriteLease(shared_from_this(), std::move(lock),
	                  charge ? std::move(*charge) : storage_common::WorkspaceMemoryReservation {},
	                  payload_charge ? std::move(*payload_charge) : storage_common::WorkspaceMemoryReservation {});
}
Result<void> NativeResources::CheckWritePreparation() {
    // Reuse both node gate and WBM checks, including the base expansion bound.
    // This lease dies here; another writer can acquire the gate while the
    // caller prepares. TryAdmitWriteBatch remains authoritative at Install.
    auto probe = TryAdmitWrite(0, 0);
    if (!probe.ok()) {
        return probe.error();
    }
    return {};
}
namespace {
std::uint64_t BudgetPercent(std::uint64_t capacity, std::uint32_t percent, bool round_up) {
	return (capacity / 100) * percent + ((capacity % 100) * percent + (round_up ? 99 : 0)) / 100;
}
} // namespace
bool NativeResources::MemoryWriteMustWait(std::uint64_t used, std::uint64_t capacity, std::uint64_t additional) {
	std::lock_guard<std::mutex> guard(pending_mutex_);
	if (used <= BudgetPercent(capacity, options_.memory_resume_percent, false)) {
		memory_stalled_ = false;
	}
	const auto hard = BudgetPercent(capacity, options_.memory_hard_percent, true);
	if (used >= hard || additional >= hard - std::min(used, hard)) {
		memory_stalled_ = true;
	}
	return memory_stalled_;
}
bool NativeResources::MemoryPressure(std::uint64_t used, std::uint64_t capacity) {
	const auto stalled = MemoryWriteMustWait(used, capacity);
	return stalled || used >= BudgetPercent(capacity, options_.memory_soft_percent, true);
}
bool NativeResources::MemoryCanRecover(std::uint64_t retained, std::uint64_t capacity, std::uint64_t additional) const {
	const auto hard = BudgetPercent(capacity, options_.memory_hard_percent, true);
	return retained <= BudgetPercent(capacity, options_.memory_resume_percent, false) && retained < hard &&
	       additional < hard - retained;
}
struct NativeResources::DiskPressureState {
	DiskPressureState(std::string volume, storage_common::WorkspaceMemoryReservation charge)
	    : volume(std::move(volume)), charge(std::move(charge)) {
	}
	std::string volume;
	storage_common::WorkspaceMemoryReservation charge;
	bool stalled = false;
};
NativeResources::DiskAccount::DiskAccount(std::shared_ptr<NativeResources> owner,
                                          std::shared_ptr<DiskPressureState> state)
    : owner_(std::move(owner)), state_(std::move(state)) {
}
NativeResources::DiskAccount::~DiskAccount() {
	if (!owner_) {
		return;
	}
	std::lock_guard<std::mutex> guard(owner_->pending_mutex_);
	if (state_.use_count() == 1) {
		owner_->disk_volumes_.erase(state_->volume);
	}
}
const std::string &NativeResources::DiskAccount::volume() const {
	return state_->volume;
}
std::uint64_t NativeResources::DiskAccount::reserved_bytes() const {
	return state_->charge.bytes();
}
bool NativeResources::DiskAccount::MustWait(std::uint64_t available, std::uint64_t capacity) {
	std::lock_guard<std::mutex> guard(owner_->pending_mutex_);
	if (!capacity) {
		return true;
	}
	if (available >= BudgetPercent(capacity, owner_->options_.disk_resume_free_percent, true)) {
		state_->stalled = false;
	}
	if (available < BudgetPercent(capacity, owner_->options_.disk_hard_free_percent, true)) {
		state_->stalled = true;
	}
	return state_->stalled;
}
bool NativeResources::DiskAccount::Pressure(std::uint64_t available, std::uint64_t capacity) {
	return MustWait(available, capacity) ||
	       available < BudgetPercent(capacity, owner_->options_.disk_soft_free_percent, true);
}
std::uint64_t NativeResources::tracked_disk_volumes() const {
	std::lock_guard<std::mutex> guard(pending_mutex_);
	return disk_volumes_.size();
}
Result<NativeResources::DiskAccount> NativeResources::AcquireDiskVolume(const std::string &volume) {
	if (volume.empty() || volume.size() > 4096) {
		return Error {ErrorCode::kInvalidArgument, "invalid disk volume identity"};
	}
	{
		std::lock_guard<std::mutex> guard(pending_mutex_);
		const auto found = disk_volumes_.find(volume);
		if (found != disk_volumes_.end()) {
			if (auto state = found->second.lock()) {
				return DiskAccount(shared_from_this(), std::move(state));
			}
		}
	}
	storage_common::WorkspaceMemoryReservationBuilder builder(host_admission_, false);
	builder.addBytes(1024 + volume.size() * 4);
	auto reservation = builder.reserve({});
	if (!reservation.isOk()) {
		return Error {ErrorCode::kCapacityExceeded, "disk pressure metadata exceeds host capacity"};
	}
	auto state = std::make_shared<DiskPressureState>(volume, std::move(reservation).value());
	{
		std::lock_guard<std::mutex> guard(pending_mutex_);
		const auto found = disk_volumes_.find(volume);
		if (found != disk_volumes_.end()) {
			if (auto existing = found->second.lock()) {
				return DiskAccount(shared_from_this(), std::move(existing));
			}
		}
		disk_volumes_.insert_or_assign(volume, state);
	}
	return DiskAccount(shared_from_this(), std::move(state));
}
std::uint64_t NativeResources::pending_node_bytes() const {
	std::lock_guard<std::mutex> guard(pending_mutex_);
	return pending_bytes_;
}
bool NativeResources::PendingNodeStalled() const {
	std::lock_guard<std::mutex> guard(pending_mutex_);
	return pending_stalled_;
}
NativeResources::PendingAccount::PendingAccount(std::shared_ptr<NativeResources> owner, std::uint64_t bytes)
    : owner_(std::move(owner)), bytes_(bytes) {
	std::lock_guard<std::mutex> guard(owner_->pending_mutex_);
	if (bytes > UINT64_MAX - owner_->pending_bytes_) {
		throw std::invalid_argument("Node pending counter overflow");
	}
	owner_->pending_bytes_ += bytes;
}
NativeResources::PendingAccount::~PendingAccount() {
	Set(0);
}
bool NativeResources::PendingAccount::TryAdmit(std::uint64_t bytes) {
	std::lock_guard<std::mutex> guard(owner_->pending_mutex_);
	if (bytes <= bytes_) {
		return true;
	}
	const auto growth = bytes - bytes_;
	if (owner_->pending_bytes_ <= owner_->options_.pending_node_resume_bytes) {
		owner_->pending_stalled_ = false;
	}
	if (growth >= owner_->options_.pending_node_hard_bytes || owner_->pending_stalled_ ||
	    owner_->pending_bytes_ >= owner_->options_.pending_node_hard_bytes - growth) {
		owner_->pending_stalled_ = true;
		return false;
	}
	owner_->pending_bytes_ += growth;
	bytes_ = bytes;
	return true;
}
void NativeResources::PendingAccount::Set(std::uint64_t bytes) {
	std::lock_guard<std::mutex> guard(owner_->pending_mutex_);
	// Growth is pre-admitted; completion and destruction only return capacity.
	if (bytes > bytes_) {
		std::terminate();
	}
	owner_->pending_bytes_ -= bytes_ - bytes;
	bytes_ = bytes;
	if (owner_->pending_bytes_ <= owner_->options_.pending_node_resume_bytes) {
		owner_->pending_stalled_ = false;
	}
}
bool NativeResources::TryAcquireIterator() {
    auto current = iterators_.load();
    while (current < options_.max_iterators)
        if (iterators_.compare_exchange_weak(current, current + 1)) return true;
    return false;
}
}  // namespace duckdb::rocks_storage::migration
