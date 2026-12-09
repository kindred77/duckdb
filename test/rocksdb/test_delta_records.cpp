#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/rocksdb/delta_store.hpp"
#include "duckdb/rocksdb/storage_encoding.hpp"
#include "../../extension/rocksdb/storage/position_set_codec.h"

#include <array>
#include <cstring>
#include <limits>
#include <stdexcept>

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::detail;

namespace {
constexpr idx_t RECORD_LIMIT = 1024 * 1024;
DeltaKey Key(uint32_t column = 1) {
	return {{KeyDomain::DELTA, 1, 2, 3}, 1, column, 1, 4, 0, 0};
}
} // namespace

TEST_CASE("Delta portable positions preserve absolute rowgroup ordinals", "[rocks_original_delta_positions]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	auto key = Key(0);
	DeltaRangeContext range {8, 16};
	std::array<DeltaPosition, 2> positions {{{8, {9, 0}, 0}, {15, {9, 1}, 1}}};
	SECTION("nonzero range") {
	}
	SECTION("partial range in the next Roaring container") {
		key.row_range = 16;
		range = {4096, 65538};
		positions[0].ordinal = 65536;
		positions[1].ordinal = 65537;
	}
	SECTION("original uint32 row boundary") {
		key.row_range = (UINT32_MAX - 1ULL) / 4096;
		range = {4096, UINT32_MAX};
		positions[0].ordinal = UINT32_MAX - 2;
		positions[1].ordinal = UINT32_MAX - 1;
	}
	auto encoded =
	    EncodeDeltaRecord(key, MutationKind::INSERT, positions, std::nullopt, range, allocator, RECORD_LIMIT);
	const auto size =
	    LoadStorageUInt<StorageByteOrder::BIG>(reinterpret_cast<const uint8_t *>(encoded.View().data()) + 12, 4);
	auto decoded = migration::DecodePositionSet(encoded.View().substr(40, size), uint32_t(range.row_group_rows));
	REQUIRE(decoded.ok());
	REQUIRE(decoded.value().contains(positions[0].ordinal));
	REQUIRE(decoded.value().contains(positions[1].ordinal));
	REQUIRE_FALSE(decoded.value().contains(0));
	REQUIRE(DecodeDeltaRecord(key, encoded.View(), range, RECORD_LIMIT).Position(0) == positions[0]);
	auto old = string(encoded.View());
	old[5] = 3;
	REQUIRE_THROWS(DecodeDeltaRecord(key, old, range, RECORD_LIMIT));
	positions[0].ordinal = uint32_t(key.row_range * range.rows_per_range - 1);
	REQUIRE_THROWS(
	    EncodeDeltaRecord(key, MutationKind::INSERT, positions, std::nullopt, range, allocator, RECORD_LIMIT));
}

TEST_CASE("Migrated Delta positions retain compact portable Roaring encoding", "[rocks_position_migration]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	auto key = Key(0);
	key.name_space.domain = KeyDomain::DELTA;
	key.row_range = 0;
	vector<DeltaPosition> positions;
	for (uint32_t row = 0; row < 4096; ++row) {
		positions.push_back({row, {9, row}, row});
	}
	auto encoded =
	    EncodeDeltaRecord(key, MutationKind::INSERT, positions, std::nullopt, {4096, 4096}, allocator, RECORD_LIMIT);
	const auto position_bytes =
	    LoadStorageUInt<StorageByteOrder::BIG>(reinterpret_cast<const uint8_t *>(encoded.View().data()) + 12, 4);
	REQUIRE(position_bytes <= 128);
	auto decoded = DecodeDeltaRecord(key, encoded.View(), {4096, 4096}, RECORD_LIMIT);
	REQUIRE(decoded.Count() == positions.size());
	for (idx_t index = 0; index < positions.size(); ++index) {
		REQUIRE(decoded.Position(index) == positions[index]);
	}
}

TEST_CASE("Storage bounded byte primitives preserve endian goldens and reject invalid widths without consuming input",
          "[rocks_contracts]") {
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

TEST_CASE("Delta insert identities have fixed canonical bytes and bounded row incarnations", "[rocks_transaction]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	auto key = Key(0);
	key.name_space.domain = KeyDomain::DELTA;
	const std::array<DeltaPosition, 1> positions {{{10, {9, 0}, 3}}};
	auto encoded =
	    EncodeDeltaRecord(key, MutationKind::INSERT, positions, std::nullopt, {8, 16}, allocator, RECORD_LIMIT);
	std::array<uint8_t, 78> golden {};
	memcpy(golden.data(), "YDV1", 4);
	golden[5] = DELTA_FORMAT_VERSION;
	golden[6] = 1;
	golden[11] = 1;
	golden[15] = 18;
	golden[19] = 20;
	golden[40] = 0x3a;
	golden[41] = 0x30;
	golden[44] = 1;
	golden[52] = 16;
	golden[56] = 10;
	golden[65] = 9;
	golden[77] = 3;
	REQUIRE(encoded.View() == std::string_view(reinterpret_cast<const char *>(golden.data()), golden.size()));
	auto decoded = DecodeDeltaRecord(key, encoded.View(), {8, 16}, RECORD_LIMIT);
	REQUIRE(decoded.Kind() == MutationKind::INSERT);
	REQUIRE(decoded.Count() == 1);
	REQUIRE(decoded.Position(0) == positions[0]);
	REQUIRE_FALSE(decoded.Values().has_value());
	REQUIRE_THROWS(decoded.Position(1));
	for (idx_t length = 0; length < encoded.byte_count; ++length) {
		REQUIRE_THROWS(DecodeDeltaRecord(key, encoded.View().substr(0, length), {8, 16}, RECORD_LIMIT));
	}
}

TEST_CASE("Delta user columns reuse native nullable column pages including compressed string batches",
          "[rocks_transaction]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	const std::array<DeltaPosition, 2> positions {{{8, {20, 4}, 1}, {15, {21, 9}, 2}}};
	Vector input(LogicalType::BIGINT);
	{
		auto writer = FlatVector::Writer<int64_t>(input, 2);
		writer.WriteNull();
		writer.WriteValue(-8);
	}
	auto page = EncodeColumnPage(input, 0, 2, allocator, RECORD_LIMIT);
	auto encoded =
	    EncodeDeltaRecord(Key(), MutationKind::UPDATE, positions, page.View(), {8, 16}, allocator, RECORD_LIMIT);
	auto decoded = DecodeDeltaRecord(Key(), encoded.View(), {8, 16}, RECORD_LIMIT);
	REQUIRE(decoded.Count() == 2);
	REQUIRE(decoded.Position(1) == positions[1]);
	REQUIRE(decoded.Values().has_value());
	Vector result(LogicalType::BIGINT);
	DecodeColumnPage(*decoded.Values(), allocator, result, RECORD_LIMIT);
	REQUIRE_FALSE(result.Values<int64_t>()[0].IsValid());
	REQUIRE(result.Values<int64_t>()[1].GetValue() == -8);
	Vector strings(LogicalType::VARCHAR);
	const string text(32000, 'd');
	{
		auto writer = FlatVector::Writer<string_t>(strings, 2);
		writer.WriteValue(string_t(text));
		writer.WriteValue(string_t("", 0));
	}
	page = EncodeColumnPage(strings, 0, 2, allocator, RECORD_LIMIT);
	REQUIRE(page.compression == 1);
	encoded = EncodeDeltaRecord(Key(4), MutationKind::INSERT, positions, page.View(), {8, 16}, allocator, RECORD_LIMIT);
	decoded = DecodeDeltaRecord(Key(4), encoded.View(), {8, 16}, RECORD_LIMIT);
	DecodeColumnPage(*decoded.Values(), allocator, result, RECORD_LIMIT);
	REQUIRE(result.Values<string_t>()[0].GetValue().GetString() == text);
	REQUIRE(result.Values<string_t>()[1].GetValue().GetSize() == 0);
}

TEST_CASE("Delta records reject unordered out of range identities and operation column mismatches",
          "[rocks_transaction]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	auto key = Key(0);
	std::array<DeltaPosition, 2> positions {{{9, {9, 0}, 0}, {12, {9, 1}, 1}}};
	auto valid =
	    EncodeDeltaRecord(key, MutationKind::INSERT, positions, std::nullopt, {8, 13}, allocator, RECORD_LIMIT);
	REQUIRE(DecodeDeltaRecord(key, valid.View(), {8, 13}, RECORD_LIMIT).Count() == 2);
	positions[1].ordinal = 13;
	REQUIRE_THROWS(
	    EncodeDeltaRecord(key, MutationKind::INSERT, positions, std::nullopt, {8, 13}, allocator, RECORD_LIMIT));
	positions[1].ordinal = 9;
	REQUIRE_THROWS(
	    EncodeDeltaRecord(key, MutationKind::INSERT, positions, std::nullopt, {8, 13}, allocator, RECORD_LIMIT));
	positions[1].ordinal = 8;
	REQUIRE_THROWS(
	    EncodeDeltaRecord(key, MutationKind::INSERT, positions, std::nullopt, {8, 13}, allocator, RECORD_LIMIT));
	positions[1].ordinal = 12;
	positions[0].incarnation.creation_transaction = 0;
	REQUIRE_THROWS(
	    EncodeDeltaRecord(key, MutationKind::INSERT, positions, std::nullopt, {8, 13}, allocator, RECORD_LIMIT));
	positions[0].incarnation = {9, UINT64_MAX};
	REQUIRE_THROWS(
	    EncodeDeltaRecord(key, MutationKind::INSERT, positions, std::nullopt, {8, 13}, allocator, RECORD_LIMIT));
	positions[0].incarnation = {9, 0};
	REQUIRE_THROWS(
	    EncodeDeltaRecord(key, MutationKind::UPDATE, positions, std::nullopt, {8, 13}, allocator, RECORD_LIMIT));
	key = Key(1);
	REQUIRE_THROWS(
	    EncodeDeltaRecord(key, MutationKind::DELETE, positions, std::nullopt, {8, 13}, allocator, RECORD_LIMIT));
	key = Key(0);
	key.row_range = UINT64_MAX - 1;
	REQUIRE_THROWS(DecodeDeltaRecord(key, valid.View(), {8, UINT64_MAX - 1}, RECORD_LIMIT));
}

TEST_CASE("Delta malformed envelopes fail closed on extra bytes lengths versions and reserved flags",
          "[rocks_transaction]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	const std::array<DeltaPosition, 1> positions {{{8, {9, 0}, 0}}};
	auto encoded =
	    EncodeDeltaRecord(Key(0), MutationKind::INSERT, positions, std::nullopt, {8, 16}, allocator, RECORD_LIMIT);
	for (auto offset : {0, 5, 6, 7, 11, 15, 19, 27, 29, 30, 31, 39, 65}) {
		CAPTURE(offset);
		std::string bytes(encoded.View());
		if (offset == 65) {
			bytes[offset] = 0;
		} else {
			bytes[offset] ^= 0x7f;
		}
		REQUIRE_THROWS(DecodeDeltaRecord(Key(0), bytes, {8, 16}, RECORD_LIMIT));
	}
	auto extra = std::string(encoded.View()) + "x";
	REQUIRE_THROWS(DecodeDeltaRecord(Key(0), extra, {8, 16}, RECORD_LIMIT));
	REQUIRE_THROWS(DecodeDeltaRecord(Key(0), encoded.View(), {8, 16}, 77));
	REQUIRE_THROWS(EncodeDeltaRecord(Key(0), MutationKind::INSERT, positions, std::nullopt, {8, 16}, allocator, 77));
	REQUIRE(DecodeDeltaRecord(Key(0), encoded.View(), {8, 16}, 78).Position(0) == positions[0]);
}
