#pragma once

#include "duckdb/rocksdb/storage_domain.hpp"

namespace duckdb {
namespace rocks_storage {
namespace synopsis {
enum class Coverage : uint8_t { SUPPORTED = 1, ABSENT = 2, UNSUPPORTED = 3, DIRTY = 4 };
inline constexpr uint32_t GROUP_PAGE = UINT32_MAX;
inline constexpr idx_t STRING_BYTES = 256;
inline constexpr idx_t MAX_ENCODED_BYTES = 1024;
inline constexpr idx_t PAGE_CANDIDATE_STRING_BYTES = (MAX_ENCODED_BYTES - 149 - 2 * STRING_BYTES) / 2;
struct ColumnSynopsis {
	uint32_t group = 0, column = 0, page = GROUP_PAGE, rows = 0;
	Coverage coverage = Coverage::SUPPORTED;
	bool has_null = false, has_non_null = false;
	std::optional<Value> minimum, maximum;
	bool every_page_has_null = false, every_page_has_non_null = false;
	std::optional<Value> max_page_minimum, min_page_maximum;
};
void MarkDirty(ColumnSynopsis &summary);
ColumnSynopsis Build(const StorageColumn &column, uint32_t group, uint32_t ordinal, uint32_t page, const Vector &values,
                     bool typed = false);
ColumnSynopsis Union(const StorageColumn &column, const ColumnSynopsis &a, const ColumnSynopsis &b);
bool MayMatch(const StorageColumn &column, const ColumnSynopsis &summary, const ColumnPredicate &predicate);
bool MayMatchAll(const StorageColumn &column, const ColumnSynopsis &summary,
                 std::span<const ColumnPredicate> predicates);
bool AllNonNullValuesMatch(const StorageColumn &column, const ColumnSynopsis &summary,
                           const ColumnPredicate &predicate);
bool EveryPageMayMatch(const StorageColumn &column, const ColumnSynopsis &summary, const ColumnPredicate &predicate);
string Encode(const StorageColumn &column, const ColumnSynopsis &summary, Allocator &allocator);
ColumnSynopsis Decode(const StorageColumn &column, std::string_view bytes, uint32_t group, uint32_t ordinal,
                      uint32_t page, uint32_t rows, Allocator &allocator, optional_ptr<DataChunk> scratch = nullptr,
                      std::span<uint8_t> scratch_bytes = {}, optional_ptr<VerifiedBasePages> verified = nullptr);
bool DecodeScratchEnabled();
bool GroupPageProofEnabled();
bool FilterProofEnabled();
} // namespace synopsis
} // namespace rocks_storage
} // namespace duckdb
