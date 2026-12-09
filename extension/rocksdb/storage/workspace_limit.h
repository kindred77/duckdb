#pragma once
#include <algorithm>
#include <atomic>
#include <mutex>
#include <stop_token>

#include "storage_common/memory_admission.h"
#include "storage_common/workspace_reservation_builder.h"

namespace duckdb::rocks_storage::migration {
// A nonblocking sublimit on one parent authority. Used for the application
// partition and nested request limits; it never creates a separate node pool.
class WorkspaceLimit final : public storage_common::WorkspaceMemoryAdmission {
   public:
    WorkspaceLimit(std::shared_ptr<storage_common::WorkspaceMemoryAdmission> parent,
                   std::uint64_t limit, std::stop_token stop = {})
        : parent_(std::move(parent)),
          parent_limit_(dynamic_cast<const WorkspaceLimit*>(parent_.get())),
          limit_(limit), stop_(stop) {}
    ~WorkspaceLimit() override {
        // Existing child leases kept this authority alive until they drained.
        // On in-place conversion their original parent charge became ours.
        if (inherited_parent_bytes_) (void)parent_->releaseWorkspaceMemory(inherited_parent_bytes_);
    }
    storage_common::StorageStatus tryReserveCapacity(std::uint64_t capacity) {
        if (cancelled()) return {storage_common::StorageError::kCancelled, "workspace cancelled"};
        std::lock_guard lock(mutex_);
        if (!capacity || capacity < used_ || prepaid_capacity_.load(std::memory_order_relaxed))
            return {storage_common::StorageError::kInvalidArgument, "invalid capacity conversion"};
        if (capacity > std::min(limit_, parent_->maximumWorkspaceMemoryBytes()))
            return {storage_common::StorageError::kNoSpace, "capacity exceeds limit"};
        const auto extra = capacity - used_;
        if (extra) {
            storage_common::WorkspaceMemoryReservationBuilder bound(parent_, false);
            auto status = bound.addBytes(extra);
            if (!status.isOk()) return status;
            auto reservation = bound.reserve(context());
            if (!reservation.isOk()) return reservation.status();
            credit_.emplace(std::move(reservation).value());
        }
        // Commit only after all additional headroom is admitted. Existing
        // reservations still refer to this same scope; no release/rebind gap.
        inherited_parent_bytes_ = used_;
        prepaid_capacity_.store(capacity, std::memory_order_relaxed);
        return storage_common::StorageStatus::ok();
    }
    // Pre-admit a whole task on the existing parent authority. Descendant
    // leases consume this reservation rather than charging the parent twice.
    static storage_common::StorageResult<std::shared_ptr<WorkspaceLimit>> CreateWithCapacity(
        std::shared_ptr<storage_common::WorkspaceMemoryAdmission> parent,
        std::uint64_t capacity, std::stop_token stop = {}) {
        using Result = storage_common::StorageResult<std::shared_ptr<WorkspaceLimit>>;
        if (!parent || !capacity)
            return Result({storage_common::StorageError::kInvalidArgument, "invalid task capacity"});
        storage_common::WorkspaceMemoryReservationBuilder bound(parent, false);
        const auto checked = bound.addBytes(capacity);
        if (!checked.isOk()) return Result(checked);
        storage_common::OperationContext context;
        context.stopToken = stop;
        context.workspaceWait = storage_common::WorkspaceWaitPolicy::kNoWait;
        auto credit = bound.reserve(context);
        if (!credit.isOk()) return Result(credit.status());
        return Result(std::shared_ptr<WorkspaceLimit>(new WorkspaceLimit(
            std::move(parent), capacity, stop, std::move(credit).value())));
    }
    storage_common::StorageStatus reserveWorkspaceMemory(
        std::uint64_t bytes,
        const storage_common::OperationContext& context) override {
        return tryReserveWorkspaceMemory(bytes, context);
    }
    storage_common::StorageStatus tryReserveWorkspaceMemory(
        std::uint64_t bytes,
        const storage_common::OperationContext& context) override {
        if (cancelled() || context.stopToken.stop_requested())
            return {storage_common::StorageError::kCancelled, "workspace cancelled"};
        std::lock_guard lock(mutex_);
        const auto capacity = prepaid_capacity_.load(std::memory_order_relaxed);
        const auto maximum = capacity ? capacity : limit_;
        if (bytes > maximum || used_ > maximum - bytes)
            return {storage_common::StorageError::kNoSpace, "workspace is occupied"};
        auto status = capacity ? storage_common::StorageStatus::ok()
                              : parent_->tryReserveWorkspaceMemory(bytes, context);
        if (status.isOk()) {
            used_ += bytes;
            peak_ = std::max(peak_, used_);
        }
        return status;
    }
    storage_common::StorageStatus releaseWorkspaceMemory(
        std::uint64_t bytes) override {
        std::lock_guard lock(mutex_);
        if (bytes > used_)
            return {storage_common::StorageError::kCorruption, "workspace underflow"};
        auto status = prepaid_capacity_.load(std::memory_order_relaxed) ? storage_common::StorageStatus::ok()
                              : parent_->releaseWorkspaceMemory(bytes);
        if (status.isOk()) used_ -= bytes;
        return status;
    }
    std::uint64_t workspaceMemoryBytes() const override {
        std::lock_guard lock(mutex_);
        return used_;
    }
    std::uint64_t peakWorkspaceMemoryBytes() const override {
        std::lock_guard lock(mutex_);
        return peak_;
    }
    std::uint64_t maximumWorkspaceMemoryBytes() const override {
        const auto capacity = prepaid_capacity_.load(std::memory_order_relaxed);
        return std::min(capacity ? capacity : limit_, parent_->maximumWorkspaceMemoryBytes());
    }
    bool cancelled() const {
        return stop_.stop_requested() || (parent_limit_ && parent_limit_->cancelled());
    }
    bool hasParent(const std::shared_ptr<storage_common::WorkspaceMemoryAdmission>& parent) const {
        return parent_ == parent;
    }
    bool hasPrepaidScanParent(const std::shared_ptr<storage_common::WorkspaceMemoryAdmission>& runtime) const {
        return prepaid_capacity_.load(std::memory_order_relaxed) && parent_limit_ && parent_limit_->hasParent(runtime);
    }
    storage_common::OperationContext context() const {
        storage_common::OperationContext context;
        context.stopToken = stop_;
        context.workspaceWait = storage_common::WorkspaceWaitPolicy::kNoWait;
        return context;
    }

   private:
    WorkspaceLimit(std::shared_ptr<storage_common::WorkspaceMemoryAdmission> parent,
                   std::uint64_t capacity, std::stop_token stop,
                   storage_common::WorkspaceMemoryReservation credit)
        : WorkspaceLimit(std::move(parent), capacity, stop) {
        credit_.emplace(std::move(credit));
        prepaid_capacity_.store(capacity, std::memory_order_relaxed);
    }
    std::shared_ptr<storage_common::WorkspaceMemoryAdmission> parent_;
    const WorkspaceLimit* parent_limit_;  // Protected by parent_'s ownership.
    const std::uint64_t limit_;
    std::stop_token stop_;
    mutable std::mutex mutex_;
    std::uint64_t used_ = 0, peak_ = 0;
    std::atomic<std::uint64_t> prepaid_capacity_{0};
    std::uint64_t inherited_parent_bytes_ = 0;
    // Declared last: return the parent charge while its authority is alive.
    // Retained output leases keep this scope alive after cursor/task teardown.
    std::optional<storage_common::WorkspaceMemoryReservation> credit_;
};
}  // namespace duckdb::rocks_storage::migration
