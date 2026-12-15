#pragma once

#include "bitmap_codec.h"
#include "duckdb/rocksdb/storage_domain.hpp"

#include <algorithm>
#include <limits>
#include <vector>

namespace duckdb::rocks_storage::migration::codec {
inline constexpr std::uint32_t kGroupMagic = 0x59484731; // "YHG1"
using PageEntry = StoragePageEntry;
using GroupDescriptor = StorageRowGroupInfo;

inline std::string EncodeGroupDescriptor(const GroupDescriptor& group) {
  std::string out(40, '\0');
  PutLE32(out.data(), kGroupMagic);
  PutLE32(out.data() + 4, kFormatVersion);
  PutLE32(out.data() + 8, group.row_group_id);
  PutLE32(out.data() + 12, group.row_count);
  PutLE32(out.data() + 16, group.page_set_count);
  out[20] = group.sealed ? 1 : 0;
  PutLE64(out.data() + 24, group.bytes);
  PutLE32(out.data() + 32, static_cast<std::uint32_t>(group.pages.size()));
  for (const PageEntry& page : group.pages) {
    std::string entry(20, '\0');
    PutLE32(entry.data(), page.column_id);
    PutLE32(entry.data() + 4, page.page_ordinal);
    PutLE32(entry.data() + 8, page.first_row_ordinal);
    PutLE32(entry.data() + 12, page.row_count);
    PutLE32(entry.data() + 16, page.page_bytes);
    out.append(entry);
  }
  return out;
}

inline Result<GroupDescriptor> DecodeGroup(const rocksdb::Slice& value,
                                    std::uint32_t expected_group_id) {
  if (value.size() < 40) {
    return MakeError(ErrorCode::kCorruption, "column-page group too short");
  }
  const char* data = value.data();
  if (GetLE32(data) != kGroupMagic || GetLE32(data + 4) != kFormatVersion ||
      GetLE32(data + 8) != expected_group_id) {
    return MakeError(ErrorCode::kCorruption, "column-page group identity");
  }
  GroupDescriptor group;
  group.row_group_id = GetLE32(data + 8);
  group.row_count = GetLE32(data + 12);
  group.page_set_count = GetLE32(data + 16);
  group.sealed = data[20] != 0;
  group.bytes = GetLE64(data + 24);
  const std::uint32_t entry_count = GetLE32(data + 32);
  if (value.size() != 40 + static_cast<std::size_t>(entry_count) * 20) {
    return MakeError(ErrorCode::kCorruption, "column-page group length");
  }
  if ((!group.page_set_count && entry_count) ||
      (group.page_set_count &&
       (!entry_count || entry_count % group.page_set_count)))
      return MakeError(ErrorCode::kCorruption, "group directory dimensions");
  const auto columns =
      group.page_set_count ? entry_count / group.page_set_count : 0;
  group.pages.reserve(entry_count);
  for (std::uint32_t i = 0; i < entry_count; ++i) {
    const char* entry = data + 40 + i * 20;
    PageEntry page;
    page.column_id = GetLE32(entry);
    page.page_ordinal = GetLE32(entry + 4);
    page.first_row_ordinal = GetLE32(entry + 8);
    page.row_count = GetLE32(entry + 12);
    page.page_bytes = GetLE32(entry + 16);
    if (page.column_id != i % columns || page.page_ordinal != i / columns)
        return MakeError(ErrorCode::kCorruption,
                         "noncanonical group page directory");
    group.pages.push_back(page);
  }
  return group;
}


inline const PageEntry* FindGroupPage(const GroupDescriptor& group,
                               std::uint32_t column, std::uint32_t ordinal) {
    if (!group.page_set_count || ordinal >= group.page_set_count ||
        group.pages.size() % group.page_set_count)
        return nullptr;
    const auto columns = group.pages.size() / group.page_set_count;
    if (column >= columns) return nullptr;
    const auto& page = group.pages[std::size_t(ordinal) * columns + column];
    return page.column_id == column && page.page_ordinal == ordinal ? &page
                                                                    : nullptr;
}

inline optional_ptr<const PageEntry> FindGroupPrimaryPage(const GroupDescriptor &group, uint32_t row) {
    if (row >= group.row_count || group.pages.empty()) {
        return nullptr;
    }
    const auto &first = group.pages.front();
    if (first.column_id == 0 && row >= first.first_row_ordinal && row - first.first_row_ordinal < first.row_count) {
        return &first;
    }
    // The validated directory has aligned columns and contiguous primary pages.
    const auto page =
        std::lower_bound(group.pages.begin(), group.pages.end(), row, [](const PageEntry &entry, uint32_t ordinal) {
            return uint64_t(entry.first_row_ordinal) + entry.row_count <= ordinal;
        });
    if (page == group.pages.end() || page->column_id != 0 || row < page->first_row_ordinal ||
        row - page->first_row_ordinal >= page->row_count) {
        return nullptr;
    }
    return &*page;
}


inline Result<void> ValidateGroup(std::size_t column_count, const GroupDescriptor& group) {
  if (!group.row_group_id ||
      group.row_group_id == std::numeric_limits<std::uint32_t>::max())
    return MakeError(ErrorCode::kCorruption, "reserved group ID");
  if (std::uint64_t(group.page_set_count) * column_count !=
      group.pages.size())
    return MakeError(ErrorCode::kCorruption, "group page directory dimensions");
  std::vector<bool> seen(group.pages.size());
  std::vector<const PageEntry*> pk(group.page_set_count);
  std::uint64_t bytes = 0;
  for (const auto& page : group.pages) {
      if (FindGroupPage(group, page.column_id, page.page_ordinal) != &page)
          return MakeError(ErrorCode::kCorruption,
                           "noncanonical group page directory");
      if (page.column_id >= column_count ||
          page.page_ordinal >= group.page_set_count || !page.row_count ||
          std::uint64_t(page.first_row_ordinal) + page.row_count >
              group.row_count)
          return MakeError(ErrorCode::kCorruption, "group page range");
      auto index = std::size_t(page.page_ordinal) * column_count +
                   page.column_id;
      if (seen[index])
          return MakeError(ErrorCode::kCorruption, "duplicate group page");
      seen[index] = true;
      if (!page.column_id) pk[page.page_ordinal] = &page;
      bytes += page.page_bytes;
  }
  std::uint64_t rows = 0;
  for (const auto* page : pk) {
    if (!page || page->first_row_ordinal != rows)
      return MakeError(ErrorCode::kCorruption, "group row continuity");
    rows += page->row_count;
  }
  for (const auto& page : group.pages)
    if (page.first_row_ordinal != pk[page.page_ordinal]->first_row_ordinal ||
        page.row_count != pk[page.page_ordinal]->row_count)
      return MakeError(ErrorCode::kCorruption, "unaligned column pages");
  if (rows != group.row_count || bytes != group.bytes)
    return MakeError(ErrorCode::kCorruption, "group totals");
  return {};
}

} // namespace duckdb::rocks_storage::migration::codec
