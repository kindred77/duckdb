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
} // namespace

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
const ColumnPageView &DeltaRecordView::Values() const {
	return values;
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
	const auto encoded_positions = migration::EncodePositionSet(presence);
	Require(limit >= 96 && encoded_positions.size() <= limit - 96, "Original Delta page exceeds page_max_bytes");
	const auto payload_limit = limit - 96 - encoded_positions.size();
	auto plain = EncodeColumnPage(values, 0, values.size(), allocator, payload_limit, false);
	const auto size = plain.decoded_length;
	const auto page_bytes = 64 + size;
	EncodedDeltaRecord result {allocator.Allocate(32 + encoded_positions.size() + page_bytes),
	                           32 + encoded_positions.size() + page_bytes};
	auto output = reinterpret_cast<char *>(result.bytes.get());
	memset(output, 0, result.byte_count);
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
	PutLE32(page, 0x59485032);
	detail::StoreStorageUInt<detail::StorageByteOrder::LITTLE>(reinterpret_cast<data_ptr_t>(page + 4),
	                                                           DELTA_FORMAT_VERSION, 2);
	PutLE32(page + 8, uint32_t(key.row_group_id));
	PutLE32(page + 12, range.column_ordinal);
	PutLE32(page + 16, uint32_t(key.row_range));
	PutLE32(page + 20, uint32_t(values.size()));
	page[24] = char(plain.physical_type);
	page[25] = plain.physical_type == 4 ? 1 : 0;
	const auto validity = (values.size() + 7) / 8;
	const auto offsets = plain.physical_type == 4 ? (values.size() + 1) * 4 : 0;
	PutLE32(page + 28, uint32_t(size - validity - offsets));
	PutLE32(page + 32, uint32_t(validity));
	PutLE32(page + 36, uint32_t(offsets));
	memcpy(page + 64, plain.bytes.get(), size);
	for (idx_t index = 0; index < validity; ++index) {
		page[64 + index] = char(~uint8_t(page[64 + index]));
	}
	if (values.size() % 8) {
		page[64 + validity - 1] &= char((1U << (values.size() % 8)) - 1);
	}
	return result;
}
DeltaRecordView DecodeDeltaRecord(const DeltaKey &key, std::string_view bytes, DeltaRangeContext range, idx_t limit) {
	const auto end = RangeEnd(key, range);
	const auto first = key.row_range * range.rows_per_range;
	Require(bytes.size() >= 32 && bytes.size() <= limit, "Original Delta page exceeds page_max_bytes");
	const auto data = bytes.data();
	Require(GetLE32(data) == 0x59484433 && GetLE32(data + 4) == DELTA_FORMAT_VERSION &&
	            GetLE32(data + 8) == key.row_group_id && GetLE32(data + 12) == range.column_ordinal &&
	            GetLE32(data + 16) == key.row_range && GetLE32(data + 28) == range.rows_per_range,
	        "Invalid original Delta header");
	const auto position_bytes = GetLE32(data + 20), page_bytes = GetLE32(data + 24);
	Require(position_bytes && page_bytes >= 64 && uint64_t(32) + position_bytes + page_bytes == bytes.size(),
	        "Invalid original Delta lengths");
	migration::PositionSetResourceLimits limits;
	limits.max_input_bytes = limit;
	auto positions = migration::DecodePositionSet(bytes.substr(32, position_bytes), end, limits);
	Require(positions.ok(), positions.ok() ? "" : positions.error().message.c_str());
	Require(!positions.value().isEmpty() && positions.value().minimum() >= first,
	        "Invalid original Delta position range");
	DeltaRecordView result;
	result.count = uint32_t(positions.value().cardinality());
	result.positions = std::move(positions.value());
	const auto page = data + 32 + position_bytes;
	const auto type = uint8_t(page[24]);
	StorageLogicalType(type);
	Require(GetLE32(page) == 0x59485032 &&
	            detail::LoadStorageUInt<detail::StorageByteOrder::LITTLE>(reinterpret_cast<const_data_ptr_t>(page + 4),
	                                                                      2) == DELTA_FORMAT_VERSION &&
	            GetLE32(page + 8) == key.row_group_id && GetLE32(page + 12) == range.column_ordinal &&
	            GetLE32(page + 16) == key.row_range && GetLE32(page + 20) == result.count,
	        "Invalid original Delta column page identity");
	const auto payload = GetLE32(page + 28), validity = GetLE32(page + 32), offsets = GetLE32(page + 36);
	Require(validity == (uint64_t(result.count) + 7) / 8 && uint64_t(64) + validity + offsets + payload == page_bytes &&
	            (type == 4 ? uint64_t(offsets) == (uint64_t(result.count) + 1) * 4
	                       : offsets == 0 && uint64_t(payload) == uint64_t(result.count) * Width(type)),
	        "Invalid original Delta column dimensions");
	const auto values = page + 64 + validity + offsets;
	if (type == 4) {
		const auto strings = page + 64 + validity;
		Require(GetLE32(strings) == 0 && GetLE32(strings + uint64_t(result.count) * 4) == payload,
		        "Invalid original Delta string extent");
		for (idx_t row = 0; row < result.count; ++row) {
			Require(GetLE32(strings + row * 4) <= GetLE32(strings + (row + 1) * 4),
			        "Invalid original Delta string offsets");
		}
	} else if (type == 3) {
		for (idx_t row = 0; row < result.count; ++row) {
			const bool is_null = (uint8_t(page[64 + row / 8]) >> (row % 8)) & 1;
			Require(is_null || values[row] == 0 || values[row] == 1, "Invalid original Delta bool value");
		}
	}
	result.values = ColumnPageView {type,
	                                result.count,
	                                uint16_t(type == 4 ? 2 : 1),
	                                0,
	                                std::nullopt,
	                                page_bytes - 64,
	                                std::string_view(page + 64, page_bytes - 64),
	                                true};
	return result;
}
} // namespace rocks_storage
} // namespace duckdb
