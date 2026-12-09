#pragma once

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>

#include "memory_reservation.h"

namespace duckdb::rocks_storage::migration::storage_common {

// Accumulates a checked upper bound and owns each admitted phase until the
// caller takes the final lease or transfers the retained charge.
class WorkspaceMemoryReservationBuilder {
public:
    explicit WorkspaceMemoryReservationBuilder(
        std::shared_ptr<WorkspaceMemoryAdmission> admission,
        bool waitForCapacity = true)
        : admission_(std::move(admission)), waitForCapacity_(waitForCapacity) {
    }
    WorkspaceMemoryReservationBuilder(
        const WorkspaceMemoryReservationBuilder&) = delete;
    WorkspaceMemoryReservationBuilder& operator=(
        const WorkspaceMemoryReservationBuilder&) = delete;
    WorkspaceMemoryReservationBuilder(
        WorkspaceMemoryReservationBuilder&&) noexcept = default;
    WorkspaceMemoryReservationBuilder& operator=(
        WorkspaceMemoryReservationBuilder&&) noexcept = delete;

    // Includes both admitted and pending bytes so later phases can extend the
    // bound without double counting earlier phases.
    std::uint64_t estimatedBytes() const {
        return admittedBytes() + pendingBytes_;
    }

    // Temporary parse owners use the same authority without extending the
    // lifetime of their scratch charge to the caller's retained result.
    std::shared_ptr<WorkspaceMemoryAdmission> admission() const {
        return admission_;
    }

    // Callers can preflight a receiver before consuming input or publishing output.
    StorageStatus validateRetainedReceiver(
        const std::shared_ptr<WorkspaceMemoryAdmission>& expected) const {
        if (!expected || admission_ != expected || !status_.isOk() || consumed_ ||
            pendingBytes_ != 0 || admittedBytes() < peakScratchBytes_) {
            return {StorageError::kInvalidArgument,
                    "workspace retained receiver is unavailable"};
        }
        return StorageStatus::ok();
    }

    // Move a retained-only charge while keeping it admitted continuously.
    StorageStatus transferRetainedTo(WorkspaceMemoryReservationBuilder& receiver) {
        if (this == &receiver || !validateRetainedReceiver(admission_).isOk() ||
            !receiver.validateRetainedReceiver(admission_).isOk() ||
            admittedBytes() == 0 || peakScratchBytes_ != 0) {
            return {StorageError::kInvalidArgument,
                    "invalid retained workspace transfer"};
        }
        const auto incomingBytes = admittedBytes();
        if (incomingBytes >
            std::numeric_limits<std::uint64_t>::max() - receiver.admittedBytes()) {
            return {StorageError::kInvalidArgument,
                    "retained workspace transfer overflow"};
        }
        const bool inserted = !receiver.reservation_;
        if (inserted) receiver.reservation_.emplace();
        auto status = reservation_->transferTo(*receiver.reservation_, incomingBytes);
        if (!status.isOk()) {
            if (inserted) receiver.reservation_.reset();
            return status;
        }
        reservation_.reset();
        consumed_ = true;
        return StorageStatus::ok();
    }

    StorageStatus addBytes(std::uint64_t bytes) {
        if (!status_.isOk()) {
            return status_;
        }
        if (!admission_ || consumed_) {
            status_ = {StorageError::kInvalidArgument,
                       "workspace reservation builder is not available"};
            return status_;
        }
        if (bytes > std::numeric_limits<std::uint64_t>::max() - estimatedBytes()) {
            status_ = {StorageError::kInvalidArgument,
                       "workspace reservation estimate overflow"};
            return status_;
        }
        pendingBytes_ += bytes;
        return StorageStatus::ok();
    }

    StorageStatus addItems(
        std::uint64_t count,
        std::uint64_t itemBytes) {
        if (count != 0 &&
            itemBytes > std::numeric_limits<std::uint64_t>::max() / count) {
            status_ = {StorageError::kInvalidArgument,
                       "workspace reservation estimate overflow"};
            return status_;
        }
        return addBytes(count * itemBytes);
    }

    // Adds scratch space that is reused between sequential phases. Only the
    // largest requested scratch region contributes to the owned reservation;
    // retained outputs must still use addBytes/addItems. This keeps admission
    // equal to the concurrent upper bound instead of summing mutually
    // exclusive page buffers.
    StorageStatus addPeakBytes(std::uint64_t bytes) {
        if (!status_.isOk() || bytes <= peakScratchBytes_) {
            return status_;
        }
        auto status = addBytes(bytes - peakScratchBytes_);
        if (status.isOk()) {
            peakScratchBytes_ = bytes;
        }
        return status;
    }

    StorageStatus reservePending(const OperationContext& context) {
        if (!status_.isOk()) {
            return status_;
        }
        if (!admission_ || consumed_) {
            status_ = {StorageError::kInvalidArgument,
                       "workspace reservation builder is not available"};
            return status_;
        }
        if (pendingBytes_ == 0) {
            return StorageStatus::ok();
        }
        const bool wait = waitForCapacity_ &&
            context.workspaceWait == WorkspaceWaitPolicy::kWait;
        auto status = wait
            ? admission_->reserveWorkspaceMemory(pendingBytes_, context)
            : admission_->tryReserveWorkspaceMemory(pendingBytes_, context);
        // Denial or cancellation leaves this phase pending so the caller can retry.
        if (!status.isOk()) {
            return status;
        }
        if (reservation_.has_value()) {
            reservation_->bytes_ += pendingBytes_;
        } else {
            reservation_.emplace(
                WorkspaceMemoryReservation(admission_, pendingBytes_));
        }
        pendingBytes_ = 0;
        return StorageStatus::ok();
    }

    // Retire retained buffers only after their storage has been destroyed.
    // Reusable peak scratch remains protected until this builder is released.
    StorageStatus releaseRetainedBytes(std::uint64_t bytes) {
        if (!status_.isOk() || consumed_ || pendingBytes_ != 0 || bytes == 0 ||
            !reservation_ || reservation_->bytes() < peakScratchBytes_ ||
            bytes > reservation_->bytes() - peakScratchBytes_) {
            return {StorageError::kInvalidArgument,
                    "invalid workspace retained capacity retirement"};
        }
        auto status = reservation_->shrink(bytes);
        if (status.isOk() && reservation_->bytes() == 0) {
            reservation_.reset();
        }
        return status;
    }

    StorageResult<WorkspaceMemoryReservation> reserve(
        const OperationContext& context) {
        if (!status_.isOk()) {
            return StorageResult<WorkspaceMemoryReservation>(status_);
        }
        if (!admission_ || consumed_ ||
            (pendingBytes_ == 0 && !reservation_.has_value())) {
            return StorageResult<WorkspaceMemoryReservation>(StorageStatus{
                StorageError::kInvalidArgument,
                "workspace reservation requires a non-zero estimate"});
        }
        auto status = reservePending(context);
        if (!status.isOk()) {
            return StorageResult<WorkspaceMemoryReservation>(
                std::move(status));
        }
        consumed_ = true;
        auto result = std::move(*reservation_);
        reservation_.reset();
        return StorageResult<WorkspaceMemoryReservation>(std::move(result));
    }

private:
    std::uint64_t admittedBytes() const {
        return reservation_ ? reservation_->bytes() : 0;
    }

    std::shared_ptr<WorkspaceMemoryAdmission> admission_;
    std::optional<WorkspaceMemoryReservation> reservation_;
    // The estimate always fits in uint64_t, including both admitted and pending bytes.
    std::uint64_t pendingBytes_{0};
    StorageStatus status_;
    std::uint64_t peakScratchBytes_{0};
    bool consumed_{false};
    bool waitForCapacity_{true};
};

}  // namespace duckdb::rocks_storage::migration::storage_common
