#pragma once

#include <cstdint>
#include <stop_token>

namespace duckdb::rocks_storage::migration::storage_common {

// Node-local pacing hook. A null hook leaves foreground work unpaced.
class IWorkPacer {
public:
    virtual ~IWorkPacer() = default;
    virtual void pace() = 0;
};

struct RequestId {
    std::uint64_t high{0};
    std::uint64_t low{0};
    friend bool operator==(const RequestId&, const RequestId&) = default;
};

struct RequestIdLess {
    bool operator()(RequestId left, RequestId right) const noexcept {
        return left.high < right.high ||
            (left.high == right.high && left.low < right.low);
    }
};

enum class WorkspaceWaitPolicy : std::uint8_t { kWait, kNoWait };

struct OperationContext {
    RequestId requestId;
    std::stop_token stopToken;
    // Background-maintenance pacing hook (see IWorkPacer). Only the
    // maintenance cycle attaches one, and only when pacing is enabled.
    IWorkPacer* pacer{nullptr};
    // Owner-local scheduling only. A producer holding buffers must not wait
    // for its own workspace to disappear; retained/debt policies are separate.
    WorkspaceWaitPolicy workspaceWait{WorkspaceWaitPolicy::kWait};
};

}  // namespace duckdb::rocks_storage::migration::storage_common
