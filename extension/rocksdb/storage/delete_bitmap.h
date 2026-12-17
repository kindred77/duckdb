// Monotonic deleted positions within one physical group; no clear/remove API.
#pragma once
#include <cstdint>
#include <roaring/roaring.hh>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "position_set_codec.h"
#include "migration_result.hpp"

namespace duckdb::rocks_storage::migration {
class DeleteBitmap {
 public:
  DeleteBitmap() = default;
  DeleteBitmap(std::uint32_t group_id, std::uint32_t row_count)
      : group_id_(group_id), row_count_(row_count) {}
  std::uint32_t group_id() const { return group_id_; }
  std::uint32_t row_count() const { return row_count_; }
  bool Contains(std::uint32_t row) const { return deleted_.contains(row); }
  Result<void> UnionWith(const DeleteBitmap& other);
  std::uint64_t cardinality() const { return deleted_.cardinality(); }
  Result<void> AddDeleted(std::span<const std::uint32_t> rows);
  // Output mask preserves probe order, including repeated/unsorted probes.
  Result<std::vector<std::uint8_t>> ProbeVisible(
      std::span<const std::uint32_t> rows) const;
  // Output is a sorted selection of offsets relative to first_row.
  Result<std::vector<std::uint32_t>> SelectVisible(std::uint32_t first_row,
                                                   std::uint32_t count) const;
  // Sorted ordinals in the physical group, for readers that address rows
  // directly.
  Result<std::vector<std::uint32_t>> SelectVisibleOrdinals(
      std::uint32_t first_row, std::uint32_t count) const;
  std::string SerializePortable() const;
  std::size_t PortableSizeUpperBound() const {
    return deleted_.getSizeInBytes();
  }
  static Result<DeleteBitmap> DeserializePortable(
      std::uint32_t group_id, std::uint32_t row_count, std::string_view payload,
      const PositionSetResourceLimits& limits = {});

 private:
  std::uint32_t group_id_ = 0;
  std::uint32_t row_count_ = 0;
  roaring::Roaring deleted_;
};
}  // namespace duckdb::rocks_storage::migration
