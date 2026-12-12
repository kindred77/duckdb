#pragma once
#include <rocksdb/cache.h>
#include <rocksdb/options.h>
#include <rocksdb/rate_limiter.h>
#include <rocksdb/write_batch.h>
#include <rocksdb/write_buffer_manager.h>
#include "storage_common/memory_reservation.h"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <map>
#include <string>

#include "migration_result.hpp"
#include "native_resource_options.h"

namespace duckdb::rocks_storage::migration {
bool BudgetedMemtablesEnabled();
bool CacheShardLendingEnabled();
bool EarlyWritePreparationEnabled();
bool ConcurrentNativeWritesEnabled();
bool CleanReclaimEnabled();
// Exact false restores independently rounded reservations per factory.
inline constexpr bool kShareNativeTableFactory = true;
// Exact false restores the original borrowed/default Env and mutable pools.
inline constexpr bool kUseFixedNodeBackgroundEnv = true;
enum class NativeWriteKind { Ordinary, Maintenance };
struct NativeWriteExpansion {
	std::uint64_t fixed_bytes;
	std::uint64_t host_bytes;
};
struct NativeResourceStats {
    std::uint64_t reserved_bytes = 0, cache_usage_bytes = 0,
                  memtable_usage_bytes = 0;
    std::uint32_t active_merges = 0, active_iterators = 0;
    // Native limiter counters, not total device I/O or wall-clock throughput.
    std::uint64_t rate_limited_bytes = 0, rate_limited_requests = 0;
    // Cumulative shared-owner refusals; never sum repeated tablet samples.
    std::uint64_t write_gate_refusals = 0, write_buffer_refusals = 0;
    // Child charges under the already-provisioned headroom; legacy mode is 0.
    std::uint64_t write_headroom_in_use_bytes = 0, write_headroom_peak_bytes = 0,
                  write_headroom_limit_bytes = 0;
};
// One node owns native facilities. Reservations are capacity provisioning,
// not a bound on allocator overhead, memtable overshoot or process RSS.
class NativeResources : public std::enable_shared_from_this<NativeResources> {
	struct DiskPressureState;

public:
	static Result<std::shared_ptr<NativeResources>> Create(std::shared_ptr<storage_common::WorkspaceMemoryAdmission>,
	                                                       const NativeResourceOptions & = {});
	std::shared_ptr<rocksdb::Cache> cache() const {
		return cache_;
	}
	std::shared_ptr<rocksdb::WriteBufferManager> write_buffer_manager() const {
		return wbm_;
	}
	std::shared_ptr<rocksdb::RateLimiter> rate_limiter() const {
		return io_;
	}
	NativeResourceStats stats() const;
	std::uint64_t pending_tablet_soft_bytes() const {
		return options_.pending_tablet_soft_bytes;
	}
	std::uint64_t pending_tablet_hard_bytes() const {
		return options_.pending_tablet_hard_bytes;
	}
	std::uint64_t pending_tablet_resume_bytes() const {
		return options_.pending_tablet_resume_bytes;
	}
	std::uint64_t pending_node_soft_bytes() const {
		return options_.pending_node_soft_bytes;
	}
	std::uint64_t pending_node_hard_bytes() const {
		return options_.pending_node_hard_bytes;
	}
	std::uint64_t pending_node_bytes() const;
	bool PendingNodeStalled() const;
	Result<NativeWriteExpansion> EstimateWrite(std::uint64_t bytes, std::uint64_t records,
	                                           std::uint64_t payload_bytes = 0,
	                                           NativeWriteKind kind = NativeWriteKind::Ordinary) const;
	bool MemoryWriteMustWait(std::uint64_t used, std::uint64_t capacity, std::uint64_t additional = 0);
	bool MemoryPressure(std::uint64_t used, std::uint64_t capacity);
	bool MemoryCanRecover(std::uint64_t retained, std::uint64_t capacity, std::uint64_t additional) const;
	std::uint64_t provisioned_bytes() const {
		return reservation_.bytes();
	}

	class DiskAccount {
	public:
		DiskAccount(DiskAccount &&) noexcept = default;
		DiskAccount(const DiskAccount &) = delete;
		~DiskAccount();
		const std::string &volume() const;
		std::uint64_t reserved_bytes() const;
		bool MustWait(std::uint64_t available, std::uint64_t capacity);
		bool Pressure(std::uint64_t available, std::uint64_t capacity);

	private:
		friend class NativeResources;
		DiskAccount(std::shared_ptr<NativeResources> owner, std::shared_ptr<DiskPressureState> state);
		std::shared_ptr<NativeResources> owner_;
		std::shared_ptr<DiskPressureState> state_;
	};
	Result<DiskAccount> AcquireDiskVolume(const std::string &volume);
	std::uint64_t tracked_disk_volumes() const;
	class PendingAccount {
	public:
		PendingAccount(std::shared_ptr<NativeResources> owner, std::uint64_t bytes);
		~PendingAccount();
		PendingAccount(const PendingAccount &) = delete;
		bool TryAdmit(std::uint64_t bytes);
		void Set(std::uint64_t bytes);

	private:
		std::shared_ptr<NativeResources> owner_;
		std::uint64_t bytes_;
	};
	Result<void> SetEnvironmentBeforeOpen(std::shared_ptr<rocksdb::Env> environment);
    // First use freezes the environment for the whole native owner lifetime.
    rocksdb::Env* environment();
    void ConfigureDatabase(rocksdb::DBOptions&);
    void ConfigureColumnFamily(rocksdb::ColumnFamilyOptions&) const;
    std::uint64_t wal_bytes_limit() const;
    class MergeLease {
       public:
        explicit MergeLease(NativeResources& n) : owner_(n.shared_from_this()) {
            std::unique_lock lock(n.merge_mutex_);
            n.merge_available_.wait(lock, [&n] {
                return n.merges_.load() < n.options_.merge_lanes;
            });
            ++n.merges_;
        }
		MergeLease(MergeLease &&other) noexcept : owner_(std::move(other.owner_)) {
		}
		~MergeLease() {
			if (!owner_) {
				return;
			}
			{
                std::lock_guard lock(owner_->merge_mutex_);
                --owner_->merges_;
            }
            owner_->merge_available_.notify_one();
        }
        MergeLease(const MergeLease&) = delete;

       private:
		   friend class NativeResources;
		   explicit MergeLease(std::shared_ptr<NativeResources> owner) : owner_(std::move(owner)) {
		   }
		std::shared_ptr<NativeResources> owner_;
    };
    MergeLease AcquireMerge() { return MergeLease(*this); }
	std::optional<MergeLease> TryAcquireMerge() {
		auto owner = shared_from_this();
		std::lock_guard lock(merge_mutex_);
		if (merges_.load() >= options_.merge_lanes) {
			return std::nullopt;
		}
		++merges_;
		return MergeLease(std::move(owner));
	}
	class WriteLease {
    public:
        WriteLease(WriteLease &&) noexcept = default;
        WriteLease(const WriteLease &) = delete;

    private:
        friend class NativeResources;
        WriteLease(std::shared_ptr<NativeResources> owner, std::unique_lock<std::mutex> lock,
                   storage_common::WorkspaceMemoryReservation charge = {},
                   storage_common::WorkspaceMemoryReservation payload_charge = {})
            : owner_(std::move(owner)), lock_(std::move(lock)), charge_(std::move(charge)),
              payload_charge_(std::move(payload_charge)) {
        }
        std::shared_ptr<NativeResources> owner_; // outlives lock and child charge
        std::unique_lock<std::mutex> lock_;
        storage_common::WorkspaceMemoryReservation charge_;
        storage_common::WorkspaceMemoryReservation payload_charge_;
    };
	Result<WriteLease> TryAdmitWriteBatch(const rocksdb::WriteBatch &, std::uint64_t payload_bytes = 0,
	                                      NativeWriteKind kind = NativeWriteKind::Ordinary);
	Result<WriteLease> TryAdmitWrite(std::uint64_t encoded_bytes, std::uint64_t records,
	                                 std::uint64_t payload_bytes = 0, NativeWriteKind kind = NativeWriteKind::Ordinary);
	// Advisory only: releases the temporary probe lease before returning.
	// Every installation still needs exact batch admission; no capacity grant.
	Result<void> CheckWritePreparation();
	bool TryAcquireIterator();
	void ReleaseIterator() {
		--iterators_;
	}

private:
    explicit NativeResources(storage_common::WorkspaceMemoryReservation reservation, const NativeResourceOptions &,
                             std::shared_ptr<storage_common::WorkspaceMemoryAdmission>,
                             std::shared_ptr<storage_common::WorkspaceMemoryAdmission>);
    storage_common::WorkspaceMemoryReservation reservation_; // destroyed last
    std::shared_ptr<rocksdb::Env> environment_owner_;
    std::mutex environment_mutex_;
    bool environment_frozen_ = false;
    std::shared_ptr<rocksdb::Cache> cache_;
    std::shared_ptr<rocksdb::TableFactory> table_factory_;
    std::shared_ptr<rocksdb::WriteBufferManager> wbm_;
    std::shared_ptr<rocksdb::RateLimiter> io_;
    NativeResourceOptions options_;
	std::shared_ptr<storage_common::WorkspaceMemoryAdmission> host_admission_;
	std::shared_ptr<storage_common::WorkspaceMemoryAdmission> write_admission_;
	std::mutex write_mutex_;
	mutable std::mutex pending_mutex_;
	std::uint64_t pending_bytes_ = 0;
	bool pending_stalled_ = false;
	bool memory_stalled_ = false;
	std::map<std::string, std::weak_ptr<DiskPressureState>> disk_volumes_;
	std::atomic<std::uint64_t> write_gate_refusals_ {0}, write_buffer_refusals_ {0};
	std::mutex merge_mutex_;
	std::condition_variable merge_available_;
	std::atomic<std::uint32_t> merges_ {0}, iterators_ {0};
};
} // namespace duckdb::rocks_storage::migration
