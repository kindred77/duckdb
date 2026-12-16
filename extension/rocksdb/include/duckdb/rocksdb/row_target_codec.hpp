#pragma once

#include "duckdb/rocksdb/storage_contracts.hpp"
#include <span>

namespace duckdb {
namespace rocks_storage {

// The private destination must not overlap the key. Validation precedes all writes.
void EncodeRowTargetInto(CatalogId catalog, TableId table, std::string_view key, const RowLocation &location,
                         std::span<char> destination);
void EncodeRowTargetInto(const RowTarget &target, std::span<char> destination);

} // namespace rocks_storage
} // namespace duckdb
