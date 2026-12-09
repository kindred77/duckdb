#pragma once

#include <cstdint>
#include <limits>
#include <memory>
#include <utility>

#include "memory_admission.h"

namespace duckdb::rocks_storage::migration::storage_common {

// The lease owns the retained charge until release or destruction.
class RetainedMemoryReservation {
public:
    RetainedMemoryReservation() = default;
    RetainedMemoryReservation(const RetainedMemoryReservation&) = delete;
    RetainedMemoryReservation& operator=(const RetainedMemoryReservation&) = delete;
    RetainedMemoryReservation(RetainedMemoryReservation&& other) noexcept
        : admission_(std::move(other.admission_)),
          bytes_(std::exchange(other.bytes_, 0)) {
    }
    RetainedMemoryReservation& operator=(RetainedMemoryReservation&&) = delete;
    ~RetainedMemoryReservation() { (void)release(); }

    std::uint64_t bytes() const { return bytes_; }
    StorageStatus release() {
        if (bytes_ == 0) {
            return StorageStatus::ok();
        }
        auto status = admission_->releaseRetainedMemory(bytes_);
        if (status.isOk()) {
            bytes_ = 0;
            admission_.reset();
        }
        return status;
    }

    // Mutable owner-local collections extend the same charge before adding
    // nodes or values; failure leaves their existing ownership unchanged.
    StorageStatus tryGrow(std::uint64_t bytes) {
        if (!admission_ || bytes == 0 ||
            bytes > std::numeric_limits<std::uint64_t>::max() - bytes_) {
            return {StorageError::kInvalidArgument,
                    "invalid retained reservation growth"};
        }
        auto status = admission_->tryReserveRetainedMemory(bytes);
        if (status.isOk()) {
            bytes_ += bytes;
        }
        return status;
    }

    static StorageResult<RetainedMemoryReservation> reserve(
        std::shared_ptr<RetainedMemoryAdmission> admission,
        std::uint64_t bytes,
        const OperationContext& context) {
        if (!admission || bytes == 0) {
            return StorageResult<RetainedMemoryReservation>({
                StorageError::kInvalidArgument,
                "retained reservation requires an authority and non-zero bytes"});
        }
        auto status = admission->reserveRetainedMemory(bytes, context);
        if (!status.isOk()) {
            return StorageResult<RetainedMemoryReservation>(std::move(status));
        }
        return StorageResult<RetainedMemoryReservation>(
            RetainedMemoryReservation(std::move(admission), bytes));
    }

    static StorageResult<RetainedMemoryReservation> tryReserve(
        std::shared_ptr<RetainedMemoryAdmission> admission,
        std::uint64_t bytes) {
        if (!admission || bytes == 0) {
            return StorageResult<RetainedMemoryReservation>({
                StorageError::kInvalidArgument,
                "retained reservation requires an authority and non-zero bytes"});
        }
        auto status = admission->tryReserveRetainedMemory(bytes);
        if (!status.isOk()) {
            return StorageResult<RetainedMemoryReservation>(std::move(status));
        }
        return StorageResult<RetainedMemoryReservation>(
            RetainedMemoryReservation(std::move(admission), bytes));
    }

private:
    RetainedMemoryReservation(
        std::shared_ptr<RetainedMemoryAdmission> admission,
        std::uint64_t bytes)
        : admission_(std::move(admission)), bytes_(bytes) {}
    std::shared_ptr<RetainedMemoryAdmission> admission_;
    std::uint64_t bytes_{0};
};

// Owns one exact workspace charge. Moving transfers the charge; destruction
// releases it, so cancellation and error returns cannot strand node capacity.
class WorkspaceMemoryReservation {
public:
    WorkspaceMemoryReservation() = default;
    WorkspaceMemoryReservation(const WorkspaceMemoryReservation&) = delete;
    WorkspaceMemoryReservation& operator=(
        const WorkspaceMemoryReservation&) = delete;
    WorkspaceMemoryReservation(WorkspaceMemoryReservation&& other) noexcept
        : admission_(std::move(other.admission_)),
          bytes_(std::exchange(other.bytes_, 0)) {
    }
    WorkspaceMemoryReservation& operator=(WorkspaceMemoryReservation&&) =
        delete;

    ~WorkspaceMemoryReservation() {
        (void)release();
    }

    std::uint64_t bytes() const {
        return bytes_;
    }

    // Owner-exclusive handoff within one authority. No reserve/release callback
    // runs between the owners, so even a full quota has no gap or double charge.
    // Empty receivers adopt this authority; existing receivers must match it.
    StorageStatus transferTo(WorkspaceMemoryReservation& receiver, std::uint64_t bytes) {
        if (this == &receiver || !admission_ || bytes == 0 || bytes > bytes_ ||
            (receiver.admission_ && receiver.admission_ != admission_) ||
            bytes > std::numeric_limits<std::uint64_t>::max() - receiver.bytes_) {
            return {StorageError::kInvalidArgument, "invalid workspace lease transfer"};
        }
        receiver.admission_ = admission_;
        receiver.bytes_ += bytes;
        bytes_ -= bytes;
        if (bytes_ == 0) admission_.reset();
        return StorageStatus::ok();
    }

    // An owner extending live buffers must never wait for its own capacity.
    // Admission failure leaves the original charge intact.
    StorageStatus tryGrow(std::uint64_t bytes, const OperationContext& context) {
        if (!admission_ || bytes == 0 ||
            bytes > std::numeric_limits<std::uint64_t>::max() - bytes_) {
            return {StorageError::kInvalidArgument,
                    "invalid workspace reservation growth"};
        }
        auto status = admission_->tryReserveWorkspaceMemory(bytes, context);
        if (status.isOk()) {
            bytes_ += bytes;
        }
        return status;
    }

    StorageStatus shrink(std::uint64_t bytes) {
        if (!admission_ || bytes == 0 || bytes > bytes_) {
            return {StorageError::kInvalidArgument,
                    "invalid workspace reservation shrink"};
        }
        auto status = admission_->releaseWorkspaceMemory(bytes);
        if (status.isOk()) {
            bytes_ -= bytes;
            if (bytes_ == 0) {
                admission_.reset();
            }
        }
        return status;
    }

    StorageStatus release() {
        if (bytes_ == 0) {
            return StorageStatus::ok();
        }
        auto status = admission_->releaseWorkspaceMemory(bytes_);
        if (status.isOk()) {
            bytes_ = 0;
            admission_.reset();
        }
        return status;
    }

private:
    friend class WorkspaceMemoryReservationBuilder;

    WorkspaceMemoryReservation(
        std::shared_ptr<WorkspaceMemoryAdmission> admission,
        std::uint64_t bytes)
        : admission_(std::move(admission)), bytes_(bytes) {
    }

    std::shared_ptr<WorkspaceMemoryAdmission> admission_;
    std::uint64_t bytes_{0};
};

}  // namespace duckdb::rocks_storage::migration::storage_common
