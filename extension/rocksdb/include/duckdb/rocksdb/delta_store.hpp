#pragma once

#include "duckdb/rocksdb/column_page_codec.hpp"
#include "duckdb/rocksdb/storage_contracts.hpp"

#include <span>
#include <roaring/roaring.hh>

namespace duckdb {
namespace rocks_storage {

enum class MutationKind : uint8_t { INSERT = 1, UPDATE = 2, DELETE = 3 };

constexpr uint16_t DELTA_FORMAT_VERSION = COLUMN_PAGE_FORMAT_VERSION;

struct DeltaPosition {
	uint32_t ordinal;
	bool operator==(const DeltaPosition &) const = default;
};

struct DeltaRangeContext {
	uint32_t rows_per_range;
	uint64_t row_group_rows;
	uint32_t column_ordinal;
};

struct EncodedDeltaRecord {
	AllocatedData bytes;
	idx_t byte_count;
	std::string_view View() const;
};

struct ColumnDeltaEnvelope {
	std::string_view positions;
	std::string_view values;
	uint32_t end_row;
};

// Borrowed metadata only; readers that evaluate cells must validate both payloads.
ColumnDeltaEnvelope InspectColumnDeltaEnvelope(const DeltaKey &key, std::string_view bytes, DeltaRangeContext range,
                                               idx_t columns);

// Values borrow the source bytes; positions own the original portable Roaring decode.
class DeltaRecordView {
public:
	uint32_t Count() const;
	DeltaPosition Position(idx_t index) const;
	const roaring::Roaring &Positions() const;
	roaring::Roaring MergePositions(std::span<const DeltaPosition> updates) const;
	const ColumnPageView &Values() const;

private:
	friend DeltaRecordView DecodeDeltaRecord(const DeltaKey &, std::string_view, DeltaRangeContext, idx_t);
	uint32_t count;
	roaring::Roaring positions;
	ColumnPageView values;
};

EncodedDeltaRecord EncodeDeltaRecord(const DeltaKey &key, std::span<const DeltaPosition> positions,
                                     const Vector &values, DeltaRangeContext range, Allocator &allocator,
                                     idx_t page_max_bytes);
// The merge builds this set by adding ordinals, with values ordered by rank.
EncodedDeltaRecord EncodeMergedDeltaRecord(const DeltaKey &key, const roaring::Roaring &positions, const Vector &values,
                                           DeltaRangeContext range, Allocator &allocator, idx_t page_max_bytes);
DeltaRecordView DecodeDeltaRecord(const DeltaKey &key, std::string_view bytes, DeltaRangeContext range,
                                  idx_t page_max_bytes);

} // namespace rocks_storage
} // namespace duckdb
