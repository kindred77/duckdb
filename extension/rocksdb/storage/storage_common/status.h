#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace duckdb::rocks_storage::migration::storage_common {

enum class StorageError : std::uint8_t {
    kOk,
    kCancelled,
    kInvalidArgument,
    kNotFound,
    kAlreadyExists,
    kPermissionDenied,
    kNoSpace,
    kConflict,
    kIoError,
    kCorruption,
    kIncompatible,
    kOutcomeUnknown,
    kRequestIdMismatch,
    kRequestIdExpired,
    // Routing metadata changed; retry requires replanning, not resolving a data conflict.
    kRoutingChanged,
    // Transient capacity pressure, unlike a request that can never fit.
    kBackpressure,
    kNotImplemented,
};

class StorageStatus {
public:
    StorageStatus() = default;
    StorageStatus(
        StorageError error,
        std::string message,
        std::int64_t platformError = 0)
        : error_(error),
          message_(std::move(message)),
          platformError_(platformError) {
    }

    static StorageStatus ok() {
        return {};
    }

    static StorageStatus notImplemented(std::string message) {
        return {StorageError::kNotImplemented, std::move(message)};
    }

    bool isOk() const {
        return error_ == StorageError::kOk;
    }

    StorageError error() const {
        return error_;
    }

    const std::string& message() const {
        return message_;
    }

    std::int64_t platformError() const {
        return platformError_;
    }

private:
    StorageError error_{StorageError::kOk};
    std::string message_;
    std::int64_t platformError_{0};
};

template <typename T>
class StorageResult {
public:
    explicit StorageResult(T value) : value_(std::move(value)) {
    }

    explicit StorageResult(StorageStatus status) : status_(std::move(status)) {
    }

    bool isOk() const {
        return status_.isOk();
    }

    const StorageStatus& status() const {
        return status_;
    }

    const T& value() const& {
        return value_.value();
    }

    T&& value() && {
        return std::move(value_.value());
    }

private:
    StorageStatus status_;
    std::optional<T> value_;
};

}  // namespace duckdb::rocks_storage::migration::storage_common
