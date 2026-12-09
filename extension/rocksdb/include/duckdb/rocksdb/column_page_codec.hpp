#pragma once

#include "duckdb/rocksdb/base_codec.hpp"

namespace duckdb {
namespace rocks_storage {

constexpr uint16_t COLUMN_PAGE_FORMAT_VERSION = 6;

// Original 64-byte envelope shared by Delta values and synopsis extrema.
void WriteOriginalColumnPage(std::span<char> output, uint32_t group, uint32_t column, uint32_t page,
                             const EncodedColumnPage &values);
// The view borrows encoded bytes; Native DecodeColumnPage validates and owns values.
ColumnPageView ReadOriginalColumnPage(std::string_view input, uint32_t group, uint32_t column, uint32_t page,
                                      uint32_t rows, idx_t max_page_bytes);

} // namespace rocks_storage
} // namespace duckdb
