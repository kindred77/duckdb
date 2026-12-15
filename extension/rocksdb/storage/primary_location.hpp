#pragma once

#include "bitmap_codec.h"

#include <string_view>

namespace duckdb::rocks_storage::migration::codec {
struct RowLocation {
  std::uint32_t group_id = 0;
  std::uint32_t row_ordinal = 0;
};

inline Result<RowLocation> DecodeRowLocation(std::string_view encoded) {
  if (encoded.size() != 8) {
    return MakeError(ErrorCode::kCorruption,
                     "column-page pk index size mismatch");
  }
  RowLocation index;
  index.group_id = GetLE32(encoded.data());
  index.row_ordinal = GetLE32(encoded.data() + 4);
  return index;
}

inline std::string EncodeRowLocation(const RowLocation& location) {
  std::string encoded(8, '\0');
  PutLE32(encoded.data(), location.group_id);
  PutLE32(encoded.data() + 4, location.row_ordinal);
  return encoded;
}

} // namespace duckdb::rocks_storage::migration::codec
