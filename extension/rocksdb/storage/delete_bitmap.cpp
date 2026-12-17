#include "delete_bitmap.h"

#include <roaring/roaring_version.h>

#include <bit>
#include <numeric>

#include "position_set_codec.h"

static_assert(ROARING_VERSION_MAJOR > 4 ||
                  (ROARING_VERSION_MAJOR == 4 && ROARING_VERSION_MINOR > 3) ||
                  (ROARING_VERSION_MAJOR == 4 && ROARING_VERSION_MINOR == 3 &&
                   ROARING_VERSION_REVISION >= 5),
              "CRoaring 4.3.5 or newer is required");

namespace duckdb::rocks_storage::migration {
// CRoaring's portable API is endian-sensitive. Never silently emit a second
// byte order under the same storage format on an unvalidated target.
static_assert(std::endian::native == std::endian::little);

Result<void> DeleteBitmap::AddDeleted(std::span<const std::uint32_t> rows) {
  for (const auto row : rows) {
    if (row >= row_count_)
      return Error{ErrorCode::kInvalidArgument,
                   "delete position outside group"};
  }
  if (!rows.empty()) deleted_.addMany(rows.size(), rows.data());
  return {};
}

Result<std::vector<std::uint8_t>> DeleteBitmap::ProbeVisible(
    std::span<const std::uint32_t> rows) const {
  for (const auto row : rows) {
    if (row >= row_count_)
      return Error{ErrorCode::kCorruption, "PK position outside group"};
  }
  std::vector<std::uint8_t> visible(rows.size());
  roaring::BulkContext context;
  for (std::size_t i = 0; i < rows.size(); ++i) {
    visible[i] = !deleted_.containsBulk(context, rows[i]);
  }
  return visible;
}

Result<std::vector<std::uint32_t>> DeleteBitmap::SelectVisible(
    std::uint32_t first_row, std::uint32_t count) const {
  auto visible = SelectVisibleOrdinals(first_row, count);
  if (visible.ok() && first_row != 0) {
    for (auto& row : visible.value()) row -= first_row;
  }
  return visible;
}

Result<std::vector<std::uint32_t>> DeleteBitmap::SelectVisibleOrdinals(
    std::uint32_t first_row, std::uint32_t count) const {
  const auto end = static_cast<std::uint64_t>(first_row) + count;
  if (end > row_count_)
    return Error{ErrorCode::kCorruption, "page range outside group"};
  if (deleted_.isEmpty()) {
    std::vector<std::uint32_t> selection(count);
    std::iota(selection.begin(), selection.end(), first_row);
    return selection;
  }
  roaring::Roaring visible;
  visible.addRange(first_row, end);
  visible -= deleted_;
  std::vector<std::uint32_t> selection(
      static_cast<std::size_t>(visible.cardinality()));
  if (!selection.empty()) visible.toUint32Array(selection.data());
  return selection;
}

std::string DeleteBitmap::SerializePortable() const {
  return EncodePositionSet(deleted_);
}
Result<void> DeleteBitmap::UnionWith(const DeleteBitmap& other) {
  if (group_id_ != other.group_id_)
    return Error{ErrorCode::kCorruption, "bitmap union group mismatch"};
  if (!other.deleted_.isEmpty() && other.deleted_.maximum() >= row_count_)
    return Error{ErrorCode::kCorruption, "bitmap union outside group"};
  deleted_ |= other.deleted_;
  return {};
}
Result<DeleteBitmap> DeleteBitmap::DeserializePortable(
    std::uint32_t group_id, std::uint32_t row_count, std::string_view payload,
    const PositionSetResourceLimits& limits) {
  auto positions = DecodePositionSet(payload, row_count, limits);
  if (!positions.ok()) return positions.error();
  DeleteBitmap bitmap(group_id, row_count);
  bitmap.deleted_ = std::move(positions.value());
  return bitmap;
}
}  // namespace duckdb::rocks_storage::migration
