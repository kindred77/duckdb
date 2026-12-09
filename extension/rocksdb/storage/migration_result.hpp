#pragma once

#include <string>
#include <utility>
#include <variant>

namespace duckdb::rocks_storage::migration {

enum class ErrorCode {
  kOk = 0,
  kInvalidArgument,
  kNotFound,
  kAlreadyExists,
  kCorruption,
  kCapacityExceeded,
  kIOError,
  kNotSupported,
  kBackpressure,
  kCancelled,
  kConflict,
  kOutcomeUnknown,
  kWriteFaulted,
};

using OperationId = std::string;

struct Error {
  ErrorCode code = ErrorCode::kOk;
  std::string message;
  // OutcomeUnknown identifies this uncertain write; WriteFaulted identifies
  // the earlier cause only. A WriteFaulted request was never attempted.
  OperationId operation_id;
};

template <typename T>
class Result {
 public:
  Result(T value) : data_(std::move(value)) {}
  Result(Error error) : data_(std::move(error)) {}

  bool ok() const { return std::holds_alternative<T>(data_); }
  const T& value() const { return std::get<T>(data_); }
  T& value() { return std::get<T>(data_); }
  const Error& error() const { return std::get<Error>(data_); }

 private:
  std::variant<T, Error> data_;
};

template <>
class Result<void> {
 public:
  Result() = default;
  Result(Error error) : error_(std::move(error)), ok_(false) {}

  bool ok() const { return ok_; }
  const Error& error() const { return error_; }

 private:
  Error error_;
  bool ok_ = true;
};

} // namespace duckdb::rocks_storage::migration
