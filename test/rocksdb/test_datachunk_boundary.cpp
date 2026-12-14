#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/rocksdb/base_codec.hpp"
#include "duckdb/storage/buffer_manager.hpp"

#include <cmath>
#include <limits>
#include <string>

using namespace duckdb;
using namespace duckdb::rocks_storage;

namespace {
constexpr idx_t PAGE_LIMIT = 1 << 20;

void FillIntegers(Vector &input) {
	auto writer = FlatVector::Writer<int64_t>(input, 3);
	writer.WriteValue(-1);
	writer.WriteNull();
	writer.WriteValue(42);
}

ColumnPageView PlainView(uint8_t type, uint32_t count, uint16_t encoding, uint32_t nulls, std::string_view bytes) {
	return {type, count, encoding, 0, nulls, bytes.size(), bytes};
}
} // namespace

TEST_CASE("Storage column codec has canonical little endian bytes and preserves NULL", "[rocks_chunk]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	Vector input(LogicalType::BIGINT);
	FillIntegers(input);
	auto page = EncodeColumnPage(input, 0, 3, allocator, PAGE_LIMIT, false);
	const unsigned char expected[] = {5, 255, 255, 255, 255, 255, 255, 255, 255, 0, 0, 0, 0,
	                                  0, 0,   0,   0,   42,  0,   0,   0,   0,   0, 0, 0};
	REQUIRE(page.View().bytes == std::string(reinterpret_cast<const char *>(expected), sizeof(expected)));
	REQUIRE(page.null_count == 1);
	Vector result(LogicalType::BIGINT);
	DecodeColumnPage(page.View(), allocator, result, PAGE_LIMIT);
	auto values = result.Values<int64_t>();
	REQUIRE(values[0].GetValue() == -1);
	REQUIRE_FALSE(values[1].IsValid());
	REQUIRE(values[2].GetValue() == 42);
}

TEST_CASE("Storage column codec consumes constant dictionary and sliced vectors without flattening", "[rocks_chunk]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	Vector source(LogicalType::BIGINT);
	FillIntegers(source);
	SelectionVector selection(4);
	selection.set_index(0, 2);
	selection.set_index(1, 0);
	selection.set_index(2, 1);
	selection.set_index(3, 2);
	Vector dictionary(source, selection, 4);
	const auto before = dictionary.GetVectorType();
	auto page = EncodeColumnPage(dictionary, 1, 3, allocator, PAGE_LIMIT);
	REQUIRE(dictionary.GetVectorType() == before);
	FillIntegers(source);
	Vector result(LogicalType::BIGINT);
	DecodeColumnPage(page.View(), allocator, result, PAGE_LIMIT);
	auto values = result.Values<int64_t>();
	REQUIRE(values[0].GetValue() == -1);
	REQUIRE_FALSE(values[1].IsValid());
	REQUIRE(values[2].GetValue() == 42);
	Vector constant(Value::BIGINT(-7), count_t(11));
	page = EncodeColumnPage(constant, 2, 8, allocator, PAGE_LIMIT);
	DecodeColumnPage(page.View(), allocator, result, PAGE_LIMIT);
	REQUIRE(result.size() == 8);
	for (auto value : result.Values<int64_t>()) {
		REQUIRE(value.GetValue() == -7);
	}
	REQUIRE(constant.GetVectorType() == VectorType::CONSTANT_VECTOR);
}

TEST_CASE("Storage column codec preserves string bytes empty NULL booleans and double bits", "[rocks_chunk]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	Vector strings(LogicalType::VARCHAR);
	const std::string long_text(32000, 'x');
	{
		auto writer = FlatVector::Writer<string_t>(strings, 4);
		writer.WriteValue(string_t("a\0z", 3));
		writer.WriteValue(string_t("", 0));
		writer.WriteNull();
		writer.WriteValue(string_t(long_text));
	}
	auto page = EncodeColumnPage(strings, 0, 4, allocator, PAGE_LIMIT);
	REQUIRE(page.compression == 1);
	strings.Reference(Value("changed"), count_t(4));
	Vector result(LogicalType::VARCHAR);
	DecodeColumnPage(page.View(), allocator, result, PAGE_LIMIT);
	auto values = result.Values<string_t>();
	REQUIRE(values[0].GetValue().GetString() == std::string("a\0z", 3));
	REQUIRE(values[1].GetValue().GetSize() == 0);
	REQUIRE_FALSE(values[2].IsValid());
	REQUIRE(values[3].GetValue().GetString() == long_text);
	Vector doubles(LogicalType::DOUBLE);
	{
		auto writer = FlatVector::Writer<double>(doubles, 3);
		writer.WriteValue(-0.0);
		writer.WriteValue(std::numeric_limits<double>::infinity());
		writer.WriteValue(std::numeric_limits<double>::quiet_NaN());
	}
	page = EncodeColumnPage(doubles, 0, 3, allocator, PAGE_LIMIT);
	DecodeColumnPage(page.View(), allocator, result, PAGE_LIMIT);
	auto floating = result.Values<double>();
	REQUIRE(std::signbit(floating[0].GetValue()));
	REQUIRE(std::isinf(floating[1].GetValue()));
	REQUIRE(std::isnan(floating[2].GetValue()));
	Vector booleans(LogicalType::BOOLEAN);
	{
		auto writer = FlatVector::Writer<bool>(booleans, 3);
		writer.WriteValue(true);
		writer.WriteNull();
		writer.WriteValue(false);
	}
	page = EncodeColumnPage(booleans, 0, 3, allocator, PAGE_LIMIT);
	DecodeColumnPage(page.View(), allocator, result, PAGE_LIMIT);
	auto bits = result.Values<bool>();
	REQUIRE(bits[0].GetValue());
	REQUIRE_FALSE(bits[1].IsValid());
	REQUIRE_FALSE(bits[2].GetValue());
}

TEST_CASE("Storage column codec rejects malformed payloads without changing output", "[rocks_chunk]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	Vector result(Value::BIGINT(99), count_t(1));
	const std::string bad_boolean("\1\2", 2);
	REQUIRE_THROWS(DecodeColumnPage(PlainView(3, 1, 1, 0, bad_boolean), allocator, result, PAGE_LIMIT));
	REQUIRE(result.Values<int64_t>()[0].GetValue() == 99);
	const std::string bad_padding("\x81\0", 2);
	REQUIRE_THROWS(DecodeColumnPage(PlainView(3, 1, 1, 0, bad_padding), allocator, result, PAGE_LIMIT));
	const std::string bad_null("\0\1", 2);
	REQUIRE_THROWS(DecodeColumnPage(PlainView(3, 1, 1, 1, bad_null), allocator, result, PAGE_LIMIT));
	std::string offsets("\1\0\0\0\0\3\0\0\0a", 10);
	REQUIRE_THROWS(DecodeColumnPage(PlainView(4, 1, 2, 0, offsets), allocator, result, PAGE_LIMIT));
	const std::string valid("\1\1", 2);
	for (idx_t length = 0; length < valid.size(); ++length) {
		REQUIRE_THROWS(DecodeColumnPage(PlainView(3, 1, 1, 0, std::string_view(valid).substr(0, length)), allocator,
		                                result, PAGE_LIMIT));
	}
	auto view = PlainView(3, 1, 1, 0, valid);
	view.decoded_length = UINT64_MAX;
	REQUIRE_THROWS(DecodeColumnPage(view, allocator, result, PAGE_LIMIT));
	view = PlainView(3, 1, 9, 0, valid);
	REQUIRE_THROWS(DecodeColumnPage(view, allocator, result, PAGE_LIMIT));
	view = PlainView(99, 1, 1, 0, valid);
	REQUIRE_THROWS(DecodeColumnPage(view, allocator, result, PAGE_LIMIT));
	REQUIRE_THROWS(StoragePhysicalType(LogicalType::INTEGER));
	DecodeColumnPage(PlainView(3, 1, 1, 0, valid), allocator, result, PAGE_LIMIT);
	REQUIRE(result.Values<bool>()[0].GetValue());
}

TEST_CASE("Storage column buffers and retained outputs remain charged until released", "[rocks_chunk]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto baseline = manager.GetUsedMemory();
	{
		Vector input(Value::BIGINT(123), count_t(5000));
		auto page = EncodeColumnPage(input, 0, 5000, allocator, PAGE_LIMIT, false);
		REQUIRE(manager.GetUsedMemory() >= baseline + page.byte_count);
		Vector result(LogicalType::BIGINT);
		DecodeColumnPage(page.View(), allocator, result, PAGE_LIMIT);
		page.bytes.Reset();
		REQUIRE(manager.GetUsedMemory() >= baseline + 5000 * sizeof(int64_t));
		REQUIRE(result.Values<int64_t>()[4999].GetValue() == 123);
		REQUIRE_THROWS(EncodeColumnPage(input, 0, 5000, allocator, 100, false));
		REQUIRE_THROWS(EncodeColumnPage(input, 4999, 2, allocator, PAGE_LIMIT));
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	Vector empty(LogicalType::VARCHAR);
	auto page = EncodeColumnPage(empty, 0, 0, allocator, PAGE_LIMIT);
	Vector result(LogicalType::VARCHAR);
	DecodeColumnPage(page.View(), allocator, result, PAGE_LIMIT);
	REQUIRE(result.size() == 0);
}

TEST_CASE("Column validity counts preserve word boundaries unaligned inputs and both bitmap conventions",
          "[rocks_chunk][rocks_chunk_validity_count]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	for (idx_t count : {0, 1, 7, 8, 9, 63, 64, 65, 511, 512, 513, 2049}) {
		for (idx_t pattern = 0; pattern < 3; ++pattern) {
			auto valid = [&](idx_t row) {
				return pattern == 0 || (pattern == 2 && row % 3 != 1);
			};
			Vector source(LogicalType::BIGINT, MaxValue<idx_t>(count, 1));
			{
				auto writer = FlatVector::Writer<int64_t>(source, count);
				for (idx_t row = 0; row < count; ++row) {
					if (valid(row)) {
						writer.WriteValue(int64_t(row) - 1024);
					} else {
						writer.WriteNull();
					}
				}
			}
			auto encoded = EncodeColumnPage(source, 0, count, allocator, PAGE_LIMIT, false);
			const auto bitmap_bytes = (count + 7) / 8;
			for (bool null_bitmap : {false, true}) {
				string bytes(encoded.View().bytes);
				if (null_bitmap) {
					for (idx_t index = 0; index < bitmap_bytes; ++index) {
						bytes[index] = char(~uint8_t(bytes[index]));
					}
					if (count % 8) {
						bytes[bitmap_bytes - 1] &= char((1U << (count % 8)) - 1);
					}
				}
				for (idx_t offset = 0; offset < 8; ++offset) {
					auto unaligned = string(offset, 'x') + bytes;
					auto page = encoded.View();
					page.bytes = std::string_view(unaligned).substr(offset);
					page.null_bitmap = null_bitmap;
					for (bool counted : {true, false}) {
						page.null_count = counted ? std::optional<uint32_t>(encoded.null_count) : std::nullopt;
						Vector output(LogicalType::BIGINT);
						DecodeColumnPage(page, allocator, output, PAGE_LIMIT);
						REQUIRE(output.size() == count);
						auto values = output.Values<int64_t>();
						for (idx_t row = 0; row < count; ++row) {
							REQUIRE(values[row].IsValid() == valid(row));
							if (valid(row)) {
								REQUIRE(values[row].GetValue() == int64_t(row) - 1024);
							}
						}
					}
					Vector previous(Value::BIGINT(99), count_t(1));
					page.null_count = encoded.null_count ? encoded.null_count - 1 : 1;
					REQUIRE_THROWS(DecodeColumnPage(page, allocator, previous, PAGE_LIMIT));
					REQUIRE(previous.Values<int64_t>()[0].GetValue() == 99);
					if (count % 8) {
						page.null_count.reset();
						unaligned[offset + bitmap_bytes - 1] |= char(0x80);
						REQUIRE_THROWS(DecodeColumnPage(page, allocator, previous, PAGE_LIMIT));
						REQUIRE(previous.Values<int64_t>()[0].GetValue() == 99);
					}
				}
			}
		}
	}
}
