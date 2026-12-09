#pragma once
#include <rocksdb/slice.h>
#include "delete_bitmap.h"

namespace duckdb::rocks_storage::migration::codec {
inline constexpr std::uint32_t kBitmapMagic = 0x59484232;  // "YHB2"
// YHZ3 Group candidate bounds require a fresh development tablet. OpenExisting
// rejects old schema/head in its read-only probe before opening for writes.
inline constexpr std::uint16_t kFormatVersion = 6;

inline constexpr char kDefaultCf[] = "default";
inline constexpr char kMetaCf[] = "meta";
inline constexpr char kPkCf[] = "pk";
inline constexpr char kBaseCf[] = "base";
inline constexpr char kDeltaCf[] = "delta";

// OpenDb keeps handles in this exact order.
enum ColumnFamilyIndex : std::size_t {
  kColumnFamilyDefault = 0,
  kColumnFamilyMeta = 1,
  kColumnFamilyPk = 2,
  kColumnFamilyBase = 3,
  kColumnFamilyDelta = 4,
  kColumnFamilyCount = 5,
};


inline Error MakeError(ErrorCode code, std::string message) {
  return Error{code, std::move(message)};
}


inline void PutLE32(char* out, std::uint32_t value) {
  out[0] = static_cast<char>(value & 0xff);
  out[1] = static_cast<char>((value >> 8) & 0xff);
  out[2] = static_cast<char>((value >> 16) & 0xff);
  out[3] = static_cast<char>((value >> 24) & 0xff);
}

inline void PutLE64(char* out, std::uint64_t value) {
  for (int i = 0; i < 8; ++i) {
    out[i] = static_cast<char>((value >> (8 * i)) & 0xff);
  }
}


inline std::uint32_t GetLE32(const char* in) {
  return static_cast<std::uint32_t>(static_cast<unsigned char>(in[0])) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(in[1])) << 8) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(in[2])) << 16) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(in[3])) << 24);
}

inline std::uint64_t GetLE64(const char* in) {
  std::uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value |= static_cast<std::uint64_t>(static_cast<unsigned char>(in[i]))
             << (8 * i);
  }
  return value;
}

inline void AppendBE32(std::string* out, std::uint32_t value) {
  out->push_back(static_cast<char>((value >> 24) & 0xff));
  out->push_back(static_cast<char>((value >> 16) & 0xff));
  out->push_back(static_cast<char>((value >> 8) & 0xff));
  out->push_back(static_cast<char>(value & 0xff));
}

inline std::string ColumnFamilyKey(char prefix, std::uint32_t id) {
  std::string key(1, prefix);
  AppendBE32(&key, id);
  return key;
}


std::string DeleteBitmapKey(std::uint32_t group_id);
std::string EncodeDeleteBitmap(const DeleteBitmap& bitmap);
// Allocation-free envelope validation shared by Decode and Merge preflight.
Result<std::string_view> InspectDeleteBitmapEnvelope(
    const rocksdb::Slice& value, std::uint32_t expected_group_id);
Result<DeleteBitmap> DecodeDeleteBitmap(
    const rocksdb::Slice& value, std::uint32_t expected_group_id,
    std::uint32_t expected_row_count,
    const PositionSetResourceLimits& limits = {});

struct MergeDebt {
  std::uint64_t operands = 0;
  std::uint64_t bytes = 0;
  // Entire persisted chain, including baseline (if any), not only operands.
  std::uint64_t chain_inputs = 0;
  std::uint64_t chain_bytes = 0;
  PositionSetResourceUsage chain_usage;
};
std::string MergeDebtKey(std::uint32_t group);
std::string EncodeMergeDebt(std::uint32_t group, const MergeDebt& debt);
Result<MergeDebt> DecodeMergeDebt(const rocksdb::Slice& value,
                                  std::uint32_t group);


}
