#include "storage_common/memory_admission.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <new>
#include <string>

namespace duckdb::rocks_storage::migration::storage_common {
namespace {

class LocalNodeMemoryAdmissionController final
    : public NodeMemoryAdmissionController {
public:
    LocalNodeMemoryAdmissionController(
        std::uint64_t maximumRetainedBytes,
        std::uint64_t maximumWorkspaceBytes)
        : maximumRetainedBytes_(maximumRetainedBytes),
          maximumWorkspaceBytes_(maximumWorkspaceBytes) {
    }

    StorageStatus reserve(
        std::uint64_t bytes,
        const OperationContext& context) override {
        if (bytes > maximumRetainedBytes_) {
            return {StorageError::kNoSpace,
                    "memory request exceeds the node-wide retained-memory limit"};
        }
        if (context.stopToken.stop_requested()) {
            return {StorageError::kCancelled,
                    "node memory reservation was cancelled"};
        }
        std::unique_lock lock(mutex_);
        while (retainedBytes_ > maximumRetainedBytes_ - bytes) {
            if (context.stopToken.stop_requested()) {
                return {StorageError::kCancelled,
                        "node memory reservation cancelled during backpressure"};
            }
            capacityChanged_.wait_for(lock, std::chrono::milliseconds(10));
        }
        retainedBytes_ += bytes;
        return StorageStatus::ok();
    }

    StorageStatus tryReserve(std::uint64_t bytes) override {
        if (bytes > maximumRetainedBytes_) {
            return {StorageError::kNoSpace,
                    "memory request exceeds the node-wide retained-memory limit"};
        }
        std::lock_guard lock(mutex_);
        if (retainedBytes_ > maximumRetainedBytes_ - bytes) {
            return {StorageError::kNoSpace,
                    "node-wide retained-memory capacity is exhausted"};
        }
        retainedBytes_ += bytes;
        return StorageStatus::ok();
    }

    StorageStatus release(std::uint64_t bytes) override {
        std::lock_guard lock(mutex_);
        if (bytes > retainedBytes_) {
            return {StorageError::kCorruption,
                    "node-wide retained-memory accounting underflow"};
        }
        retainedBytes_ -= bytes;
        capacityChanged_.notify_all();
        return StorageStatus::ok();
    }

    std::uint64_t retainedBytes() const override {
        std::lock_guard lock(mutex_);
        return retainedBytes_;
    }

    std::uint64_t maximumRetainedBytes() const override {
        return maximumRetainedBytes_;
    }

    StorageStatus reserveWorkspaceMemory(
        std::uint64_t bytes,
        const OperationContext& context) override {
        if (context.workspaceWait == WorkspaceWaitPolicy::kNoWait) {
            return tryReserveWorkspaceMemory(bytes, context);
        }
        if (bytes == 0 || bytes > maximumWorkspaceBytes_) {
            return {StorageError::kNoSpace,
                    "workspace request exceeds the node-wide workspace limit"};
        }
        if (context.stopToken.stop_requested()) {
            return {StorageError::kCancelled,
                    "node workspace reservation was cancelled"};
        }
        std::unique_lock lock(mutex_);
        while (workspaceBytes_ > maximumWorkspaceBytes_ - bytes) {
            if (context.stopToken.stop_requested()) {
                return {StorageError::kCancelled,
                        "node workspace reservation cancelled during backpressure"};
            }
            capacityChanged_.wait_for(lock, std::chrono::milliseconds(10));
        }
        workspaceBytes_ += bytes;
        peakWorkspaceBytes_ = std::max(
            peakWorkspaceBytes_, workspaceBytes_);
        return StorageStatus::ok();
    }

    StorageStatus tryReserveWorkspaceMemory(
        std::uint64_t bytes, const OperationContext& context) override {
        if (bytes == 0 || bytes > maximumWorkspaceBytes_) {
            return {StorageError::kNoSpace,
                    "workspace request exceeds the node-wide workspace limit"};
        }
        if (context.stopToken.stop_requested()) {
            return {StorageError::kCancelled,
                    "node workspace reservation was cancelled"};
        }
        std::lock_guard lock(mutex_);
        if (workspaceBytes_ > maximumWorkspaceBytes_ - bytes) {
            return {StorageError::kNoSpace,
                    "node-wide workspace capacity is exhausted: requested=" + std::to_string(bytes) +
                        " current=" + std::to_string(workspaceBytes_) +
                        " limit=" + std::to_string(maximumWorkspaceBytes_)};
        }
        workspaceBytes_ += bytes;
        peakWorkspaceBytes_ = std::max(peakWorkspaceBytes_, workspaceBytes_);
        return StorageStatus::ok();
    }

    StorageStatus releaseWorkspaceMemory(std::uint64_t bytes) override {
        std::lock_guard lock(mutex_);
        if (bytes > workspaceBytes_) {
            return {StorageError::kCorruption,
                    "node-wide workspace accounting underflow"};
        }
        workspaceBytes_ -= bytes;
        capacityChanged_.notify_all();
        return StorageStatus::ok();
    }

    std::uint64_t workspaceMemoryBytes() const override {
        std::lock_guard lock(mutex_);
        return workspaceBytes_;
    }

    std::uint64_t peakWorkspaceMemoryBytes() const override {
        std::lock_guard lock(mutex_);
        return peakWorkspaceBytes_;
    }

    std::uint64_t maximumWorkspaceMemoryBytes() const override {
        return maximumWorkspaceBytes_;
    }

private:
    const std::uint64_t maximumRetainedBytes_{0};
    const std::uint64_t maximumWorkspaceBytes_{0};
    mutable std::mutex mutex_;
    std::condition_variable capacityChanged_;
    std::uint64_t retainedBytes_{0};
    std::uint64_t workspaceBytes_{0};
    std::uint64_t peakWorkspaceBytes_{0};
};

}  // namespace

StorageResult<std::shared_ptr<NodeMemoryAdmissionController>>
createNodeMemoryAdmissionController(
    std::uint64_t maximumRetainedBytes,
    std::uint64_t maximumWorkspaceMemoryBytes) {
    if (maximumRetainedBytes == 0) {
        return StorageResult<std::shared_ptr<NodeMemoryAdmissionController>>(
            StorageStatus{StorageError::kInvalidArgument,
                          "node-wide retained-memory limit must be non-zero"});
    }
    try {
        return StorageResult<std::shared_ptr<NodeMemoryAdmissionController>>(
            std::make_shared<LocalNodeMemoryAdmissionController>(
                maximumRetainedBytes, maximumWorkspaceMemoryBytes));
    } catch (const std::bad_alloc&) {
        return StorageResult<std::shared_ptr<NodeMemoryAdmissionController>>({
            StorageError::kNoSpace,
            "node memory admission controller allocation failed"});
    }
}

}  // namespace duckdb::rocks_storage::migration::storage_common
