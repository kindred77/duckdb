#include <limits>

#include "bitmap_merge.h"
#include "bitmap_codec.h"
#include "native_resources.h"

namespace duckdb::rocks_storage::migration {
namespace {
Result<std::uint32_t> GroupFromKey(const rocksdb::Slice& key) {
  if (key.size() != 5 || key[0] != 'V')
    return Error{ErrorCode::kCorruption, "invalid bitmap merge key"};
  std::uint32_t id = 0;
  for (int i = 1; i < 5; ++i)
    id = (id << 8) | static_cast<unsigned char>(key[i]);
  if (!id || id == UINT32_MAX)
    return Error{ErrorCode::kCorruption, "invalid bitmap group"};
  return id;
}
// Immutable per-callback limits never wait on shared DB or admission state.
class BitmapUnion final : public rocksdb::MergeOperator {
 public:
  explicit BitmapUnion(PositionSetResourceLimits limits,
                       std::shared_ptr<NativeResources> native = {})
      : limits_(limits), native_(std::move(native)) {}
  const char* Name() const override { return "yihudb.BitmapUnion.v4"; }
  bool FullMergeV2(const MergeOperationInput& input,
                   MergeOperationOutput* output) const override {
    // This lane owns dedicated provision; it never waits for workspace or DB.
    // Partial merge calls an ungoverned helper only while holding this lane.
    std::optional<NativeResources::MergeLease> lane;
    if (native_) lane.emplace(*native_);
    try {
      auto group = GroupFromKey(input.key);
      if (!group.ok()) return false;
      if (limits_.max_decoded_bytes < 512) return false;
      // Preflight *all* inputs before constructing a single CRoaring container.
      // No DB reads, shared reservation, or callback wait: the quota is local
      // and deterministic, so transient admission contention cannot poison DB.
      std::uint64_t input_bytes = 0, input_count = 0;
      PositionSetResourceUsage aggregate;
      auto inspect = [&](const rocksdb::Slice& bytes) {
        if (bytes.size() < 16 ||
            bytes.size() > limits_.max_input_bytes - input_bytes)
          return false;
        auto payload = codec::InspectDeleteBitmapEnvelope(bytes, group.value());
        if (!payload.ok()) return false;
        auto remaining = limits_;
        remaining.max_work_units -= aggregate.work_units;
        auto usage = InspectPositionSet(
            payload.value(), std::numeric_limits<std::uint32_t>::max(),
            remaining);
        return usage.ok() &&
               AddPositionSetChainInput(aggregate, input_bytes, input_count,
                                        usage.value(), bytes.size(), limits_);
      };
      if (input.existing_value && !inspect(*input.existing_value)) return false;
      for (const auto& operand : input.operand_list)
        if (!inspect(operand)) return false;
      DeleteBitmap joined(group.value(),
                          std::numeric_limits<std::uint32_t>::max());
      auto add = [&](const rocksdb::Slice& bytes) {
        auto bitmap = codec::DecodeDeleteBitmap(
            bytes, group.value(), std::numeric_limits<std::uint32_t>::max(),
            limits_);
        return bitmap.ok() && joined.UnionWith(bitmap.value()).ok();
      };
      if (input.existing_value && !add(*input.existing_value)) return false;
      for (const auto& operand : input.operand_list)
        if (!add(operand)) return false;
      // runOptimize never chooses a larger representation. Check the portable
      // upper bound before allocating either the encoding copy or output.
      const auto portable_size = joined.PortableSizeUpperBound();
      if (portable_size > limits_.max_output_bytes ||
          limits_.max_output_bytes - portable_size < 16)
        return false;
      auto encoded = codec::EncodeDeleteBitmap(joined);
      if (encoded.size() > limits_.max_output_bytes) return false;
      output->new_value.swap(encoded);
      return true;
    } catch (...) {
      return false;
    }
  }
  bool PartialMergeMulti(const rocksdb::Slice& key,
                         const std::deque<rocksdb::Slice>& operands,
                         std::string* output, rocksdb::Logger*) const override {
    std::optional<NativeResources::MergeLease> lane;
    if (native_) lane.emplace(*native_);
    try {
      // Check before allocating the temporary Slice vector.
      if (operands.size() > limits_.max_work_units ||
          operands.size() > limits_.max_decoded_bytes / sizeof(rocksdb::Slice))
        return false;
      std::vector<rocksdb::Slice> list(operands.begin(), operands.end());
      MergeOperationInput input(key, nullptr, list, nullptr);
      rocksdb::Slice existing;
      MergeOperationOutput result(*output, existing);
      auto remaining = limits_;
      remaining.max_decoded_bytes -= operands.size() * sizeof(rocksdb::Slice);
      remaining.max_work_units -= operands.size();
      return BitmapUnion(remaining).FullMergeV2(input, &result);
    } catch (...) {
      return false;
    }
  }

 private:
  const PositionSetResourceLimits limits_;
  const std::shared_ptr<NativeResources> native_;
};
}  // namespace
std::shared_ptr<rocksdb::MergeOperator> MakeBitmapMergeOperator(
    PositionSetResourceLimits limits, std::shared_ptr<NativeResources> native) {
  return std::make_shared<BitmapUnion>(limits, std::move(native));
}
std::vector<rocksdb::ColumnFamilyDescriptor> ColumnFamilyDescriptors(
    std::shared_ptr<NativeResources> native) {
  rocksdb::ColumnFamilyOptions options;
  options.compression = rocksdb::kLZ4Compression;
  if (native) native->ConfigureColumnFamily(options);
  std::vector<rocksdb::ColumnFamilyDescriptor> result;
  for (const auto* name : {codec::kDefaultCf, codec::kMetaCf, codec::kPkCf,
                           codec::kBaseCf, codec::kDeltaCf}) {
    auto cf = options;
    if (std::string_view(name) == codec::kMetaCf)
      cf.merge_operator = MakeBitmapMergeOperator({}, native);
    result.emplace_back(name, cf);
  }
  return result;
}
}  // namespace duckdb::rocks_storage::migration
