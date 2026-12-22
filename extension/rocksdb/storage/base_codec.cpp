#include "duckdb/rocksdb/base_codec.hpp"
#include "duckdb/rocksdb/scan_read_metrics.hpp"
#include "duckdb/rocksdb/storage_encoding.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/storage/buffer/buffer_handle.hpp"
#include "lz4.hpp"
#include "string_offsets.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>

namespace duckdb {
namespace rocks_storage {

namespace {
struct DecodedColumnBuffer final : AuxiliaryDataHolder {
	explicit DecodedColumnBuffer(AllocatedData data) : data(std::move(data)) {
	}
	idx_t GetAllocationSize() const override {
		return data.GetSize();
	}
	AllocatedData data;
};

idx_t ValidityBytes(idx_t count) {
	return count / 8 + (count % 8 != 0);
}

uint64_t LoadLE(const_data_ptr_t data, idx_t width) {
	return detail::LoadStorageUInt<detail::StorageByteOrder::LITTLE>(data, width);
}

void StoreLE(data_ptr_t data, uint64_t value, idx_t width) {
	detail::StoreStorageUInt<detail::StorageByteOrder::LITTLE>(data, value, width);
}

bool Valid(const_data_ptr_t data, idx_t row) {
	return (data[row / 8] & (uint8_t(1) << (row % 8))) != 0;
}

template <class T>
idx_t Measure(const Vector &, idx_t, idx_t count, idx_t limit) {
	if (count > limit / sizeof(T)) {
		throw InvalidInputException("Column page exceeds its byte budget");
	}
	return count * sizeof(T);
}

template <>
idx_t Measure<string_t>(const Vector &input, idx_t offset, idx_t count, idx_t limit) {
	if (count + 1 > limit / sizeof(uint32_t)) {
		throw InvalidInputException("Column string offsets exceed their byte budget");
	}
	idx_t size = (count + 1) * sizeof(uint32_t);
	auto values = input.Values<string_t>();
	for (idx_t i = 0; i < count; ++i) {
		auto entry = values[offset + i];
		if (!entry.IsValid()) {
			continue;
		}
		auto length = entry.GetValue().GetSize();
		if (length > limit - size) {
			throw InvalidInputException("Column string page exceeds its byte budget");
		}
		size += length;
	}
	return size;
}

template <class T>
uint32_t EncodeValues(const Vector &input, idx_t offset, idx_t count, data_ptr_t data) {
	auto values = input.Values<T>();
	auto payload = data + ValidityBytes(count);
	uint32_t nulls = 0;
	for (idx_t i = 0; i < count; ++i) {
		auto entry = values[offset + i];
		if (!entry.IsValid()) {
			++nulls;
			continue;
		}
		data[i / 8] |= uint8_t(1) << (i % 8);
		uint64_t bits;
		if constexpr (std::is_same<T, double>::value) {
			bits = std::bit_cast<uint64_t>(entry.GetValue());
		} else {
			bits = uint64_t(entry.GetValue());
		}
		StoreLE(payload + i * sizeof(T), bits, sizeof(T));
	}
	return nulls;
}

template <>
uint32_t EncodeValues<string_t>(const Vector &input, idx_t offset, idx_t count, data_ptr_t data) {
	auto values = input.Values<string_t>();
	auto offsets = data + ValidityBytes(count);
	StoreLE(offsets, 0, sizeof(uint32_t));
	auto payload = offsets + (count + 1) * sizeof(uint32_t);
	uint32_t nulls = 0;
	uint32_t position = 0;
	for (idx_t i = 0; i < count; ++i) {
		auto entry = values[offset + i];
		if (entry.IsValid()) {
			data[i / 8] |= uint8_t(1) << (i % 8);
			auto value = entry.GetValue();
			memcpy(payload + position, value.GetData(), value.GetSize());
			position += value.GetSize();
		} else {
			++nulls;
		}
		StoreLE(offsets + (i + 1) * sizeof(uint32_t), position, sizeof(uint32_t));
	}
	return nulls;
}

template <class T>
class ColumnScatterWriter;

template <class T, class WRITER>
void DecodeFixedValues(const_data_ptr_t data, const_data_ptr_t validity, idx_t count, idx_t size, WRITER &writer) {
	const auto validity_size = ValidityBytes(count);
	if (size < validity_size || (size - validity_size) / sizeof(T) != count ||
	    (size - validity_size) % sizeof(T) != 0) {
		throw InvalidInputException("Invalid fixed-width column page length");
	}
	if constexpr (std::is_same_v<WRITER, ColumnScatterWriter<T>> &&
	              (std::is_same_v<T, int64_t> || std::is_same_v<T, double>)) {
		if (writer.TryWriteNumbers(data + validity_size, validity, count)) {
			return;
		}
	}
	for (idx_t i = 0; i < count; ++i) {
		auto bits = LoadLE(data + validity_size + i * sizeof(T), sizeof(T));
		if (!Valid(validity, i)) {
			if (bits != 0) {
				throw InvalidInputException("Nonzero payload for a NULL column value");
			}
			writer.WriteNull();
		} else if constexpr (std::is_same<T, double>::value) {
			writer.WriteValue(std::bit_cast<double>(bits));
		} else if constexpr (std::is_same<T, bool>::value) {
			if (bits > 1) {
				throw InvalidInputException("Invalid boolean column value");
			}
			writer.WriteValue(bits != 0);
		} else {
			writer.WriteValue(std::bit_cast<int64_t>(bits));
		}
	}
}

template <bool MERGE = false, class WRITER>
void DecodeStringValues(const_data_ptr_t data, const_data_ptr_t validity, idx_t count, idx_t size, Vector &result,
                        WRITER &writer, optional_ptr<AllocatedData> decoded,
                        std::span<const idx_t> merge_positions = {}, bool owns_payload = false) {
	const auto validity_size = ValidityBytes(count);
	if (size < validity_size || count + 1 > (size - validity_size) / sizeof(uint32_t)) {
		throw InvalidInputException("Invalid string column offsets length");
	}
	auto offsets = data + validity_size;
	auto payload = offsets + (count + 1) * sizeof(uint32_t);
	const auto payload_size = size - validity_size - (count + 1) * sizeof(uint32_t);
	if (LoadLE(offsets, 4) != 0 || LoadLE(offsets + count * 4, 4) != payload_size) {
		throw InvalidInputException("Invalid string column offset endpoints");
	}
	if constexpr (std::is_same_v<WRITER, ColumnScatterWriter<string_t>>) {
		if (writer.TryWriteStrings(offsets, payload, validity, count)) {
			return;
		}
	}
	if constexpr (!MERGE && std::is_same_v<WRITER, VectorWriter<string_t>>) {
		// Copy a dense string payload into the result heap before the input pin is released.
		if (!owns_payload && !decoded && count && payload_size / count > string_t::INLINE_LENGTH * 2 &&
		    payload_size <= UINT32_MAX) {
			const auto copy = writer.GetHeap().AddBlobToHeap(reinterpret_cast<const char *>(payload), payload_size);
			payload = const_data_ptr_cast(copy.GetData());
			owns_payload = true;
		}
	}
	idx_t output = 0;
	idx_t previous = 0;
	for (idx_t i = 0; i < count; ++i) {
		const auto next = LoadLE(offsets + (i + 1) * 4, 4);
		if (next < previous || next > payload_size) {
			throw InvalidInputException("Invalid string column offset range");
		}
		if constexpr (MERGE) {
			while (output < merge_positions[i]) {
				writer.WriteNull();
				++output;
			}
			++output;
		}
		if (!Valid(validity, i)) {
			if (next != previous) {
				throw InvalidInputException("Nonempty payload for a NULL string");
			}
			writer.WriteNull();
		} else if constexpr (std::is_same_v<WRITER, ColumnScatterWriter<string_t>>) {
			writer.WriteValue(reinterpret_cast<const char *>(payload + previous), uint32_t(next - previous));
		} else {
			auto value = string_t(reinterpret_cast<const char *>(payload + previous), uint32_t(next - previous));
			if (decoded && !value.IsInlined()) {
				if (StringVector::GetStringAllocator(result).IsEmpty()) {
					result.AddAuxiliaryData(make_uniq<DecodedColumnBuffer>(std::move(*decoded)));
					owns_payload = true;
				}
				decoded = nullptr;
			}
			if (owns_payload || MERGE) {
				writer.WriteStringRef(value);
			} else {
				writer.WriteValue(value);
			}
		}
		previous = next;
	}
	if constexpr (MERGE) {
		while (output < result.size()) {
			writer.WriteNull();
			++output;
		}
	}
}

struct ScatterRange {
	idx_t first;
	std::span<const idx_t> positions;
	optional_ptr<ScanReadMetrics> delta_metrics;
	bool borrow_strings = false;
	bool all_valid = false;
	std::span<const ColumnScatterPosition> selected = {};
	idx_t append_count = 0;
	idx_t append_offset = 0;

	idx_t Size() const {
		return append_count ? append_count : positions.size();
	}
	idx_t Target(idx_t index) const {
		return append_count ? append_offset + index : positions[index];
	}
};

template <class FUNC>
void CheckNumericNulls(const_data_ptr_t payload, const_data_ptr_t valid, idx_t count, idx_t width, FUNC on_null) {
	auto check_null = [&](idx_t row) {
		if (LoadLE(payload + row * width, width) != 0) {
			throw InvalidInputException("Nonzero payload for a NULL column value");
		}
		on_null(row);
	};
	idx_t first = 0;
	for (; count - first >= 64; first += 64) {
		auto nulls = ~LoadLE(valid + first / 8, sizeof(uint64_t));
		while (nulls) {
			check_null(first + std::countr_zero(nulls));
			nulls &= nulls - 1;
		}
	}
	for (; first < count; ++first) {
		if (!Valid(valid, first)) {
			check_null(first);
		}
	}
}

template <class T>
class ColumnScatterWriter {
public:
	ColumnScatterWriter(Vector &target, const ScatterRange &range)
	    : writer(target), validity(FlatVector::ValidityMutable(target)), range(range) {
	}
	bool TryWriteNumbers(const_data_ptr_t payload, const_data_ptr_t valid, idx_t count) {
		if (range.selected.empty() && range.positions.size() == count) {
			return false;
		}
		// BIGINT and DOUBLE accept every bit pattern, but even unselected NULLs require zero payloads.
		if (!range.all_valid) {
			CheckNumericNulls(payload, valid, count, sizeof(T), [](idx_t) {});
		}
		auto write = [&](idx_t source, idx_t target) {
			if (!range.all_valid && !Valid(valid, source)) {
				writer.SetInvalid(target);
				return;
			}
			writer[target] = std::bit_cast<T>(LoadLE(payload + source * sizeof(T), sizeof(T)));
			validity.SetValid(target);
		};
		if (!range.selected.empty()) {
			for (const auto &entry : range.selected) {
				write(entry.source, entry.target);
			}
		} else {
			for (idx_t i = 0; i < range.Size(); ++i) {
				write(range.first + i, range.Target(i));
			}
		}
		return true;
	}
	bool TryWriteStrings(const_data_ptr_t offsets, const_data_ptr_t payload, const_data_ptr_t valid, idx_t count) {
		if (range.selected.empty() && (!range.all_valid || range.positions.size() == count)) {
			return false;
		}
		if (!StringOffsetsOrdered(offsets, count)) {
			throw InvalidInputException("Invalid string column offset range");
		}
		if (!range.selected.empty()) {
			if (!range.all_valid) {
				for (idx_t i = 0; i < count; ++i) {
					if (!Valid(valid, i) && LoadLE(offsets + i * 4, 4) != LoadLE(offsets + (i + 1) * 4, 4)) {
						throw InvalidInputException("Nonempty payload for a NULL string");
					}
				}
			}
			for (const auto &entry : range.selected) {
				if (!range.all_valid && !Valid(valid, entry.source)) {
					writer.SetInvalid(entry.target);
					continue;
				}
				const auto start = LoadLE(offsets + entry.source * 4, 4);
				const auto end = LoadLE(offsets + (entry.source + 1) * 4, 4);
				writer[entry.target] = string_t(reinterpret_cast<const char *>(payload + start), uint32_t(end - start));
				validity.SetValid(entry.target);
			}
			return true;
		}
		auto previous = LoadLE(offsets + range.first * 4, 4);
		for (idx_t i = 0; i < range.Size(); ++i) {
			const auto end = LoadLE(offsets + (range.first + i + 1) * 4, 4);
			const auto index = range.Target(i);
			writer[index] = string_t(reinterpret_cast<const char *>(payload + previous), uint32_t(end - previous));
			validity.SetValid(index);
			previous = end;
		}
		return true;
	}
	template <class... ARGS>
	void WriteValue(ARGS... args) {
		const auto source = next++;
		if (source < range.first || source - range.first >= range.Size()) {
			return;
		}
		const auto index = range.Target(source - range.first);
		// Construct strings only after checking the source range.
		writer[index] = T(args...);
		validity.SetValid(index);
	}
	void WriteNull() {
		const auto source = next++;
		if (source >= range.first && source - range.first < range.Size()) {
			writer.SetInvalid(range.Target(source - range.first));
		}
	}

private:
	VectorScatterWriter<T> writer;
	ValidityMask &validity;
	const ScatterRange &range;
	idx_t next = 0;
};

template <class T, class WRITER>
void DecodeValuesWithWriter(const_data_ptr_t data, const_data_ptr_t validity, idx_t count, idx_t size, Vector &result,
                            WRITER &writer, optional_ptr<AllocatedData> decoded) {
	if constexpr (std::is_same<T, string_t>::value) {
		DecodeStringValues(data, validity, count, size, result, writer, decoded);
	} else {
		DecodeFixedValues<T>(data, validity, count, size, writer);
	}
}

template <class T>
void DecodeValues(const_data_ptr_t data, const_data_ptr_t validity, idx_t count, idx_t size, Vector &result,
                  idx_t offset, optional_ptr<AllocatedData> decoded, optional_ptr<const ScatterRange> positions) {
	if (positions) {
		if constexpr (std::is_same<T, string_t>::value) {
			if (positions->borrow_strings && count) {
				auto writer = FlatVector::Writer<string_t>(result, result.size());
				DecodeStringValues<true>(data, validity, count, size, result, writer, nullptr, positions->positions);
				return;
			}
		}
		ColumnScatterWriter<T> writer(result, *positions);
		DecodeValuesWithWriter<T>(data, validity, count, size, result, writer, nullptr);
	} else {
		auto writer = FlatVector::Writer<T>(result, count, offset);
		DecodeValuesWithWriter<T>(data, validity, count, size, result, writer, decoded);
	}
}

template <class T>
void ScatterValues(const Vector &source, std::span<const ColumnScatterPosition> positions, Vector &target) {
	auto values = source.Values<T>();
	auto writer = FlatVector::ScatterWriter<T>(target);
	auto &validity = FlatVector::ValidityMutable(target);
	for (const auto &position : positions) {
		auto entry = values[position.source];
		if (entry.IsValid()) {
			writer[position.target] = entry.GetValue();
			validity.SetValid(position.target);
		} else {
			writer.SetInvalid(position.target);
		}
	}
}

struct ColumnCodec {
	LogicalTypeId logical_type;
	uint8_t physical_type;
	uint16_t encoding;
	idx_t (*measure)(const Vector &, idx_t, idx_t, idx_t);
	uint32_t (*encode)(const Vector &, idx_t, idx_t, data_ptr_t);
	void (*decode)(const_data_ptr_t, const_data_ptr_t, idx_t, idx_t, Vector &, idx_t, optional_ptr<AllocatedData>,
	               optional_ptr<const ScatterRange>);
	void (*scatter)(const Vector &, std::span<const ColumnScatterPosition>, Vector &);
	bool initializes_payload;
	// Nonzero only when all bit patterns are valid and match the little-endian vector representation.
	idx_t native_width = 0;
};

constexpr ColumnCodec COLUMN_CODECS[] = {
    {LogicalTypeId::BIGINT, 1, 1, Measure<int64_t>, EncodeValues<int64_t>, DecodeValues<int64_t>,
     ScatterValues<int64_t>, false, sizeof(int64_t)},
    {LogicalTypeId::DOUBLE, 2, 1, Measure<double>, EncodeValues<double>, DecodeValues<double>, ScatterValues<double>,
     false, sizeof(double)},
    {LogicalTypeId::BOOLEAN, 3, 1, Measure<bool>, EncodeValues<bool>, DecodeValues<bool>, ScatterValues<bool>, false},
    {LogicalTypeId::VARCHAR, 4, 2, Measure<string_t>, EncodeValues<string_t>, DecodeValues<string_t>,
     ScatterValues<string_t>, true}};

const ColumnCodec &Codec(uint8_t physical_type) {
	for (const auto &entry : COLUMN_CODECS) {
		if (entry.physical_type == physical_type) {
			return entry;
		}
	}
	throw InvalidInputException("Unknown storage physical type");
}

void CheckLimit(idx_t size, idx_t limit) {
	if (size > limit || size > idx_t(std::numeric_limits<int32_t>::max())) {
		throw InvalidInputException("Column page exceeds its byte budget or codec size limit");
	}
}
} // namespace

ColumnPageView EncodedColumnPage::View() const {
	return {physical_type,
	        row_count,
	        encoding,
	        compression,
	        null_count,
	        decoded_length,
	        std::string_view(reinterpret_cast<const char *>(bytes.get()), byte_count)};
}

uint8_t StoragePhysicalType(const LogicalType &type) {
	for (const auto &entry : COLUMN_CODECS) {
		if (type == LogicalType(entry.logical_type)) {
			return entry.physical_type;
		}
	}
	throw InvalidInputException("Unsupported storage logical type");
}
LogicalType StorageLogicalType(uint8_t physical_type) {
	return LogicalType(Codec(physical_type).logical_type);
}
static const ColumnCodec &CheckScatter(const Vector &source, std::span<const ColumnScatterPosition> positions,
                                       const Vector &target) {
	const auto &codec = Codec(StoragePhysicalType(source.GetType()));
	if (target.GetType() != source.GetType() || target.GetVectorType() != VectorType::FLAT_VECTOR) {
		throw InvalidInputException("Storage scatter requires a flat target of the source type");
	}
	for (const auto &position : positions) {
		if (position.source >= source.size() || position.target >= target.size()) {
			throw InvalidInputException("Storage scatter position is outside its vector");
		}
	}
	return codec;
}
void ScatterStorageColumn(const Vector &source, std::span<const ColumnScatterPosition> positions, Vector &target) {
	CheckScatter(source, positions, target).scatter(source, positions, target);
}
void ScatterDeltaMergeColumn(const Vector &source, std::span<const ColumnScatterPosition> positions, Vector &target) {
	const auto &codec = CheckScatter(source, positions, target);
	if (codec.logical_type != LogicalTypeId::VARCHAR) {
		codec.scatter(source, positions, target);
		return;
	}
	auto values = source.Values<string_t>();
	auto &validity = FlatVector::ValidityMutable(target);
	for (const auto &position : positions) {
		auto entry = values[position.source];
		// The initialized merge vector must retain its full size across sparse overwrites.
		VectorWriter<string_t> writer(target, 1, position.target);
		if (entry.IsValid()) {
			writer.WriteStringRef(entry.GetValue());
			validity.SetValid(position.target);
		} else {
			writer.WriteNull();
		}
	}
}
idx_t ColumnPageDecodedSize(const Vector &input, idx_t offset, idx_t count, idx_t limit) {
	if (offset > input.size() || count > input.size() - offset || count > UINT32_MAX) {
		throw InvalidInputException("Invalid column page input range");
	}
	const auto &codec = Codec(StoragePhysicalType(input.GetType()));
	CheckLimit(limit, idx_t(std::numeric_limits<int32_t>::max()));
	auto validity_size = ValidityBytes(count);
	if (validity_size > limit) {
		throw InvalidInputException("Column page validity exceeds its byte budget");
	}
	auto size = validity_size + codec.measure(input, offset, count, limit - validity_size);
	CheckLimit(size, limit);
	return size;
}
ColumnPageView EncodeColumnPageInto(const Vector &input, idx_t offset, idx_t count,
                                    const std::function<std::span<uint8_t>(idx_t)> &destination, idx_t limit) {
	const auto size = ColumnPageDecodedSize(input, offset, count, limit);
	const auto &codec = Codec(StoragePhysicalType(input.GetType()));
	auto plain = destination(size);
	if (plain.size() < size || !plain.data()) {
		throw InvalidInputException("Column page destination exceeds its byte budget");
	}
	memset(plain.data(), 0, codec.initializes_payload ? ValidityBytes(count) : size);
	auto nulls = codec.encode(input, offset, count, plain.data());
	return {codec.physical_type,
	        uint32_t(count),
	        codec.encoding,
	        0,
	        nulls,
	        size,
	        std::string_view(reinterpret_cast<const char *>(plain.data()), size)};
}
EncodedColumnPage EncodeColumnPage(const Vector &input, idx_t offset, idx_t count, Allocator &allocator, idx_t limit,
                                   bool compress) {
	AllocatedData plain;
	auto view = EncodeColumnPageInto(
	    input, offset, count,
	    [&](idx_t size) {
		    plain = allocator.Allocate(MaxValue<idx_t>(size, 1));
		    return std::span<uint8_t>(plain.get(), size);
	    },
	    limit);
	const auto size = view.decoded_length;
	EncodedColumnPage result {view.physical_type, view.row_count, view.encoding,    0,
	                          *view.null_count,   size,           std::move(plain), size};
	if (compress && size > 0 && size <= idx_t(LZ4_MAX_INPUT_SIZE)) {
		auto capacity = duckdb_lz4::LZ4_compressBound(int32_t(size));
		if (capacity > 0 && idx_t(capacity) <= limit) {
			auto compressed = allocator.Allocate(idx_t(capacity));
			auto length =
			    duckdb_lz4::LZ4_compress_default(reinterpret_cast<const char *>(result.bytes.get()),
			                                     reinterpret_cast<char *>(compressed.get()), int32_t(size), capacity);
			if (length > 0 && idx_t(length) < size) {
				result.bytes = std::move(compressed);
				result.byte_count = idx_t(length);
				result.compression = 1;
			}
		}
	}
	return result;
}
void DecompressColumnPage(std::string_view encoded, std::span<uint8_t> destination) {
	CheckLimit(encoded.size(), INT32_MAX);
	CheckLimit(destination.size(), INT32_MAX);
	if (encoded.empty() || destination.empty()) {
		throw InvalidInputException("Invalid compressed storage column page");
	}
	const auto length = duckdb_lz4::LZ4_decompress_safe(encoded.data(), reinterpret_cast<char *>(destination.data()),
	                                                    int32_t(encoded.size()), int32_t(destination.size()));
	if (length < 0 || idx_t(length) != destination.size()) {
		throw InvalidInputException("Invalid LZ4 storage column page");
	}
}

static void DecodeColumnPageBuffer(const ColumnPageView &page, Allocator &allocator, DataChunk &staging,
                                   std::span<uint8_t> scratch_bytes, idx_t limit, bool append = false,
                                   optional_ptr<Vector> scatter_target = nullptr, ScatterRange range = {},
                                   std::optional<ColumnPageSlice> slice = {},
                                   optional_ptr<BufferHandle> pinned_strings = nullptr) {
	std::optional<ScanReadTimer> decode_time;
	if (range.delta_metrics) {
		decode_time.emplace(range.delta_metrics, &ScanReadMetrics::delta_value_decode_ns);
	}
	const auto &codec = Codec(page.physical_type);
	CheckLimit(page.decoded_length, limit);
	CheckLimit(page.bytes.size(), limit);
	if (page.encoding != codec.encoding || page.compression > 1 ||
	    (page.null_count && *page.null_count > page.row_count) || page.decoded_length < ValidityBytes(page.row_count)) {
		throw InvalidInputException("Invalid storage column page metadata");
	}
	AllocatedData decoded;
	auto data = reinterpret_cast<const_data_ptr_t>(page.bytes.data());
	if (page.compression == 1) {
		if (page.bytes.empty() || page.decoded_length == 0) {
			throw InvalidInputException("Invalid compressed storage column page");
		}
		auto destination = scratch_bytes.data();
		if (!append || codec.logical_type == LogicalTypeId::VARCHAR || scratch_bytes.size() < page.decoded_length) {
			decoded = allocator.Allocate(page.decoded_length);
			destination = decoded.get();
		}
		DecompressColumnPage(page.bytes, {destination, page.decoded_length});
		data = destination;
	} else if (page.bytes.size() != page.decoded_length) {
		throw InvalidInputException("Invalid plain storage column page length");
	}
	auto validity = data;
	// A byte-aligned all-zero NULL bitmap normalizes to a shared immutable validity mask.
	static constexpr auto all_valid_bytes = [] {
		std::array<uint8_t, STANDARD_VECTOR_SIZE / 8> bytes {};
		bytes.fill(0xff);
		return bytes;
	}();
	if (page.null_bitmap && codec.native_width && !page.compression && page.row_count && page.row_count % 8 == 0 &&
	    page.row_count <= STANDARD_VECTOR_SIZE &&
	    std::all_of(data, data + page.row_count / 8, [](uint8_t byte) { return byte == 0; })) {
		validity = all_valid_bytes.data();
	} else if (page.null_bitmap) {
		if (page.compression ||
		    (page.row_count % 8 && (data[ValidityBytes(page.row_count) - 1] >> (page.row_count % 8)))) {
			throw InvalidInputException("Invalid original column page NULL bitmap");
		}
		data_ptr_t normalized;
		if (scratch_bytes.size() >= MaxValue<idx_t>(ValidityBytes(page.row_count), 1)) {
			normalized = scratch_bytes.data();
		} else {
			decoded = allocator.Allocate(MaxValue<idx_t>(ValidityBytes(page.row_count), 1));
			normalized = decoded.get();
		}
		memcpy(normalized, data, ValidityBytes(page.row_count));
		for (idx_t index = 0; index < ValidityBytes(page.row_count); ++index) {
			normalized[index] = ~normalized[index];
		}
		if (page.row_count % 8) {
			normalized[ValidityBytes(page.row_count) - 1] &= uint8_t((1U << (page.row_count % 8)) - 1);
		}
		validity = normalized;
	}
	const auto tail_bits = page.row_count % 8;
	const auto validity_bytes = ValidityBytes(page.row_count);
	if (tail_bits != 0 && (validity[validity_bytes - 1] >> tail_bits) != 0) {
		throw InvalidInputException("Invalid column page validity or NULL count");
	}
	idx_t valid = 0;
	idx_t index = 0;
	for (; validity_bytes - index >= sizeof(uint64_t); index += sizeof(uint64_t)) {
		valid += std::popcount(Load<uint64_t>(validity + index));
	}
	for (; index < validity_bytes; ++index) {
		valid += std::popcount(validity[index]);
	}
	if (page.null_count && page.row_count - valid != *page.null_count) {
		throw InvalidInputException("Invalid column page validity or NULL count");
	}
	const auto type = LogicalType(codec.logical_type);
	if (scatter_target) {
		if (scatter_target->GetType() != type || scatter_target->GetVectorType() != VectorType::FLAT_VECTOR ||
		    !scatter_target->GetBufferRef() || range.first > page.row_count ||
		    range.positions.size() > page.row_count - range.first) {
			throw InvalidInputException("Column page scatter requires a valid source range and private flat workspace");
		}
		for (auto position : range.positions) {
			if (position >= scatter_target->size()) {
				throw InvalidInputException("Column page scatter position is outside its vector");
			}
		}
		for (const auto &entry : range.selected) {
			if (entry.source >= page.row_count || entry.target >= scatter_target->size()) {
				throw InvalidInputException("Scatter position is outside its page or vector");
			}
		}
		// The scatter pass also validates every value, including those outside the requested range.
		range.all_valid = valid == page.row_count;
		decode_time.reset();
		ScanReadTimer scatter_time(range.delta_metrics, &ScanReadMetrics::delta_scatter_ns);
		codec.decode(data, validity, page.row_count, page.decoded_length, *scatter_target, 0, nullptr, &range);
		return;
	}
	const auto [first, rows] = slice.value_or(ColumnPageSlice {0, page.row_count});
	if (first > page.row_count || rows > page.row_count - first || (slice && !rows)) {
		throw InvalidInputException("Invalid column page append range");
	}
	idx_t offset = 0;
	if (append) {
		if (staging.ColumnCount() != 1 || staging.data[0].GetType() != type ||
		    staging.data[0].GetVectorType() != VectorType::FLAT_VECTOR || !staging.data[0].GetBufferRef()) {
			throw InvalidInputException("Column page append requires private flat workspace of the same type");
		}
		offset = staging.size();
		const auto capacity = staging.GetCapacity();
		if (offset > capacity || rows > capacity - offset) {
			throw InvalidInputException("Column page append exceeds workspace capacity");
		}
		staging.data[0].CheckCapacity(offset + rows);
		ValidityMask all_valid(nullptr, rows);
		FlatVector::ValidityMutable(staging.data[0]).SliceInPlace(all_valid, offset, 0, rows);
	} else if (staging.ColumnCount() != 1 || staging.data[0].GetType() != type ||
	           staging.GetCapacity() < MaxValue<idx_t>(page.row_count, 1)) {
		staging.Destroy();
		staging.Initialize(allocator, {type}, MaxValue<idx_t>(page.row_count, 1));
	} else if (type.id() == LogicalTypeId::VARCHAR) {
		auto &buffer = StringVector::GetStringBuffer(staging.data[0]);
		auto &arena = buffer.GetStringAllocator();
		const auto &auxiliary = buffer.GetAuxiliaryData();
		if (auxiliary && auxiliary->data.size() > 1) {
			// Drop page owners and inherited heap references without retaining scratch history.
			buffer.ClearAuxiliaryData();
		} else {
			arena.Reset();
		}
		FlatVector::ValidityMutable(staging.data[0]).SetAllValid(staging.GetCapacity());
		staging.SetChildCardinality(0);
	} else {
		staging.Reset();
	}
	if constexpr (std::endian::native == std::endian::little) {
		// Visiting individual NULLs costs more than sequential decoding on dense NULL pages.
		if (codec.native_width && valid > page.row_count / 2 &&
		    page.decoded_length - validity_bytes == page.row_count * codec.native_width) {
			auto &output = staging.data[0];
			output.CheckCapacity(offset + rows);
			if (valid != page.row_count) {
				auto &mask = FlatVector::ValidityMutable(output);
				CheckNumericNulls(data + validity_bytes, validity, page.row_count, codec.native_width, [&](idx_t row) {
					if (row >= first && row - first < rows) {
						mask.SetInvalid(offset + row - first);
					}
				});
			}
			memcpy(FlatVector::GetDataMutable(output) + offset * codec.native_width,
			       data + validity_bytes + first * codec.native_width, rows * codec.native_width);
			FlatVector::SetSize(output, offset + rows);
			staging.CheckCardinality(offset + rows);
			return;
		}
	}
	if (rows != page.row_count) {
		range.first = first;
		range.append_count = rows;
		range.append_offset = offset;
		range.all_valid = valid == page.row_count;
		FlatVector::SetSize(staging.data[0], offset + rows);
		codec.decode(data, validity, page.row_count, page.decoded_length, staging.data[0], 0, nullptr, &range);
		staging.CheckCardinality(offset + rows);
		return;
	}
	if (pinned_strings) {
		if (page.compression || codec.logical_type != LogicalTypeId::VARCHAR || !pinned_strings->IsValid() ||
		    data != pinned_strings->Ptr() || page.bytes.size() > pinned_strings->GetFileBuffer().Size()) {
			throw InvalidInputException("Invalid pinned string page");
		}
		auto &column = staging.data[0];
		StringVector::AddHandle(column, std::move(*pinned_strings));
		{
			auto writer = FlatVector::Writer<string_t>(column, page.row_count, offset);
			DecodeStringValues(data, validity, page.row_count, page.decoded_length, column, writer, nullptr, {}, true);
		}
		staging.CheckCardinality(offset + page.row_count);
		return;
	}
	optional_ptr<AllocatedData> owned;
	if (page.compression == 1 && decoded.GetAllocator().get() == staging.data[0].Buffer().GetAllocator().get()) {
		owned = &decoded;
	}
	codec.decode(data, validity, page.row_count, page.decoded_length, staging.data[0], offset, owned, nullptr);
	staging.CheckCardinality(offset + page.row_count);
}
void DecodeColumnPage(const ColumnPageView &page, Allocator &allocator, Vector &output, idx_t limit) {
	DataChunk staging;
	DecodeColumnPageBuffer(page, allocator, staging, {}, limit);
	output.ReferenceAndSetType(staging.data[0]);
}
void DecodeColumnPageInto(const ColumnPageView &page, Allocator &allocator, DataChunk &scratch,
                          std::span<uint8_t> scratch_bytes, idx_t limit) {
	DecodeColumnPageBuffer(page, allocator, scratch, scratch_bytes, limit);
}

void DecodePinnedStringPageInto(const ColumnPageView &page, Allocator &allocator, DataChunk &target, idx_t limit,
                                BufferHandle &pin, bool append) {
	DecodeColumnPageBuffer(page, allocator, target, {}, limit, append, nullptr, {}, {}, &pin);
}

void AppendColumnPageInto(const ColumnPageView &page, Allocator &allocator, DataChunk &target,
                          std::span<uint8_t> scratch_bytes, idx_t limit, std::optional<ColumnPageSlice> slice) {
	DecodeColumnPageBuffer(page, allocator, target, scratch_bytes, limit, true, nullptr, {}, slice);
}

void InitializeDeltaMergeColumn(const ColumnPageView &page, Allocator &allocator, Vector &target,
                                std::span<const idx_t> target_positions, idx_t limit) {
	if (target_positions.size() != page.row_count) {
		throw InvalidInputException("Delta merge requires complete positions");
	}
	const bool borrow = !page.compression && target.GetType().id() == LogicalTypeId::VARCHAR;
	if (borrow) {
		for (idx_t i = 1; i < target_positions.size(); ++i) {
			if (target_positions[i] <= target_positions[i - 1]) {
				throw InvalidInputException("Delta merge requires increasing string positions");
			}
		}
	}
	DataChunk staging;
	DecodeColumnPageBuffer(page, allocator, staging, {}, limit, false, &target, {0, target_positions, nullptr, borrow});
}

void ScatterColumnPageInto(const ColumnPageView &page, Allocator &allocator, Vector &target,
                           std::span<const idx_t> target_positions, idx_t limit) {
	if (target_positions.size() != page.row_count) {
		throw InvalidInputException("Column page scatter requires complete positions and private flat workspace");
	}
	ScatterColumnRangeInto(page, allocator, target, 0, target_positions, limit);
}

void ScatterColumnRangeInto(const ColumnPageView &page, Allocator &allocator, Vector &target, idx_t first_source,
                            std::span<const idx_t> target_positions, idx_t limit,
                            optional_ptr<ScanReadMetrics> delta_metrics, std::span<uint8_t> scratch) {
	DataChunk staging;
	DecodeColumnPageBuffer(page, allocator, staging, scratch, limit, false, &target,
	                       {first_source, target_positions, delta_metrics});
}

void ScatterSelectedPageInto(const ColumnPageView &page, Allocator &allocator, Vector &target,
                             std::span<const ColumnScatterPosition> positions, idx_t limit,
                             optional_ptr<ScanReadMetrics> delta_metrics, std::span<uint8_t> scratch) {
	const auto &codec = Codec(page.physical_type);
	if (!codec.native_width && codec.logical_type != LogicalTypeId::VARCHAR) {
		throw InvalidInputException("Indexed scatter requires a BIGINT, DOUBLE or VARCHAR page");
	}
	DataChunk staging;
	ScatterRange range {0, {}, delta_metrics};
	range.selected = positions;
	DecodeColumnPageBuffer(page, allocator, staging, scratch, limit, false, &target, range);
}

} // namespace rocks_storage
} // namespace duckdb
