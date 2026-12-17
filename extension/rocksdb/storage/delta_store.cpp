#include "duckdb/rocksdb/delta_store.hpp"
#include "duckdb/rocksdb/storage_encoding.hpp"
#include "bitmap_codec.h"

#include <cstring>

namespace duckdb {
namespace rocks_storage {
namespace {
using namespace migration::codec;

void Require(bool condition, const char *message) {
	if (!condition) {
		throw InvalidInputException(message);
	}
}
uint32_t RangeEnd(const DeltaKey &key, DeltaRangeContext range) {
	ValidateDeltaKey(key);
	Require(key.column_id == range.column_ordinal && key.row_group_id < UINT32_MAX && range.rows_per_range > 0 &&
	            range.row_group_rows > 0 && range.row_group_rows <= UINT32_MAX,
	        "Invalid original Delta page identity");
	Require(key.row_range <= (range.row_group_rows - 1) / range.rows_per_range, "Delta range is outside its rowgroup");
	const auto first = key.row_range * range.rows_per_range;
	return uint32_t(first + MinValue<uint64_t>(range.rows_per_range, range.row_group_rows - first));
}
uint32_t Width(uint8_t type) {
	StorageLogicalType(type);
	return type == 3 ? 1 : 8;
}
void WriteOriginalColumnPageView(std::span<char> output, uint32_t group, uint32_t column, uint32_t page_ordinal,
                                 const ColumnPageView &plain) {
	const auto size = plain.decoded_length;
	StorageLogicalType(plain.physical_type);
	const auto validity = (uint64_t(plain.row_count) + 7) / 8;
	const auto offsets = plain.physical_type == 4 ? (uint64_t(plain.row_count) + 1) * 4 : 0;
	Require(output.size() >= 64 && size == output.size() - 64 && plain.compression == 0 && !plain.null_bitmap &&
	            plain.bytes.size() == size && validity + offsets <= size && size <= UINT32_MAX &&
	            (plain.physical_type == 4 || size - validity == uint64_t(plain.row_count) * Width(plain.physical_type)),
	        "Invalid original column page output");
	auto page = output.data();
	memset(page, 0, 64);
	PutLE32(page, 0x59485032);
	detail::StoreStorageUInt<detail::StorageByteOrder::LITTLE>(reinterpret_cast<data_ptr_t>(page + 4),
	                                                           COLUMN_PAGE_FORMAT_VERSION, 2);
	PutLE32(page + 8, group);
	PutLE32(page + 12, column);
	PutLE32(page + 16, page_ordinal);
	PutLE32(page + 20, uint32_t(plain.row_count));
	page[24] = char(plain.physical_type);
	page[25] = plain.physical_type == 4 ? 1 : 0;
	PutLE32(page + 28, uint32_t(size - validity - offsets));
	PutLE32(page + 32, uint32_t(validity));
	PutLE32(page + 36, uint32_t(offsets));
	if (size && page + 64 != plain.bytes.data()) {
		memcpy(page + 64, plain.bytes.data(), size);
	}
	for (idx_t index = 0; index < validity; ++index) {
		page[64 + index] = char(~uint8_t(page[64 + index]));
	}
	if (plain.row_count % 8) {
		page[64 + validity - 1] &= char((1U << (plain.row_count % 8)) - 1);
	}
}
} // namespace

void WriteOriginalColumnPage(std::span<char> output, uint32_t group, uint32_t column, uint32_t page_ordinal,
                             const EncodedColumnPage &plain) {
	WriteOriginalColumnPageView(output, group, column, page_ordinal, plain.View());
}

ColumnPageView ReadOriginalColumnPage(std::string_view bytes, uint32_t group, uint32_t column, uint32_t page_ordinal,
                                      uint32_t rows, idx_t limit) {
	Require(bytes.size() >= 64 && bytes.size() <= limit, "Original column page exceeds page_max_bytes");
	const auto page = bytes.data();
	const auto page_bytes = bytes.size();
	const auto type = uint8_t(page[24]);
	StorageLogicalType(type);
	Require(GetLE32(page) == 0x59485032 &&
	            detail::LoadStorageUInt<detail::StorageByteOrder::LITTLE>(reinterpret_cast<const_data_ptr_t>(page + 4),
	                                                                      2) == COLUMN_PAGE_FORMAT_VERSION &&
	            GetLE32(page + 8) == group && GetLE32(page + 12) == column && GetLE32(page + 16) == page_ordinal &&
	            GetLE32(page + 20) == rows,
	        "Invalid original Delta column page identity");
	const auto payload = GetLE32(page + 28), validity = GetLE32(page + 32), offsets = GetLE32(page + 36);
	Require(validity == (uint64_t(rows) + 7) / 8 && uint64_t(64) + validity + offsets + payload == page_bytes &&
	            (type == 4 ? uint64_t(offsets) == (uint64_t(rows) + 1) * 4
	                       : offsets == 0 && uint64_t(payload) == uint64_t(rows) * Width(type)),
	        "Invalid original Delta column dimensions");
	const auto values = page + 64 + validity + offsets;
	if (type == 4) {
		const auto strings = page + 64 + validity;
		Require(GetLE32(strings) == 0 && GetLE32(strings + uint64_t(rows) * 4) == payload,
		        "Invalid original Delta string extent");
		for (idx_t row = 0; row < rows; ++row) {
			Require(GetLE32(strings + row * 4) <= GetLE32(strings + (row + 1) * 4),
			        "Invalid original Delta string offsets");
		}
	} else if (type == 3) {
		for (idx_t row = 0; row < rows; ++row) {
			const bool is_null = (uint8_t(page[64 + row / 8]) >> (row % 8)) & 1;
			Require(is_null || values[row] == 0 || values[row] == 1, "Invalid original Delta bool value");
		}
	}
	return ColumnPageView {type,
	                       rows,
	                       uint16_t(type == 4 ? 2 : 1),
	                       0,
	                       std::nullopt,
	                       page_bytes - 64,
	                       std::string_view(page + 64, page_bytes - 64),
	                       true};
}

std::string_view EncodedDeltaRecord::View() const {
	return {reinterpret_cast<const char *>(bytes.get()), byte_count};
}
uint32_t DeltaRecordView::Count() const {
	return count;
}
DeltaPosition DeltaRecordView::Position(idx_t index) const {
	Require(index < count, "Delta position index out of bounds");
	uint32_t ordinal;
	Require(positions.select(uint32_t(index), &ordinal), "Delta position index out of bounds");
	return {ordinal};
}
const roaring::Roaring &DeltaRecordView::Positions() const {
	return positions;
}
roaring::Roaring DeltaRecordView::MergePositions(std::span<const DeltaPosition> updates) const {
	auto merged = positions;
	// Start with the same array or bitset containers as individual inserts before choosing the portable encoding.
	merged.removeRunCompression();
	for (const auto &update : updates) {
		merged.add(update.ordinal);
	}
	return merged;
}
const ColumnPageView &DeltaRecordView::Values() const {
	return values;
}
static EncodedDeltaRecord EncodeDeltaPayload(const DeltaKey &key, const roaring::Roaring &presence,
                                             const Vector &values, DeltaRangeContext range, Allocator &allocator,
                                             idx_t limit) {
	const auto encoded_positions = migration::EncodePositionSet(presence);
	Require(limit >= 96 && encoded_positions.size() <= limit - 96, "Original Delta page exceeds page_max_bytes");
	const auto payload_limit = limit - 96 - encoded_positions.size();
	EncodedDeltaRecord result {};
	const auto payload_offset = 96 + encoded_positions.size();
	auto plain = EncodeColumnPageInto(
	    values, 0, values.size(),
	    [&](idx_t size) {
		    result.byte_count = payload_offset + size;
		    result.bytes = allocator.Allocate(result.byte_count);
		    return std::span<uint8_t>(result.bytes.get() + payload_offset, size);
	    },
	    payload_limit);
	const auto page_bytes = 64 + plain.decoded_length;
	auto output = reinterpret_cast<char *>(result.bytes.get());
	PutLE32(output, 0x59484433);
	PutLE32(output + 4, DELTA_FORMAT_VERSION);
	PutLE32(output + 8, uint32_t(key.row_group_id));
	PutLE32(output + 12, range.column_ordinal);
	PutLE32(output + 16, uint32_t(key.row_range));
	PutLE32(output + 20, uint32_t(encoded_positions.size()));
	PutLE32(output + 24, uint32_t(page_bytes));
	PutLE32(output + 28, range.rows_per_range);
	memcpy(output + 32, encoded_positions.data(), encoded_positions.size());
	auto page = output + 32 + encoded_positions.size();
	WriteOriginalColumnPageView({page, page_bytes}, uint32_t(key.row_group_id), range.column_ordinal,
	                            uint32_t(key.row_range), plain);
	return result;
}

EncodedDeltaRecord EncodeDeltaRecord(const DeltaKey &key, std::span<const DeltaPosition> positions,
                                     const Vector &values, DeltaRangeContext range, Allocator &allocator, idx_t limit) {
	const auto end = RangeEnd(key, range);
	const auto first = key.row_range * range.rows_per_range;
	Require(!positions.empty() && positions.size() <= UINT32_MAX && positions.size() == values.size(),
	        "Invalid original Delta page dimensions");
	roaring::Roaring presence;
	for (idx_t index = 0; index < positions.size(); ++index) {
		Require(positions[index].ordinal >= first && positions[index].ordinal < end &&
		            (!index || positions[index - 1].ordinal < positions[index].ordinal),
		        "Invalid original Delta positions");
		presence.add(positions[index].ordinal);
	}
	return EncodeDeltaPayload(key, presence, values, range, allocator, limit);
}

EncodedDeltaRecord EncodeMergedDeltaRecord(const DeltaKey &key, const roaring::Roaring &presence, const Vector &values,
                                           DeltaRangeContext range, Allocator &allocator, idx_t limit) {
	const auto end = RangeEnd(key, range);
	Require(!presence.isEmpty() && presence.cardinality() == values.size(), "Invalid original Delta page dimensions");
	Require(presence.minimum() >= key.row_range * range.rows_per_range && presence.maximum() < end,
	        "Invalid original Delta positions");
	return EncodeDeltaPayload(key, presence, values, range, allocator, limit);
}

ColumnDeltaEnvelope InspectColumnDeltaEnvelope(const DeltaKey &key, std::string_view bytes, DeltaRangeContext range,
                                               idx_t columns) {
	const auto end = RangeEnd(key, range);
	Require(key.column_id < columns, "Invalid original Delta column ordinal");
	Require(bytes.size() >= 32, "Invalid original Delta envelope size");
	const auto data = bytes.data();
	Require(GetLE32(data) == 0x59484433 && GetLE32(data + 4) == DELTA_FORMAT_VERSION &&
	            GetLE32(data + 8) == key.row_group_id && GetLE32(data + 12) == range.column_ordinal &&
	            GetLE32(data + 16) == key.row_range && GetLE32(data + 28) == range.rows_per_range,
	        "Invalid original Delta header");
	const auto position_bytes = GetLE32(data + 20), page_bytes = GetLE32(data + 24);
	Require(position_bytes && page_bytes && uint64_t(32) + position_bytes + page_bytes == bytes.size(),
	        "Invalid original Delta lengths");
	return {bytes.substr(32, position_bytes), bytes.substr(idx_t(32) + position_bytes, page_bytes), end};
}

DeltaRecordView DecodeDeltaRecord(const DeltaKey &key, std::string_view bytes, DeltaRangeContext range, idx_t limit) {
	Require(bytes.size() <= limit, "Original Delta page exceeds page_max_bytes");
	const auto envelope = InspectColumnDeltaEnvelope(key, bytes, range, UINT32_MAX);
	Require(envelope.values.size() >= 64, "Invalid original Delta lengths");
	const auto first = key.row_range * range.rows_per_range;
	migration::PositionSetResourceLimits limits;
	limits.max_input_bytes = limit;
	auto positions = migration::DecodePositionSet(envelope.positions, envelope.end_row, limits);
	Require(positions.ok(), positions.ok() ? "" : positions.error().message.c_str());
	Require(!positions.value().isEmpty() && positions.value().minimum() >= first,
	        "Invalid original Delta position range");
	DeltaRecordView result;
	result.count = uint32_t(positions.value().cardinality());
	result.positions = std::move(positions.value());
	result.values = ReadOriginalColumnPage(envelope.values, uint32_t(key.row_group_id), range.column_ordinal,
	                                       uint32_t(key.row_range), result.count, limit);
	return result;
}
} // namespace rocks_storage
} // namespace duckdb
