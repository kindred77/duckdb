#include "duckdb/rocksdb/delta_store.hpp"
#include "duckdb/rocksdb/storage_encoding.hpp"
#include "position_set_codec.h"

#include <cstring>

namespace duckdb {
namespace rocks_storage {

namespace {
using detail::StorageByteOrder;

void Require(bool condition, const char *message) {
	if (!condition) {
		throw InvalidInputException(message);
	}
}

uint64_t RangeEnd(const DeltaKey &key, DeltaRangeContext range) {
	ValidateDeltaKey(key);
	Require(range.rows_per_range > 0 && range.row_group_rows > 0 && range.row_group_rows <= UINT32_MAX &&
	            key.row_group_id < UINT32_MAX,
	        "Invalid Delta row_group/range dimensions");
	Require(key.row_range <= (range.row_group_rows - 1) / range.rows_per_range, "Delta range is outside its row_group");
	const auto start = key.row_range * range.rows_per_range;
	return start + MinValue<uint64_t>(range.rows_per_range, range.row_group_rows - start);
}

void PositionValid(const DeltaPosition &position, uint64_t first, uint64_t end) {
	Require(position.ordinal >= first && position.ordinal < end && position.incarnation.creation_transaction > 0 &&
	            position.incarnation.creation_transaction != UINT64_MAX &&
	            position.incarnation.creation_ordinal != UINT64_MAX && position.operation_ordinal != UINT32_MAX,
	        "Invalid Delta position or row incarnation");
}

void ValueContract(const DeltaKey &key, MutationKind kind, uint32_t count, const std::optional<ColumnPageView> &values,
                   idx_t limit) {
	Require(kind == MutationKind::INSERT || kind == MutationKind::UPDATE, "Unknown Delta mutation kind");
	Require(key.name_space.domain == KeyDomain::DELTA, "Delta operation/domain mismatch");
	if (key.column_id == 0) {
		Require(kind == MutationKind::INSERT && !values, "System Delta records must contain only insert identities");
		return;
	}
	Require(values.has_value(), "User Delta column requires values");
	const auto &page = *values;
	StorageLogicalType(page.physical_type);
	Require(page.row_count == count && page.encoding == (page.physical_type == 4 ? 2 : 1) && page.compression <= 1 &&
	            page.decoded_length <= limit && page.bytes.size() <= limit &&
	            page.decoded_length >= uint64_t(count) / 8 + (count % 8 != 0) &&
	            (!page.null_count || *page.null_count <= count),
	        "Invalid Delta column page metadata");
	Require(page.compression == 0 ? page.bytes.size() == page.decoded_length
	                              : !page.bytes.empty() && page.decoded_length > 0,
	        "Invalid Delta column page length");
}
} // namespace

std::string_view EncodedDeltaRecord::View() const {
	return {reinterpret_cast<const char *>(bytes.get()), byte_count};
}
MutationKind DeltaRecordView::Kind() const {
	return kind;
}
uint32_t DeltaRecordView::Count() const {
	return count;
}
DeltaPosition DeltaRecordView::Position(idx_t index) const {
	Require(index < count, "Delta position index out of bounds");
	uint32_t position;
	Require(positions.select(uint32_t(index), &position), "Delta position index out of bounds");
	const auto identity = reinterpret_cast<const uint8_t *>(identities.data()) + index * 20;
	return {position,
	        {detail::LoadStorageUInt<StorageByteOrder::BIG>(identity, 8),
	         detail::LoadStorageUInt<StorageByteOrder::BIG>(identity + 8, 8)},
	        uint32_t(detail::LoadStorageUInt<StorageByteOrder::BIG>(identity + 16, 4))};
}
const std::optional<ColumnPageView> &DeltaRecordView::Values() const {
	return values;
}
EncodedDeltaRecord EncodeDeltaRecord(const DeltaKey &key, MutationKind kind, std::span<const DeltaPosition> positions,
                                     std::optional<ColumnPageView> values, DeltaRangeContext range,
                                     Allocator &allocator, idx_t limit) {
	const auto end = RangeEnd(key, range);
	const auto first = key.row_range * range.rows_per_range;
	Require(limit >= 40 && limit <= idx_t(INT32_MAX) && !positions.empty() && positions.size() <= UINT32_MAX / 20 &&
	            positions.size() <= (limit - 40) / 24,
	        "Delta record exceeds its byte/count budget");
	ValueContract(key, kind, uint32_t(positions.size()), values, limit);
	const auto value_size = values ? values->bytes.size() : 0;
	roaring::Roaring presence;
	for (idx_t i = 0; i < positions.size(); ++i) {
		PositionValid(positions[i], first, end);
		Require(i == 0 || positions[i - 1].ordinal < positions[i].ordinal,
		        "Delta positions must be strictly increasing");
		presence.add(positions[i].ordinal);
	}
	const auto encoded_positions = migration::EncodePositionSet(presence);
	const auto identity_size = positions.size() * 20;
	Require(encoded_positions.size() <= limit - 40 && identity_size <= limit - 40 - encoded_positions.size(),
	        "Delta positions exceed their record budget");
	const auto metadata_size = 40 + encoded_positions.size() + identity_size;
	Require(value_size <= limit - metadata_size, "Delta column batch exceeds its record budget");
	EncodedDeltaRecord result {allocator.Allocate(metadata_size + value_size), metadata_size + value_size};
	idx_t offset = 0;
	auto put = [&](uint64_t value, idx_t width) {
		detail::StoreStorageUInt<StorageByteOrder::BIG>(result.bytes.get() + offset, value, width);
		offset += width;
	};
	memcpy(result.bytes.get(), "YDV1", 4);
	offset = 4;
	put(DELTA_FORMAT_VERSION, 2);
	put(uint8_t(kind), 1);
	put(values ? values->physical_type : 0, 1);
	put(positions.size(), 4);
	put(encoded_positions.size(), 4);
	put(positions.size() * 20, 4);
	put(value_size, 8);
	put(values ? values->encoding : 0, 2);
	put(values ? values->compression : 0, 1);
	put(0, 1);
	put(values ? values->decoded_length : 0, 8);
	memcpy(result.bytes.get() + offset, encoded_positions.data(), encoded_positions.size());
	offset += encoded_positions.size();
	for (const auto &position : positions) {
		put(position.incarnation.creation_transaction, 8);
		put(position.incarnation.creation_ordinal, 8);
		put(position.operation_ordinal, 4);
	}
	if (values) {
		memcpy(result.bytes.get() + offset, values->bytes.data(), value_size);
	}
	return result;
}
DeltaRecordView DecodeDeltaRecord(const DeltaKey &key, std::string_view bytes, DeltaRangeContext range, idx_t limit) {
	const auto end = RangeEnd(key, range);
	const auto first = key.row_range * range.rows_per_range;
	Require(limit >= 40 && limit <= idx_t(INT32_MAX) && bytes.size() >= 40 && bytes.size() <= limit,
	        "Delta record exceeds its byte budget");
	detail::StorageRecordReader<StorageByteOrder::BIG> reader(bytes);
	reader.ReadHeader("YDV1", DELTA_FORMAT_VERSION);
	DeltaRecordView result;
	result.kind = MutationKind(reader.Get(1));
	const auto physical_type = uint8_t(reader.Get(1));
	result.count = uint32_t(reader.Get(4));
	const auto position_bytes = reader.Get(4);
	const auto identity_bytes = reader.Get(4);
	const auto value_bytes = reader.Get(8);
	const auto encoding = uint16_t(reader.Get(2));
	const auto compression = uint8_t(reader.Get(1));
	Require(reader.Get(1) == 0, "Unknown Delta reserved flags");
	const auto decoded_bytes = reader.Get(8);
	Require(result.count > 0 && result.count <= UINT32_MAX / 20 && position_bytes > 0 &&
	            identity_bytes == uint64_t(result.count) * 20 && position_bytes <= bytes.size() - 40 &&
	            identity_bytes <= bytes.size() - 40 - position_bytes &&
	            value_bytes == bytes.size() - 40 - position_bytes - identity_bytes,
	        "Invalid Delta record count or field lengths");
	const auto position_payload = reader.Take(position_bytes);
	migration::PositionSetResourceLimits position_limits;
	position_limits.max_input_bytes = limit;
	auto decoded_positions = migration::DecodePositionSet(position_payload, uint32_t(end), position_limits);
	Require(decoded_positions.ok(), decoded_positions.ok() ? "" : decoded_positions.error().message.c_str());
	result.positions = std::move(decoded_positions.value());
	Require(result.positions.cardinality() == result.count, "Delta position cardinality mismatch");
	result.identities = reader.Take(identity_bytes);
	auto payload = reader.Take(value_bytes);
	reader.End();
	if (key.column_id == 0) {
		Require(physical_type == 0 && encoding == 0 && compression == 0 && value_bytes == 0 && decoded_bytes == 0,
		        "System Delta record unexpectedly contains column values");
	} else {
		result.values =
		    ColumnPageView {physical_type, result.count, encoding, compression, std::nullopt, decoded_bytes, payload};
	}
	ValueContract(key, result.kind, result.count, result.values, limit);
	for (idx_t i = 0; i < result.count; ++i) {
		const auto position = result.Position(i);
		PositionValid(position, first, end);
		Require(i == 0 || result.Position(i - 1).ordinal < position.ordinal,
		        "Delta positions must be strictly increasing");
	}
	return result;
}

} // namespace rocks_storage
} // namespace duckdb
