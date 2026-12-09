#pragma once

#include "duckdb/rocksdb/base_codec.hpp"
#include "duckdb/rocksdb/storage_contracts.hpp"

#include <optional>
#include <span>
#include <roaring/roaring.hh>

namespace duckdb {
namespace rocks_storage {

enum class MutationKind : uint8_t { INSERT = 1, UPDATE = 2, DELETE = 3 };

constexpr uint16_t DELTA_FORMAT_VERSION = 4;

struct DeltaPosition {
	uint32_t ordinal;
	RowIncarnation incarnation;
	uint32_t operation_ordinal;
	bool operator==(const DeltaPosition &) const = default;
};

struct DeltaRangeContext {
	uint32_t rows_per_range;
	uint64_t row_group_rows;
};

struct EncodedDeltaRecord {
	AllocatedData bytes;
	idx_t byte_count;
	std::string_view View() const;
};

// Values borrow the source bytes; positions own the original portable Roaring decode.
class DeltaRecordView {
public:
	MutationKind Kind() const;
	uint32_t Count() const;
	DeltaPosition Position(idx_t index) const;
	const std::optional<ColumnPageView> &Values() const;

private:
	friend DeltaRecordView DecodeDeltaRecord(const DeltaKey &, std::string_view, DeltaRangeContext, idx_t);
	MutationKind kind;
	uint32_t count;
	roaring::Roaring positions;
	std::string_view identities;
	std::optional<ColumnPageView> values;
};

EncodedDeltaRecord EncodeDeltaRecord(const DeltaKey &key, MutationKind kind, std::span<const DeltaPosition> positions,
                                     std::optional<ColumnPageView> values, DeltaRangeContext range,
                                     Allocator &allocator, idx_t max_record_bytes);
DeltaRecordView DecodeDeltaRecord(const DeltaKey &key, std::string_view bytes, DeltaRangeContext range,
                                  idx_t max_record_bytes);

} // namespace rocks_storage
} // namespace duckdb
