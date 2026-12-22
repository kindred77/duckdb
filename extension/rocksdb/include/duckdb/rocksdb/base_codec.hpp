#pragma once

#include "duckdb/common/allocator.hpp"
#include "duckdb/common/types/vector.hpp"

#include <string_view>
#include <optional>
#include <span>
#include <functional>

namespace duckdb {
class DataChunk;
class BufferHandle;
namespace rocks_storage {

struct ColumnPageView {
	uint8_t physical_type;
	uint32_t row_count;
	uint16_t encoding;
	uint8_t compression;
	// Delta omits this count; canonical validity and NULL payloads are still checked.
	std::optional<uint32_t> null_count;
	uint64_t decoded_length;
	std::string_view bytes;
	bool null_bitmap = false;
};

void DecompressColumnPage(std::string_view encoded, std::span<uint8_t> destination);

struct EncodedColumnPage {
	uint8_t physical_type;
	uint32_t row_count;
	uint16_t encoding;
	uint8_t compression;
	uint32_t null_count;
	idx_t decoded_length;
	AllocatedData bytes;
	idx_t byte_count;

	ColumnPageView View() const;
};

// One registry is shared by Base and Delta. Unknown types and encodings are rejected.
uint8_t StoragePhysicalType(const LogicalType &type);
LogicalType StorageLogicalType(uint8_t physical_type);
struct ColumnScatterPosition {
	idx_t source;
	idx_t target;
};
void ScatterStorageColumn(const Vector &source, std::span<const ColumnScatterPosition> positions, Vector &target);
idx_t ColumnPageDecodedSize(const Vector &input, idx_t offset, idx_t count, idx_t max_page_bytes);
// The callback owns admitted private storage; failure may modify it. The returned view borrows that storage.
ColumnPageView EncodeColumnPageInto(const Vector &input, idx_t offset, idx_t count,
                                    const std::function<std::span<uint8_t>(idx_t)> &destination, idx_t max_page_bytes);
EncodedColumnPage EncodeColumnPage(const Vector &input, idx_t offset, idx_t count, Allocator &allocator,
                                   idx_t max_page_bytes, bool compress = true);
// The destination is replaced only after complete validation and decoding.
void DecodeColumnPage(const ColumnPageView &page, Allocator &allocator, Vector &output, idx_t max_page_bytes);
// Reusable private workspace; decoded values must be copied before its next reuse.
void DecodeColumnPageInto(const ColumnPageView &page, Allocator &allocator, DataChunk &scratch,
                          std::span<uint8_t> scratch_bytes, idx_t max_page_bytes);
// A complete uncompressed string page transfers its pin to the private output vector.
void DecodePinnedStringPageInto(const ColumnPageView &page, Allocator &allocator, DataChunk &target,
                                idx_t max_page_bytes, BufferHandle &pin, bool append);

struct ColumnPageSlice {
	idx_t first;
	idx_t count;
};

// Validate the whole page and append a nonempty slice or the full page.
// Failure may modify the admitted private single-column workspace.
void AppendColumnPageInto(const ColumnPageView &page, Allocator &allocator, DataChunk &target,
                          std::span<uint8_t> scratch_bytes, idx_t max_page_bytes,
                          std::optional<ColumnPageSlice> slice = {});

// Initialize a fresh merge vector in increasing order. Keep the page alive through re-encoding.
void InitializeDeltaMergeColumn(const ColumnPageView &page, Allocator &allocator, Vector &target,
                                std::span<const idx_t> target_positions, idx_t max_page_bytes);

// Overlay a private merge vector. Keep the input alive and unchanged through re-encoding.
void ScatterDeltaMergeColumn(const Vector &source, std::span<const ColumnScatterPosition> positions, Vector &target);

// Fully decodes each source row into its mapped private flat target. Failure may modify the target.
void ScatterColumnPageInto(const ColumnPageView &page, Allocator &allocator, Vector &target,
                           std::span<const idx_t> target_positions, idx_t max_page_bytes);

struct ScanReadMetrics;
// Optional scatter scratch is private to the call and must not overlap the page, positions or target.
// Validate the entire page and scatter only a consecutive source range into private flat storage.
void ScatterColumnRangeInto(const ColumnPageView &page, Allocator &allocator, Vector &target, idx_t first_source,
                            std::span<const idx_t> target_positions, idx_t max_page_bytes,
                            optional_ptr<ScanReadMetrics> delta_metrics = nullptr, std::span<uint8_t> scratch = {});
// Validate the complete BIGINT, DOUBLE or VARCHAR page and scatter selected values into private flat storage.
void ScatterSelectedPageInto(const ColumnPageView &page, Allocator &allocator, Vector &target,
                             std::span<const ColumnScatterPosition> positions, idx_t max_page_bytes,
                             optional_ptr<ScanReadMetrics> delta_metrics = nullptr, std::span<uint8_t> scratch = {});

} // namespace rocks_storage
} // namespace duckdb
