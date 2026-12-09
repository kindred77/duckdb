#include "bitmap_codec.h"

namespace duckdb::rocks_storage::migration::codec {
std::string DeleteBitmapKey(std::uint32_t group_id) {
  return ColumnFamilyKey('V', group_id);
}

std::string EncodeDeleteBitmap(const DeleteBitmap& bitmap) {
  const auto payload = bitmap.SerializePortable();
  std::string out(16, '\0');
  PutLE32(out.data(), kBitmapMagic);
  PutLE32(out.data() + 4, kFormatVersion);
  PutLE32(out.data() + 8, bitmap.group_id());
  PutLE32(out.data() + 12, static_cast<std::uint32_t>(payload.size()));
  out += payload;
  return out;
}

Result<std::string_view> InspectDeleteBitmapEnvelope(
    const rocksdb::Slice& value, std::uint32_t expected_group_id) {
  if (value.size() < 16)
    return MakeError(ErrorCode::kCorruption, "bitmap header truncated");
  if (GetLE32(value.data()) != kBitmapMagic ||
      GetLE32(value.data() + 4) != kFormatVersion ||
      GetLE32(value.data() + 8) != expected_group_id ||
      GetLE32(value.data() + 12) != value.size() - 16)
    return MakeError(ErrorCode::kCorruption, "bitmap header mismatch");
  return std::string_view(value.data() + 16, value.size() - 16);
}
Result<DeleteBitmap> DecodeDeleteBitmap(
    const rocksdb::Slice& value, std::uint32_t expected_group_id,
    std::uint32_t expected_row_count, const PositionSetResourceLimits& limits) {
  auto payload = InspectDeleteBitmapEnvelope(value, expected_group_id);
  if (!payload.ok()) return payload.error();
  return DeleteBitmap::DeserializePortable(
      expected_group_id, expected_row_count, payload.value(), limits);
}

std::string MergeDebtKey(std::uint32_t group) {
  return ColumnFamilyKey('M', group);
}
std::string EncodeMergeDebt(std::uint32_t group, const MergeDebt& debt) {
  std::string out(72, '\0');
  PutLE32(out.data(), 0x59484d31);
  PutLE32(out.data() + 4, kFormatVersion);
  PutLE32(out.data() + 8, group);
  PutLE64(out.data() + 16, debt.operands);
  PutLE64(out.data() + 24, debt.bytes);
  PutLE64(out.data() + 32, debt.chain_inputs);
  PutLE64(out.data() + 40, debt.chain_bytes);
  PutLE64(out.data() + 48, debt.chain_usage.decoded_bytes);
  PutLE64(out.data() + 56, debt.chain_usage.work_units);
  PutLE64(out.data() + 64, debt.chain_usage.containers);
  return out;
}
Result<MergeDebt> DecodeMergeDebt(const rocksdb::Slice& value,
                                  std::uint32_t group) {
  if (value.size() != 72 || GetLE32(value.data()) != 0x59484d31 ||
      GetLE32(value.data() + 4) != kFormatVersion ||
      GetLE32(value.data() + 8) != group)
    return MakeError(ErrorCode::kCorruption, "invalid merge debt");
  MergeDebt debt{GetLE64(value.data() + 16), GetLE64(value.data() + 24)};
  debt.chain_inputs = GetLE64(value.data() + 32);
  debt.chain_bytes = GetLE64(value.data() + 40);
  debt.chain_usage = {GetLE64(value.data() + 48), GetLE64(value.data() + 56),
                      GetLE64(value.data() + 64)};
  // One baseline plus the original operands; partial merges retain counters.
  // Never mistake corrupt metadata for a fresh chain and overwrite it.
  const auto& u = debt.chain_usage;
  if (debt.operands == UINT64_MAX || debt.chain_inputs != debt.operands + 1 ||
      debt.chain_bytes < debt.bytes || debt.chain_bytes - debt.bytes < 24 ||
      debt.operands > debt.bytes / 24 ||
      debt.chain_inputs > debt.chain_bytes / 24 ||
      debt.chain_inputs > u.decoded_bytes / 128 ||
      u.containers > (u.decoded_bytes - debt.chain_inputs * 128) / 64 ||
      u.work_units < u.containers ||
      (u.containers / 65536 + (u.containers % 65536 != 0)) >
          debt.chain_inputs ||
      debt.chain_bytes >
          debt.chain_inputs * 24 + u.containers * 9 + u.decoded_bytes / 2)
    return MakeError(ErrorCode::kCorruption, "inconsistent bitmap merge debt");
  return debt;
}

}
