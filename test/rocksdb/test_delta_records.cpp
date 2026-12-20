#include "catch.hpp"
#include "duckdb/rocksdb/column_page_codec.hpp"
#include "duckdb.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/rocksdb/delta_store.hpp"
#include "duckdb/rocksdb/storage_encoding.hpp"
#include "../../extension/rocksdb/storage/position_set_codec.h"

#include <array>
#include <cstring>

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::detail;

namespace {
constexpr idx_t RECORD_LIMIT = 1024 * 1024;
DeltaKey Key() {
	return {{KeyDomain::DELTA, 1, 2, 3}, 1, 1, 0};
}
} // namespace

TEST_CASE("Delta values retain the original header and complete page byte limit", "[rocks_original_delta_page]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	const std::array<DeltaPosition, 1> positions {{{0}}};
	Vector input(LogicalType::BIGINT);
	FlatVector::Writer<int64_t>(input, 1).WriteValue(17);
	auto encoded = EncodeDeltaRecord(Key(), positions, input, {8, 1, 1}, allocator, RECORD_LIMIT);
	std::array<uint8_t, 123> golden {};
	golden[0] = 0x33;
	golden[1] = 0x44;
	golden[2] = 0x48;
	golden[3] = 0x59;
	golden[4] = 6;
	golden[8] = 1;
	golden[12] = 1;
	golden[20] = 18;
	golden[24] = 73;
	golden[28] = 8;
	golden[32] = 0x3a;
	golden[33] = 0x30;
	golden[36] = 1;
	golden[44] = 16;
	golden[50] = 0x32;
	golden[51] = 0x50;
	golden[52] = 0x48;
	golden[53] = 0x59;
	golden[54] = 6;
	golden[58] = 1;
	golden[62] = 1;
	golden[70] = 1;
	golden[74] = 1;
	golden[78] = 8;
	golden[82] = 1;
	golden[115] = 17;
	REQUIRE(encoded.View() == std::string_view(reinterpret_cast<const char *>(golden.data()), golden.size()));
	REQUIRE_NOTHROW(EncodeDeltaRecord(Key(), positions, input, {8, 1, 1}, allocator, 123));
	REQUIRE_THROWS(EncodeDeltaRecord(Key(), positions, input, {8, 1, 1}, allocator, 122));
	auto decoded = DecodeDeltaRecord(Key(), encoded.View(), {8, 1, 1}, 123);
	REQUIRE(decoded.Count() == 1);
	REQUIRE(decoded.Position(0).ordinal == 0);
	REQUIRE_THROWS(decoded.Position(1));
	Vector result(LogicalType::BIGINT);
	DecodeColumnPage(decoded.Values(), allocator, result, 123);
	REQUIRE(result.Values<int64_t>()[0].GetValue() == 17);
	REQUIRE_THROWS(DecodeDeltaRecord(Key(), encoded.View(), {8, 1, 1}, 122));
}

TEST_CASE("Merged Delta position sets preserve the original bytes and range checks",
          "[rocks_original_delta_positions]") {
	auto &allocator = Allocator::DefaultAllocator();
	auto key = Key();
	key.row_range = 1;
	const DeltaRangeContext range {100000, 200000, 1};
	for (uint32_t step : {1U, 2U, 127U}) {
		vector<DeltaPosition> positions;
		roaring::Roaring presence;
		for (uint32_t ordinal = 125000; ordinal < 135000; ordinal += step) {
			positions.push_back({ordinal});
		}
		for (idx_t parity = 0; parity < 2; ++parity) {
			for (idx_t i = parity; i < positions.size(); i += 2) {
				presence.add(positions[i].ordinal);
			}
		}
		Vector values {Value::BIGINT(17), count_t(positions.size())};
		auto control = EncodeDeltaRecord(key, positions, values, range, allocator, RECORD_LIMIT);
		auto merged = EncodeMergedDeltaRecord(key, presence, values, range, allocator, control.byte_count);
		REQUIRE(merged.View() == control.View());
		REQUIRE_THROWS(EncodeMergedDeltaRecord(key, presence, values, range, allocator, control.byte_count - 1));
	}
	Vector one {Value::BIGINT(1), count_t(1)};
	roaring::Roaring invalid;
	REQUIRE_THROWS(EncodeMergedDeltaRecord(key, invalid, one, range, allocator, RECORD_LIMIT));
	invalid.add(99999);
	REQUIRE_THROWS(EncodeMergedDeltaRecord(key, invalid, one, range, allocator, RECORD_LIMIT));
	invalid.remove(99999);
	invalid.add(200000);
	REQUIRE_THROWS(EncodeMergedDeltaRecord(key, invalid, one, range, allocator, RECORD_LIMIT));
	invalid.remove(200000);
	invalid.add(100000);
	invalid.add(100001);
	REQUIRE_THROWS(EncodeMergedDeltaRecord(key, invalid, one, range, allocator, RECORD_LIMIT));
}

TEST_CASE("Delta portable positions preserve absolute rowgroup ordinals", "[rocks_original_delta_positions]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	auto key = Key();
	key.row_range = 1;
	DeltaRangeContext range {8, 16, 1};
	std::array<DeltaPosition, 2> positions {{{8}, {15}}};
	SECTION("nonzero range") {
	}
	SECTION("partial next container") {
		key.row_range = 16;
		range = {4096, 65538, 1};
		positions = {{{65536}, {65537}}};
	}
	SECTION("uint32 row boundary") {
		key.row_range = (UINT32_MAX - 1ULL) / 4096;
		range = {4096, UINT32_MAX, 1};
		positions = {{{UINT32_MAX - 2}, {UINT32_MAX - 1}}};
	}
	Vector input(LogicalType::BIGINT);
	auto writer = FlatVector::Writer<int64_t>(input, 2);
	writer.WriteValue(12);
	writer.WriteValue(34);
	auto encoded = EncodeDeltaRecord(key, positions, input, range, allocator, RECORD_LIMIT);
	const auto size =
	    LoadStorageUInt<StorageByteOrder::LITTLE>(reinterpret_cast<const uint8_t *>(encoded.View().data()) + 20, 4);
	auto decoded = migration::DecodePositionSet(encoded.View().substr(32, size), uint32_t(range.row_group_rows));
	REQUIRE(decoded.ok());
	REQUIRE(decoded.value().contains(positions[0].ordinal));
	REQUIRE(decoded.value().contains(positions[1].ordinal));
	REQUIRE_FALSE(decoded.value().contains(0));
	const auto record = DecodeDeltaRecord(key, encoded.View(), range, RECORD_LIMIT);
	REQUIRE(record.Position(0) == positions[0]);
	auto position = record.Positions().begin();
	REQUIRE(position.move_equalorlarger(positions[0].ordinal));
	REQUIRE(*position == positions[0].ordinal);
	REQUIRE(record.Positions().rank(*position) == 1);
	++position;
	REQUIRE(*position == positions[1].ordinal);
	REQUIRE(record.Positions().rank(*position) == 2);
	++position;
	REQUIRE(position == record.Positions().end());
	positions[0].ordinal = uint32_t(key.row_range * range.rows_per_range - 1);
	REQUIRE_THROWS(EncodeDeltaRecord(key, positions, input, range, allocator, RECORD_LIMIT));
}

TEST_CASE("Merged Delta positions preserve full record bytes across container boundaries",
          "[rocks_original_delta_positions]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	const DeltaRangeContext range {131072, 131072, 1};
	for (const uint32_t count : {1U, 4095U, 4096U, 4097U, 65536U, 65537U}) {
		for (const uint32_t step : {1U, 2U}) {
			vector<DeltaPosition> original;
			for (uint32_t i = 0; i < count && i * step < range.row_group_rows; ++i) {
				original.push_back({i * step});
			}
			Vector initial {Value::BIGINT(42), count_t(original.size())};
			auto encoded = EncodeDeltaRecord(Key(), original, initial, range, allocator, RECORD_LIMIT);
			auto old = DecodeDeltaRecord(Key(), encoded.View(), range, RECORD_LIMIT);
			const std::array<DeltaPosition, 5> updates {{{0}, {1}, {65535}, {65536}, {131071}}};
			auto merged = old.MergePositions(updates);
			roaring::Roaring reference;
			for (const auto &entry : original) {
				reference.add(entry.ordinal);
			}
			REQUIRE(old.Positions() == reference);
			for (const auto &entry : updates) {
				reference.add(entry.ordinal);
			}
			REQUIRE(merged == reference);
			Vector values {Value::BIGINT(123), count_t(reference.cardinality())};
			auto expected = EncodeMergedDeltaRecord(Key(), reference, values, range, allocator, RECORD_LIMIT);
			auto actual = EncodeMergedDeltaRecord(Key(), merged, values, range, allocator, expected.byte_count);
			REQUIRE(actual.View() == expected.View());
			REQUIRE_THROWS(EncodeMergedDeltaRecord(Key(), merged, values, range, allocator, expected.byte_count - 1));
		}
	}
}

TEST_CASE("Migrated Delta positions retain compact portable Roaring encoding", "[rocks_position_migration]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	vector<DeltaPosition> positions;
	Vector input(LogicalType::BIGINT, 4096);
	{
		auto writer = FlatVector::Writer<int64_t>(input, 4096);
		for (uint32_t row = 0; row < 4096; ++row) {
			positions.push_back({row});
			writer.WriteValue(row);
		}
	}
	auto encoded = EncodeDeltaRecord(Key(), positions, input, {4096, 4096, 1}, allocator, RECORD_LIMIT);
	const auto size =
	    LoadStorageUInt<StorageByteOrder::LITTLE>(reinterpret_cast<const uint8_t *>(encoded.View().data()) + 20, 4);
	REQUIRE(size <= 128);
	auto decoded = DecodeDeltaRecord(Key(), encoded.View(), {4096, 4096, 1}, RECORD_LIMIT);
	REQUIRE(decoded.Count() == 4096);
	for (idx_t row = 0; row < 4096; ++row) {
		REQUIRE(decoded.Position(row) == positions[row]);
	}
}

TEST_CASE("Original Delta NULL bitmap and string offsets decode through native vectors",
          "[rocks_transaction][rocks_original_delta_page]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	const std::array<DeltaPosition, 2> positions {{{0}, {7}}};
	Vector input(LogicalType::BIGINT);
	{
		auto writer = FlatVector::Writer<int64_t>(input, 2);
		writer.WriteNull();
		writer.WriteValue(-8);
	}
	auto encoded = EncodeDeltaRecord(Key(), positions, input, {8, 8, 1}, allocator, RECORD_LIMIT);
	auto decoded = DecodeDeltaRecord(Key(), encoded.View(), {8, 8, 1}, RECORD_LIMIT);
	REQUIRE(uint8_t(decoded.Values().bytes[0]) == 1);
	Vector result(LogicalType::BIGINT);
	DecodeColumnPage(decoded.Values(), allocator, result, RECORD_LIMIT);
	REQUIRE_FALSE(result.Values<int64_t>()[0].IsValid());
	REQUIRE(result.Values<int64_t>()[1].GetValue() == -8);
	Vector strings(LogicalType::VARCHAR);
	const string text(32000, 'd');
	{
		auto writer = FlatVector::Writer<string_t>(strings, 2);
		writer.WriteValue(string_t(text));
		writer.WriteValue(string_t("", 0));
	}
	encoded = EncodeDeltaRecord(Key(), positions, strings, {8, 8, 1}, allocator, RECORD_LIMIT);
	decoded = DecodeDeltaRecord(Key(), encoded.View(), {8, 8, 1}, RECORD_LIMIT);
	REQUIRE(decoded.Values().compression == 0);
	DecodeColumnPage(decoded.Values(), allocator, result, RECORD_LIMIT);
	REQUIRE(result.Values<string_t>()[0].GetValue().GetString() == text);
	REQUIRE(result.Values<string_t>()[1].GetValue().GetSize() == 0);
}

TEST_CASE("Original Delta floating and boolean pages retain NULLs and reject invalid booleans",
          "[rocks_original_delta_page]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	const std::array<DeltaPosition, 2> positions {{{0}, {1}}};
	SECTION("DOUBLE") {
		Vector input(LogicalType::DOUBLE);
		{
			auto writer = FlatVector::Writer<double>(input, 2);
			writer.WriteValue(-2.25);
			writer.WriteNull();
		}
		auto encoded = EncodeDeltaRecord(Key(), positions, input, {8, 2, 1}, allocator, RECORD_LIMIT);
		auto decoded = DecodeDeltaRecord(Key(), encoded.View(), {8, 2, 1}, RECORD_LIMIT);
		Vector output(LogicalType::DOUBLE);
		DecodeColumnPage(decoded.Values(), allocator, output, RECORD_LIMIT);
		REQUIRE(output.Values<double>()[0].GetValue() == -2.25);
		REQUIRE_FALSE(output.Values<double>()[1].IsValid());
	}
	SECTION("BOOLEAN") {
		Vector input(LogicalType::BOOLEAN);
		{
			auto writer = FlatVector::Writer<bool>(input, 2);
			writer.WriteValue(true);
			writer.WriteNull();
		}
		auto encoded = EncodeDeltaRecord(Key(), positions, input, {8, 2, 1}, allocator, RECORD_LIMIT);
		auto decoded = DecodeDeltaRecord(Key(), encoded.View(), {8, 2, 1}, RECORD_LIMIT);
		Vector output(LogicalType::BOOLEAN);
		DecodeColumnPage(decoded.Values(), allocator, output, RECORD_LIMIT);
		REQUIRE(output.Values<bool>()[0].GetValue());
		REQUIRE_FALSE(output.Values<bool>()[1].IsValid());
		auto invalid = string(encoded.View());
		const auto position_bytes =
		    LoadStorageUInt<StorageByteOrder::LITTLE>(reinterpret_cast<const uint8_t *>(invalid.data()) + 20, 4);
		invalid[32 + position_bytes + 64 + 1] = 2;
		REQUIRE_THROWS(DecodeDeltaRecord(Key(), invalid, {8, 2, 1}, RECORD_LIMIT));
	}
}

TEST_CASE("Original Delta records reject malformed envelopes and positions",
          "[rocks_transaction][rocks_original_delta_page]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	Vector input(LogicalType::BIGINT);
	FlatVector::Writer<int64_t>(input, 1).WriteValue(17);
	std::array<DeltaPosition, 1> positions {{{0}}};
	auto encoded = EncodeDeltaRecord(Key(), positions, input, {8, 1, 1}, allocator, RECORD_LIMIT);
	for (idx_t length = 0; length < encoded.byte_count; ++length) {
		REQUIRE_THROWS(DecodeDeltaRecord(Key(), encoded.View().substr(0, length), {8, 1, 1}, RECORD_LIMIT));
	}
	for (auto offset : {0, 4, 8, 12, 16, 20, 24, 28, 50, 54, 58, 62, 66, 70, 74, 78, 82, 86}) {
		CAPTURE(offset);
		auto bad = string(encoded.View());
		bad[offset] ^= 0x7f;
		REQUIRE_THROWS(DecodeDeltaRecord(Key(), bad, {8, 1, 1}, RECORD_LIMIT));
	}
	REQUIRE_THROWS(DecodeDeltaRecord(Key(), string(encoded.View()) + "x", {8, 1, 1}, RECORD_LIMIT));
	auto old = string(encoded.View());
	old.replace(0, 4, "YDV1");
	REQUIRE_THROWS(DecodeDeltaRecord(Key(), old, {8, 1, 1}, RECORD_LIMIT));
	auto key = Key();
	key.row_range = 1;
	positions[0].ordinal = 7;
	REQUIRE_THROWS(EncodeDeltaRecord(key, positions, input, {8, 13, 1}, allocator, RECORD_LIMIT));
	positions[0].ordinal = 13;
	REQUIRE_THROWS(EncodeDeltaRecord(key, positions, input, {8, 13, 1}, allocator, RECORD_LIMIT));
	positions[0].ordinal = 12;
	REQUIRE_NOTHROW(EncodeDeltaRecord(key, positions, input, {8, 13, 1}, allocator, RECORD_LIMIT));
}

TEST_CASE("Storage bounded byte primitives preserve endian goldens and reject invalid widths without consuming input",
          "[rocks_contracts]") {
	const uint8_t golden[] = {0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0};
	for (idx_t offset = 0; offset < 8; ++offset) {
		for (idx_t width = 1; width <= 8; ++width) {
			CAPTURE(offset, width);
			std::string unaligned(offset, '\x7f');
			unaligned.append(reinterpret_cast<const char *>(golden), width);
			const auto input = reinterpret_cast<const uint8_t *>(unaligned.data()) + offset;
			uint64_t big = 0, little = 0;
			for (idx_t byte = 0; byte < width; ++byte) {
				big = (big << 8) | golden[byte];
				little |= uint64_t(golden[byte]) << (byte * 8);
			}
			REQUIRE(LoadStorageUInt<StorageByteOrder::BIG>(input, width) == big);
			REQUIRE(LoadStorageUInt<StorageByteOrder::LITTLE>(input, width) == little);
			std::string encoded;
			AppendStorageUInt<StorageByteOrder::BIG>(encoded, big, width);
			REQUIRE(encoded == unaligned.substr(offset));
			encoded.clear();
			AppendStorageUInt<StorageByteOrder::LITTLE>(encoded, little, width);
			REQUIRE(encoded == unaligned.substr(offset));
			if (width < 8) {
				const auto before = encoded;
				REQUIRE_THROWS_AS(
				    AppendStorageUInt<StorageByteOrder::LITTLE>(encoded, uint64_t(1) << (width * 8), width),
				    std::invalid_argument);
				REQUIRE(encoded == before);
			}
		}
	}
	const uint8_t bytes[] = {0x12, 0x34, 0x56, 0x78};
	REQUIRE(LoadStorageUInt<StorageByteOrder::BIG>(bytes, 4) == 0x12345678);
	REQUIRE(LoadStorageUInt<StorageByteOrder::LITTLE>(bytes, 4) == 0x78563412);
	std::string encoded;
	AppendStorageUInt<StorageByteOrder::BIG>(encoded, 0x12345678, 4);
	REQUIRE(encoded == std::string(reinterpret_cast<const char *>(bytes), 4));
	StorageRecordReader<StorageByteOrder::BIG> reader(encoded);
	REQUIRE_THROWS_AS(reader.Get(0), std::invalid_argument);
	REQUIRE_THROWS_AS(reader.Get(9), std::invalid_argument);
	REQUIRE(reader.Get(4) == 0x12345678);
	REQUIRE_NOTHROW(reader.End());
	REQUIRE_THROWS_AS(reader.Get(1), std::invalid_argument);
	REQUIRE_THROWS_AS(AppendStorageUInt<StorageByteOrder::BIG>(encoded, 256, 1), std::invalid_argument);
}

TEST_CASE("Storage integer writes preserve unaligned guards and every field bit", "[rocks_contracts]") {
	for (idx_t width = 1; width <= 8; ++width) {
		const auto maximum = width == 8 ? UINT64_MAX : (uint64_t(1) << (width * 8)) - 1;
		vector<uint64_t> values {0, maximum};
		for (idx_t bit = 0; bit < width * 8; ++bit) {
			values.push_back(uint64_t(1) << bit);
		}
		for (idx_t offset = 0; offset < 8; ++offset) {
			for (auto value : values) {
				CAPTURE(width, offset, value);
				std::array<uint8_t, 24> big, little;
				big.fill(0x7f);
				little.fill(0x7f);
				StoreStorageUInt<StorageByteOrder::BIG>(big.data() + offset, value, width);
				StoreStorageUInt<StorageByteOrder::LITTLE>(little.data() + offset, value, width);
				for (idx_t byte = 0; byte < big.size(); ++byte) {
					if (byte < offset || byte >= offset + width) {
						REQUIRE(big[byte] == 0x7f);
						REQUIRE(little[byte] == 0x7f);
					} else {
						const auto relative = byte - offset;
						REQUIRE(big[byte] == uint8_t(value >> ((width - relative - 1) * 8)));
						REQUIRE(little[byte] == uint8_t(value >> (relative * 8)));
					}
				}
				if (width < 8) {
					const auto before = big;
					REQUIRE_THROWS_AS(StoreStorageUInt<StorageByteOrder::BIG>(big.data() + offset, maximum + 1, width),
					                  std::invalid_argument);
					REQUIRE(big == before);
				}
			}
		}
	}
	std::array<uint8_t, 8> bytes {};
	const auto before = bytes;
	REQUIRE_THROWS_AS(StoreStorageUInt<StorageByteOrder::BIG>(bytes.data(), 0, 0), std::invalid_argument);
	REQUIRE_THROWS_AS(StoreStorageUInt<StorageByteOrder::LITTLE>(bytes.data(), 0, 9), std::invalid_argument);
	REQUIRE(bytes == before);
}

TEST_CASE("Original fixed pages validate every byte of an aligned NULL bitmap", "[rocks_original_column_page]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	constexpr uint32_t count = 128;
	Vector input(Value::BIGINT(17), count_t(count));
	auto plain = EncodeColumnPage(input, 0, count, allocator, RECORD_LIMIT, false);
	string bytes(64 + plain.decoded_length, '\0');
	WriteOriginalColumnPage({bytes.data(), bytes.size()}, 7, 3, 0, plain);
	auto page = ReadOriginalColumnPage(bytes, 7, 3, 0, count, RECORD_LIMIT);
	Vector result(LogicalType::BIGINT);
	DecodeColumnPage(page, allocator, result, RECORD_LIMIT);
	REQUIRE(result.Values<int64_t>()[count - 1].GetValue() == 17);
	page.null_count = 1;
	REQUIRE_THROWS(DecodeColumnPage(page, allocator, result, RECORD_LIMIT));
	bytes[64 + count / 8 - 1] = char(0x80);
	REQUIRE_THROWS(DecodeColumnPage(page, allocator, result, RECORD_LIMIT));
}

TEST_CASE("Original string pages reject descending interior offsets with intact endpoints",
          "[rocks_original_column_page]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	constexpr uint32_t count = 65;
	Vector strings(Value("ab"), count_t(count));
	auto raw = EncodeColumnPage(strings, 0, count, allocator, RECORD_LIMIT, false);
	string page(64 + raw.decoded_length, '\0');
	WriteOriginalColumnPage({page.data(), page.size()}, 7, 3, 0, raw);
	auto view = ReadOriginalColumnPage(page, 7, 3, 0, count, RECORD_LIMIT);
	REQUIRE(view.row_count == count);
	for (const idx_t index : {1, 32, 64}) {
		auto damaged = page;
		// The validity bitmap leaves the offset table unaligned.
		damaged[64 + (count + 7) / 8 + index * 4] = char(index * 2 + 3);
		REQUIRE_THROWS(ReadOriginalColumnPage(damaged, 7, 3, 0, count, RECORD_LIMIT));
	}
}

TEST_CASE("Original column-page envelope supports bounded synopsis extrema and empty pages",
          "[rocks_original_column_page]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	Vector values(LogicalType::BIGINT);
	FlatVector::Writer<int64_t>(values, 1).WriteValue(17);
	auto plain = EncodeColumnPage(values, 0, 1, allocator, 1024, false);
	string bytes(73, '\x7f');
	WriteOriginalColumnPage({bytes.data(), bytes.size()}, 7, 3, UINT32_MAX, plain);
	std::array<uint8_t, 73> expected {};
	expected[0] = 0x32;
	expected[1] = 0x50;
	expected[2] = 0x48;
	expected[3] = 0x59;
	expected[4] = 6;
	expected[8] = 7;
	expected[12] = 3;
	for (idx_t i = 16; i < 20; ++i) {
		expected[i] = 0xff;
	}
	expected[20] = 1;
	expected[24] = 1;
	expected[28] = 8;
	expected[32] = 1;
	expected[65] = 17;
	REQUIRE(bytes == string(reinterpret_cast<const char *>(expected.data()), expected.size()));
	auto page = ReadOriginalColumnPage(bytes, 7, 3, UINT32_MAX, 1, 73);
	Vector decoded(LogicalType::BIGINT);
	DecodeColumnPage(page, allocator, decoded, 73);
	REQUIRE(decoded.Values<int64_t>()[0].GetValue() == 17);
	REQUIRE_THROWS(ReadOriginalColumnPage(bytes, 7, 3, UINT32_MAX, 1, 72));
	REQUIRE_THROWS(ReadOriginalColumnPage(bytes, 7, 3, UINT32_MAX, 2, 73));
	REQUIRE_THROWS(ReadOriginalColumnPage(bytes, 7, 2, UINT32_MAX, 1, 73));
	plain.row_count = UINT32_MAX;
	REQUIRE_THROWS(WriteOriginalColumnPage({bytes.data(), bytes.size()}, 7, 3, UINT32_MAX, plain));
	for (const auto &type : {LogicalType::BIGINT, LogicalType::DOUBLE, LogicalType::BOOLEAN, LogicalType::VARCHAR}) {
		Vector empty(type, 1);
		FlatVector::SetSize(empty, 0);
		auto raw = EncodeColumnPage(empty, 0, 0, allocator, 1024, false);
		string encoded(64 + raw.decoded_length, '\0');
		WriteOriginalColumnPage({encoded.data(), encoded.size()}, 7, 3, UINT32_MAX, raw);
		REQUIRE(encoded.size() == (type == LogicalType::VARCHAR ? 68 : 64));
		auto view = ReadOriginalColumnPage(encoded, 7, 3, UINT32_MAX, 0, 1024);
		Vector result(type);
		DecodeColumnPage(view, allocator, result, 1024);
		REQUIRE(result.size() == 0);
		REQUIRE(result.GetType() == type);
	}
	Vector strings(LogicalType::VARCHAR);
	{
		auto writer = FlatVector::Writer<string_t>(strings, 3);
		writer.WriteValue(string("a\0b", 3));
		writer.WriteNull();
		writer.WriteValue(string("\xc3\xa9", 2));
	}
	auto raw = EncodeColumnPage(strings, 0, 3, allocator, 1024, false);
	string text(64 + raw.decoded_length, '\0');
	WriteOriginalColumnPage({text.data(), text.size()}, 7, 3, 0, raw);
	REQUIRE(uint8_t(text[64]) == 2);
	auto view = ReadOriginalColumnPage(text, 7, 3, 0, 3, 1024);
	Vector result(LogicalType::VARCHAR);
	DecodeColumnPage(view, allocator, result, 1024);
	auto cells = result.Values<string_t>();
	REQUIRE(cells[0].GetValue().GetString() == string("a\0b", 3));
	REQUIRE_FALSE(cells[1].IsValid());
	REQUIRE(cells[2].GetValue().GetString() == string("\xc3\xa9", 2));
	text[36] = 0;
	REQUIRE_THROWS(ReadOriginalColumnPage(text, 7, 3, 0, 3, 1024));
}

namespace {
void CheckOriginalDeltaEnvelope(const DeltaKey &key, std::string_view encoded) {
	const auto envelope = InspectColumnDeltaEnvelope(key, encoded, {8, 10, 1}, 2);
	REQUIRE(envelope.end_row == 10);
	REQUIRE(envelope.positions == encoded.substr(32, 18));
	REQUIRE(envelope.values == encoded.substr(50));
	REQUIRE(envelope.positions.data() == encoded.data() + 32);
	REQUIRE(envelope.values.data() == encoded.data() + 50);
	for (auto offset : {idx_t(0), idx_t(4), idx_t(8), idx_t(12), idx_t(16), idx_t(28)}) {
		auto corrupt = std::string(encoded);
		corrupt[offset] ^= 1;
		REQUIRE_THROWS(InspectColumnDeltaEnvelope(key, corrupt, {8, 10, 1}, 2));
	}
	REQUIRE_THROWS(InspectColumnDeltaEnvelope(key, encoded.substr(0, 31), {8, 10, 1}, 2));
	REQUIRE_THROWS(InspectColumnDeltaEnvelope(key, encoded.substr(0, encoded.size() - 1), {8, 10, 1}, 2));
	REQUIRE_THROWS(InspectColumnDeltaEnvelope(key, encoded, {8, 8, 1}, 2));
	REQUIRE_THROWS(InspectColumnDeltaEnvelope(key, encoded, {0, 10, 1}, 2));
	REQUIRE_THROWS(InspectColumnDeltaEnvelope(key, encoded, {8, 10, 1}, 1));
	REQUIRE_THROWS(InspectColumnDeltaEnvelope(key, encoded, {8, 10, 2}, 3));
	for (auto invalid :
	     {DeltaKey {{KeyDomain::DELTA, 1, 2, 3}, 0, 1, 1}, DeltaKey {{KeyDomain::DELTA, 1, 2, 3}, UINT32_MAX, 1, 1},
	      DeltaKey {{KeyDomain::DELTA, 1, 2, 3}, 1, 0, 1}, DeltaKey {{KeyDomain::DELTA, 1, 2, 3}, 1, 1, UINT32_MAX}}) {
		REQUIRE_THROWS(InspectColumnDeltaEnvelope(invalid, encoded, {8, 10, 1}, 2));
	}
	for (auto offset : {idx_t(20), idx_t(24)}) {
		auto corrupt = std::string(encoded);
		std::memset(corrupt.data() + offset, 0, 4);
		REQUIRE_THROWS(InspectColumnDeltaEnvelope(key, corrupt, {8, 10, 1}, 2));
		std::memset(corrupt.data() + offset, 0xff, 4);
		REQUIRE_THROWS(InspectColumnDeltaEnvelope(key, corrupt, {8, 10, 1}, 2));
	}
	// Cost metadata validates the envelope, not cell/bitmap semantics.
	for (auto offset : {idx_t(32), idx_t(50)}) {
		auto corrupt = std::string(encoded);
		corrupt[offset] = 0;
		REQUIRE(InspectColumnDeltaEnvelope(key, corrupt, {8, 10, 1}, 2).end_row == 10);
		REQUIRE_THROWS(DecodeDeltaRecord(key, corrupt, {8, 10, 1}, RECORD_LIMIT));
	}
	auto short_values = std::string(encoded.substr(0, 51));
	std::memset(short_values.data() + 24, 0, 4);
	short_values[24] = 1;
	REQUIRE(InspectColumnDeltaEnvelope(key, short_values, {8, 10, 1}, 2).values.size() == 1);
	REQUIRE_THROWS(DecodeDeltaRecord(key, short_values, {8, 10, 1}, RECORD_LIMIT));
	REQUIRE_THROWS(DecodeDeltaRecord(key, encoded, {8, 10, 1}, encoded.size() - 1));
}
} // namespace

TEST_CASE("Original Delta metadata inspection borrows bounded chunks without evaluating cells",
          "[rocks_original_delta_envelope]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	auto key = Key();
	key.row_range = 1;
	Vector input(LogicalType::BIGINT);
	FlatVector::Writer<int64_t>(input, 1).WriteValue(17);
	const std::array<DeltaPosition, 1> positions {{{9}}};
	auto encoded = EncodeDeltaRecord(key, positions, input, {8, 10, 1}, allocator, RECORD_LIMIT);
	REQUIRE(encoded.byte_count == 123);
	CheckOriginalDeltaEnvelope(key, encoded.View());
	key.row_range = 0;
	const std::array<DeltaPosition, 1> first {{{0}}};
	auto full_chunk = EncodeDeltaRecord(key, first, input, {8, 10, 1}, allocator, RECORD_LIMIT);
	REQUIRE(InspectColumnDeltaEnvelope(key, full_chunk.View(), {8, 10, 1}, 2).end_row == 8);
}

TEST_CASE("Shared page decoder appends without resetting NULL prefixes or retaining dirty suffix bits",
          "[rocks_page_append]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	Vector values(LogicalType::BIGINT);
	{
		auto writer = FlatVector::Writer<int64_t>(values, 3);
		writer.WriteValue(11);
		writer.WriteNull();
		writer.WriteValue(33);
	}
	auto encoded = EncodeColumnPage(values, 0, 3, allocator, RECORD_LIMIT, false);
	DataChunk target;
	target.Initialize(allocator, {LogicalType::BIGINT}, 6);
	FlatVector::ValidityMutable(target.data[0]).SetInvalid(3);
	AppendColumnPageInto(encoded.View(), allocator, target, {}, RECORD_LIMIT);
	AppendColumnPageInto(encoded.View(), allocator, target, {}, RECORD_LIMIT);
	REQUIRE(target.size() == 6);
	for (idx_t row = 0; row < 6; ++row) {
		REQUIRE(Value::NotDistinctFrom(target.GetValue(0, row), values.GetValue(row % 3)));
	}
	REQUIRE_THROWS(AppendColumnPageInto(encoded.View(), allocator, target, {}, RECORD_LIMIT));
	REQUIRE(target.GetValue(0, 3).GetValue<int64_t>() == 11);
}
