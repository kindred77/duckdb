#pragma once

#include <cstdint>
#include <memory>

#include "operation_context.h"
#include "status.h"

namespace duckdb::rocks_storage::migration::storage_common {

inline constexpr std::uint64_t kDefaultRetainedMemoryBytes = 512ULL << 20;
inline constexpr std::uint64_t kDefaultWorkspaceMemoryBytes = 128ULL << 20;

// Node-local workspace capacity. The reserved workspace pool is separate from
// retained rows so a flush can make progress when retained capacity is full.
class WorkspaceMemoryAdmission {
public:
    virtual ~WorkspaceMemoryAdmission() = default;
    virtual StorageStatus reserveWorkspaceMemory(
        std::uint64_t bytes,
        const OperationContext& context) = 0;
    // A producer holding admitted buffers must not wait for itself to release them.
    virtual StorageStatus tryReserveWorkspaceMemory(
        std::uint64_t bytes, const OperationContext& context) = 0;
    virtual StorageStatus releaseWorkspaceMemory(std::uint64_t bytes) = 0;
    virtual std::uint64_t workspaceMemoryBytes() const = 0;
    virtual std::uint64_t peakWorkspaceMemoryBytes() const = 0;
    virtual std::uint64_t maximumWorkspaceMemoryBytes() const = 0;
};

class RetainedMemoryAdmission {
public:
    virtual ~RetainedMemoryAdmission() = default;
    virtual StorageStatus reserveRetainedMemory(
        std::uint64_t bytes,
        const OperationContext& context) = 0;
    virtual StorageStatus tryReserveRetainedMemory(std::uint64_t bytes) = 0;
    virtual StorageStatus releaseRetainedMemory(std::uint64_t bytes) = 0;
    virtual std::uint64_t retainedMemoryBytes() const = 0;
    virtual std::uint64_t maximumRetainedMemoryBytes() const = 0;
};

// Shared by all table runtimes owned by one execution node. Retained rows and
// short-lived workspaces use separate sub-limits under this one controller.
class NodeMemoryAdmissionController : public WorkspaceMemoryAdmission,
                                      public RetainedMemoryAdmission {
public:
    ~NodeMemoryAdmissionController() override = default;
    virtual StorageStatus reserve(
        std::uint64_t bytes,
        const OperationContext& context) = 0;
    virtual StorageStatus tryReserve(std::uint64_t bytes) = 0;
    virtual StorageStatus release(std::uint64_t bytes) = 0;
    virtual std::uint64_t retainedBytes() const = 0;
    virtual std::uint64_t maximumRetainedBytes() const = 0;

    StorageStatus reserveRetainedMemory(
        std::uint64_t bytes, const OperationContext& context) final {
        return reserve(bytes, context);
    }
    StorageStatus tryReserveRetainedMemory(std::uint64_t bytes) final {
        return tryReserve(bytes);
    }
    StorageStatus releaseRetainedMemory(std::uint64_t bytes) final {
        return release(bytes);
    }
    std::uint64_t retainedMemoryBytes() const final { return retainedBytes(); }
    std::uint64_t maximumRetainedMemoryBytes() const final {
        return maximumRetainedBytes();
    }
};

StorageResult<std::shared_ptr<NodeMemoryAdmissionController>>
createNodeMemoryAdmissionController(
    std::uint64_t maximumRetainedBytes,
    std::uint64_t maximumWorkspaceMemoryBytes =
        kDefaultWorkspaceMemoryBytes);

}  // namespace duckdb::rocks_storage::migration::storage_common
