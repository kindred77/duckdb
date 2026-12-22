#include "duckdb/rocksdb/scan_read_metrics.hpp"
#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/rocksdb/base_file.hpp"
#include "duckdb/rocksdb/base_codec.hpp"
#include "mbedtls_wrapper.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include <array>
#include "test_helpers.hpp"
#include "test_exception_matcher.hpp"

#include <thread>
#include <atomic>

using namespace duckdb;
using namespace duckdb::rocks_storage;

namespace {
class ObservedSHA256Provider : public duckdb_mbedtls::MbedTlsWrapper::AESStateMBEDTLSFactory {
public:
	bool SupportsHash(CryptoHashFunction function) const override {
		return function == CryptoHashFunction::SHA256 ? supported.load()
		                                              : AESStateMBEDTLSFactory::SupportsHash(function);
	}
	void Hash(CryptoHashFunction function, const_data_ptr_t input, idx_t length, data_ptr_t output) const override {
		if (function == CryptoHashFunction::SHA256) {
			++calls;
			if (fail.load()) {
				throw InvalidInputException("Injected native SHA256 provider failure");
			}
		}
		AESStateMBEDTLSFactory::Hash(function, input, length, output);
	}
	void HashBuffer(CryptoHashFunction function, data_ptr_t input, idx_t length, data_ptr_t output) const override {
		++buffer_calls;
		EncryptionUtil::HashBuffer(function, input, length, output);
	}
	mutable std::atomic<idx_t> buffer_calls {0};
	std::atomic<bool> supported {false}, fail {false};
	mutable std::atomic<idx_t> calls {0};
};
} // namespace

TEST_CASE("Base writer sizing includes active directories and final root metadata", "[rocks_base_size]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-size");
	fs.CreateDirectory(root);
	BaseFileOptions options;
	options.compress_pages = false;
	DataChunk data;
	data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(data.data[0], 1).WriteValue(7);
	BaseSegmentWriter writer(fs, manager, root, {1, 1, 1, 1, 1}, {{1, LogicalType::BIGINT}}, options);
	REQUIRE(writer.SizeIfFinished() == 112);
	writer.Append(data);
	const auto first = writer.SizeIfFinished();
	REQUIRE(first == 112 + BaseSegmentWriter::RowGroupMetadataBytes(1, 1) + 9);
	writer.StartRowGroup(2, {{1, LogicalType::BIGINT}});
	writer.Append(data);
	const auto second = writer.SizeIfFinished();
	REQUIRE(second == first + BaseSegmentWriter::RowGroupMetadataBytes(1, 1) + 9);
	auto complete = writer.Finish();
	REQUIRE(complete.Reference().file_size == second);
	REQUIRE_THROWS(writer.SizeIfFinished());
	REQUIRE_THROWS(BaseSegmentWriter::RowGroupMetadataBytes(UINT64_MAX, 1));
}

TEST_CASE("Base scope input footprints exclude other groups and projections without reading payloads",
          "[rocks_base_scope_input]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-scope-input");
	fs.CreateDirectory(root);
	BaseFileOptions options;
	options.page_rows = 2;
	options.compress_pages = false;
	const vector<BaseColumnSpec> columns {{1, LogicalType::BIGINT}, {2, LogicalType::BIGINT}};
	auto fill = [&](DataChunk &input, idx_t rows, int64_t start) {
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT}, rows);
		auto first = FlatVector::Writer<int64_t>(input.data[0], rows);
		auto second = FlatVector::Writer<int64_t>(input.data[1], rows);
		for (idx_t row = 0; row < rows; ++row) {
			first.WriteValue(start + int64_t(row));
			second.WriteValue(start * 10 + int64_t(row));
		}
	};
	DataChunk first, second;
	fill(first, 4, 10);
	fill(second, 16, 20);
	BaseSegmentWriter writer(fs, manager, root, {1, 1, 1, 1, 1}, columns, options);
	writer.Append(first);
	writer.StartRowGroup(2, columns);
	writer.Append(second);
	auto prepared = writer.Finish();
	BaseSegmentReader reader(fs, manager, root, prepared.Reference(), {1, 4}, columns, options);
	const auto footprint = reader.EncodedScopeBytes();
	REQUIRE(footprint < prepared.Reference().file_size);
	REQUIRE(reader.Metrics().payload_bytes == 0);
	BaseSegmentReader shared(reader.Metadata(), {1, 4}, columns);
	REQUIRE(shared.EncodedScopeBytes() == footprint);
	REQUIRE(shared.Metrics().metadata_bytes < reader.Metrics().metadata_bytes);
	REQUIRE(shared.Metrics().payload_bytes == 0);
	BaseSegmentReader projected(reader.Metadata(), {1, 4}, {{2, LogicalType::BIGINT}});
	REQUIRE(projected.EncodedScopeBytes() < footprint);
	BaseSegmentReader other(reader.Metadata(), {2, 16}, columns);
	REQUIRE(other.EncodedScopeBytes() > footprint);
	DataChunk data;
	reader.ReadRange(0, 4, data);
	REQUIRE(footprint == reader.Metrics().metadata_bytes + reader.Metrics().payload_bytes);
	REQUIRE(reader.EncodedScopeBytes() == footprint);
	REQUIRE(data.GetValue(1, 3).GetValue<int64_t>() == 103);
	BaseSegmentWriter single(fs, manager, root, {1, 1, 2, 1, 1}, columns, options);
	single.Append(first);
	auto single_file = single.Finish();
	BaseSegmentReader full(fs, manager, root, single_file.Reference(), {1, 4}, columns, options);
	REQUIRE(full.EncodedScopeBytes() == single_file.Reference().file_size);

	const auto path = fs.JoinPath(root, single_file.Reference().relative_locator);
	auto opened = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	fs.MoveFile(path, path + ".moved");
	BaseSegmentReader handed(fs, manager, root, single_file.Reference(), {1, 4}, columns, options, std::move(opened));
	REQUIRE(handed.EncodedScopeBytes() == full.EncodedScopeBytes());
	fs.MoveFile(path + ".moved", path);
	auto other_file = fs.OpenFile(fs.JoinPath(root, prepared.Reference().relative_locator), FileFlags::FILE_FLAGS_READ);
	BaseSegmentReader fallback(fs, manager, root, single_file.Reference(), {1, 4}, columns, options,
	                           std::move(other_file));
	REQUIRE(fallback.EncodedScopeBytes() == full.EncodedScopeBytes());
}

TEST_CASE("Base logical page lengths normalize physical pagination without decoding", "[rocks_base_directory_proof]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-logical-lengths");
	fs.CreateDirectory(root);
	BaseFileOptions options;
	options.page_rows = 3;
	SECTION("compressed") {
	}
	SECTION("uncompressed") {
		options.compress_pages = false;
	}
	vector<BaseColumnSpec> columns {
	    {1, LogicalType::BIGINT}, {2, LogicalType::DOUBLE}, {3, LogicalType::BOOLEAN}, {4, LogicalType::VARCHAR}};
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(),
	                 {LogicalType::BIGINT, LogicalType::DOUBLE, LogicalType::BOOLEAN, LogicalType::VARCHAR});
	{
		auto keys = FlatVector::Writer<int64_t>(input.data[0], 17);
		auto numbers = FlatVector::Writer<double>(input.data[1], 17);
		auto flags = FlatVector::Writer<bool>(input.data[2], 17);
		auto strings = FlatVector::Writer<string_t>(input.data[3], 17);
		for (int64_t row = 0; row < 17; ++row) {
			keys.WriteValue(row);
			numbers.WriteValue(1.5);
			flags.WriteValue(true);
			if (row % 4 == 0) {
				strings.WriteNull();
			} else {
				strings.WriteValue(string_t("ab"));
			}
		}
	}
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 7, 7}, columns, options);
	writer.Append(input);
	SECTION("short page between appends") {
		writer.Append(input);
		auto prepared = writer.Finish();
		BaseSegmentReader reader(fs, manager, root, prepared.Reference(), {7, 34, 7}, columns, options);
		REQUIRE(reader.LogicalPageBytes(1, 24, 3) == 89);
		REQUIRE_THROWS(reader.LogicalPageBytes(1, 25, 2));
		DataChunk rows;
		reader.ReadRange(24, 3, rows);
		REQUIRE(rows.size() == 3);
		REQUIRE(rows.GetValue(0, 0) == Value::BIGINT(0));
		REQUIRE(rows.GetValue(0, 2) == Value::BIGINT(2));
		return;
	}
	auto prepared = writer.Finish();
	BaseSegmentReader reader(fs, manager, root, prepared.Reference(), {7, 17, 7}, columns, options);
	const std::array<idx_t, 4> expected {203, 203, 84, 163};
	for (idx_t column = 0; column < 4; ++column) {
		REQUIRE(reader.LogicalPageBytes(columns[column].column_id, 7, 17) == expected[column]);
		REQUIRE(expected[column] == 64 + ColumnPageDecodedSize(input.data[column], 0, 17, options.max_page_bytes));
		for (idx_t first = 0; first < 17; first += options.page_rows) {
			for (idx_t end = first; end < 17;) {
				end = MinValue<idx_t>(end + options.page_rows, 17);
				const auto size = ColumnPageDecodedSize(input.data[column], first, end - first, options.max_page_bytes);
				REQUIRE(reader.LogicalPageBytes(columns[column].column_id, 7 + first, end - first) == 64 + size);
			}
		}
	}
	REQUIRE(reader.Metrics().payload_bytes == 0);
	REQUIRE(reader.Metrics().pages_decoded == 0);
	REQUIRE(reader.LogicalPageBytes(1, 7, 3) == 89);
	REQUIRE_THROWS(reader.LogicalPageBytes(1, 8, 2));
	REQUIRE_THROWS(reader.LogicalPageBytes(1, 21, 3));
	REQUIRE_THROWS(reader.LogicalPageBytes(1, 22, 1));
	REQUIRE_THROWS(reader.LogicalPageBytes(1, 24, 1));
	REQUIRE_THROWS(reader.LogicalPageBytes(1, 6, 4));
	REQUIRE_THROWS(reader.LogicalPageBytes(1, 7, 0));
	REQUIRE_THROWS(reader.LogicalPageBytes(5, 7, 17));

	// Revisit the first page after the short final page, with duplicates and descending positions.
	const std::array<uint32_t, 9> selection {9, 7, 7, 23, 22, 8, 9, 10, 12};
	DataChunk output;
	ScanReadMetrics work;
	reader.ReadSelected(selection, output, &work);
	REQUIRE(output.size() == selection.size());
	for (idx_t column = 0; column < columns.size(); ++column) {
		for (idx_t row = 0; row < selection.size(); ++row) {
			REQUIRE(Value::NotDistinctFrom(output.GetValue(column, row), input.GetValue(column, selection[row] - 7)));
		}
	}
	REQUIRE(work.base_pages_decoded == 3 * columns.size());
	REQUIRE(work.base_selection_page_probes == 4 * columns.size());
	REQUIRE(work.base_page_cells_decoded_direct == selection.size() * 3);
	REQUIRE(work.base_page_cells_copied == selection.size());

	const std::array<uint32_t, 9> ordered {7, 7, 9, 10, 10, 12, 22, 23, 23};
	ScanReadMetrics ordered_work;
	reader.ReadSelected(ordered, output, &ordered_work);
	REQUIRE(output.size() == ordered.size());
	for (idx_t column = 0; column < columns.size(); ++column) {
		for (idx_t row = 0; row < ordered.size(); ++row) {
			REQUIRE(Value::NotDistinctFrom(output.GetValue(column, row), input.GetValue(column, ordered[row] - 7)));
		}
	}
	REQUIRE(ordered_work.base_pages_decoded == 3 * columns.size());
	REQUIRE(ordered_work.base_selection_page_probes == 3 * columns.size());
	REQUIRE(ordered_work.base_page_cells_decoded_direct == ordered.size() * 3);
	REQUIRE(ordered_work.base_page_cells_copied == ordered.size());
}

TEST_CASE("Base metadata admission respects remaining host memory before opening files", "[rocks_base_admission]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-host-admission");
	fs.CreateDirectory(root);
	BaseFileOptions options;
	options.max_metadata_bytes = 2048;
	auto prepared = [&]() {
		BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 7}, {{1, LogicalType::BIGINT}}, options);
		return writer.Finish();
	}();
	const auto baseline = manager.GetUsedMemory();
	const auto limit = manager.GetMaxMemory();
	manager.SetMemoryLimit(baseline + 128);
	SECTION("writer") {
		REQUIRE_THROWS_MATCHES(
		    BaseSegmentWriter(fs, manager, root, {1, 2, 4, 1, 7, 1}, {{1, LogicalType::BIGINT}}, options),
		    std::exception, ExceptionMatches(ExceptionType::OUT_OF_MEMORY, Catch::Contains("")));
		REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, BaseObjectLocator(4))));
	}
	SECTION("reader") {
		REQUIRE_THROWS_MATCHES(
		    BaseSegmentReader(fs, manager, root, prepared.Reference(), {7, 0}, {{1, LogicalType::BIGINT}}, options),
		    std::exception, ExceptionMatches(ExceptionType::OUT_OF_MEMORY, Catch::Contains("")));
	}
	manager.SetMemoryLimit(limit);
	REQUIRE(manager.GetUsedMemory() == baseline);
	REQUIRE(fs.FileExists(fs.JoinPath(root, BaseObjectLocator(3))));
}

namespace {
vector<BaseColumnSpec> Columns() {
	return {{1, LogicalType::BIGINT}, {2, LogicalType::DOUBLE}, {3, LogicalType::BOOLEAN}, {4, LogicalType::VARCHAR}};
}

void FillChunk(DataChunk &input, Allocator &allocator) {
	input.Initialize(allocator, {LogicalType::BIGINT, LogicalType::DOUBLE, LogicalType::BOOLEAN, LogicalType::VARCHAR});
	{
		auto writer = FlatVector::Writer<int64_t>(input.data[0], 3);
		writer.WriteValue(-1);
		writer.WriteNull();
		writer.WriteValue(42);
	}
	{
		auto writer = FlatVector::Writer<double>(input.data[1], 3);
		writer.WriteValue(1.25);
		writer.WriteValue(-2.5);
		writer.WriteNull();
	}
	{
		auto writer = FlatVector::Writer<bool>(input.data[2], 3);
		writer.WriteValue(true);
		writer.WriteValue(false);
		writer.WriteNull();
	}
	{
		auto writer = FlatVector::Writer<string_t>(input.data[3], 3);
		writer.WriteValue(string_t("a\0z", 3));
		writer.WriteNull();
		writer.WriteValue(string_t("", 0));
	}
}

uint64_t ReadLE(FileSystem &fs, FileHandle &file, idx_t offset, idx_t width) {
	uint8_t data[8];
	fs.Read(file, data, width, offset);
	uint64_t result = 0;
	for (idx_t i = 0; i < width; ++i) {
		result |= uint64_t(data[i]) << (i * 8);
	}
	return result;
}

void FlipByte(FileSystem &fs, const string &path, idx_t offset) {
	auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_WRITE);
	uint8_t value;
	fs.Read(*file, &value, 1, offset);
	value ^= 0x80;
	fs.Write(*file, &value, 1, offset);
	file->Sync();
}

void WriteLE(FileSystem &fs, FileHandle &file, idx_t offset, uint64_t value, idx_t width) {
	uint8_t data[8];
	for (idx_t i = 0; i < width; ++i) {
		data[i] = uint8_t(value >> (i * 8));
	}
	fs.Write(file, data, width, offset);
}

std::array<uint8_t, 32> RangeHash(FileSystem &fs, FileHandle &file, idx_t offset, idx_t length) {
	string bytes(length, '\0');
	fs.Read(file, bytes.data(), length, offset);
	std::array<uint8_t, 32> result;
	duckdb_mbedtls::MbedTlsWrapper::ComputeSha256Hash(bytes.data(), bytes.size(),
	                                                  reinterpret_cast<char *>(result.data()));
	return result;
}
} // namespace

TEST_CASE("Base file packs distinct immutable rowgroups with independent physical schemas", "[rocks_base_groups]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-multiple-groups");
	fs.CreateDirectory(root);
	BaseFileOptions options;
	options.page_rows = 2;
	DataChunk input;
	FillChunk(input, manager.GetBufferAllocator());
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 9}, Columns(), options);
	writer.Append(input);
	writer.StartRowGroup(7, Columns(), 100);
	writer.Append(input);
	writer.Append(input);
	writer.StartRowGroup(11, {{1, LogicalType::VARCHAR}}, 0);
	DataChunk changed;
	changed.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR});
	{
		auto strings = FlatVector::Writer<string_t>(changed.data[0], 2);
		strings.WriteValue(string_t("new schema"));
		strings.WriteNull();
	}
	writer.Append(changed);
	auto prepared = writer.Finish();
	const auto ref = prepared.Reference();
	DataChunk output;
	{
		BaseSegmentReader first(fs, manager, root, ref, {9, 3}, {{1, LogicalType::BIGINT}}, options);
		REQUIRE(first.Metrics().directories_read == 1);
		first.ReadRange(0, 3, output);
		REQUIRE(output.GetValue(0, 2).GetValue<int64_t>() == 42);
	}
	{
		BaseSegmentReader second(fs, manager, root, ref, {7, 6, 100}, {{4, LogicalType::VARCHAR}}, options);
		REQUIRE(second.Metrics().directories_read == 1);
		second.ReadRange(102, 3, output);
		REQUIRE(output.GetValue(0, 0).GetValue<string>().empty());
		REQUIRE(output.GetValue(0, 1).GetValue<string>() == string("a\0z", 3));
		REQUIRE(output.GetValue(0, 2).IsNull());
		const std::array<uint32_t, 3> selected {105, 100, 101};
		second.ReadSelected(selected, output);
		REQUIRE(output.GetValue(0, 0).GetValue<string>().empty());
		REQUIRE(output.GetValue(0, 1).GetValue<string>() == string("a\0z", 3));
		REQUIRE(output.GetValue(0, 2).IsNull());
	}
	BaseSegmentReader third(fs, manager, root, ref, {11, 2}, {{1, LogicalType::VARCHAR}}, options);
	third.ReadRange(0, 2, output);
	REQUIRE(output.GetValue(0, 0).GetValue<string>() == "new schema");
	REQUIRE(output.GetValue(0, 1).IsNull());
	REQUIRE_THROWS(BaseSegmentReader(fs, manager, root, ref, {11, 2}, {{1, LogicalType::BIGINT}}, options));
	REQUIRE_THROWS(BaseSegmentReader(fs, manager, root, ref, {7, 5, 100}, Columns(), options));
	REQUIRE_THROWS(BaseSegmentReader(fs, manager, root, ref, {10, 3}, {}, options));
	{
		auto file = fs.OpenFile(fs.JoinPath(root, ref.relative_locator), FileFlags::FILE_FLAGS_READ);
		const auto footer = ReadLE(fs, *file, ref.file_size - 32, 8);
		const auto entries = ReadLE(fs, *file, footer + 12, 4);
		idx_t changed_directory = 0;
		for (idx_t i = 0; i < entries; ++i) {
			const auto entry = footer + 16 + i * 80;
			if (ReadLE(fs, *file, entry, 8) == 11) {
				changed_directory = ReadLE(fs, *file, entry + 24, 8);
			}
		}
		REQUIRE(changed_directory > 0);
		file.reset();
		FlipByte(fs, fs.JoinPath(root, ref.relative_locator), changed_directory);
	}
	BaseSegmentReader unaffected(fs, manager, root, ref, {9, 3}, {{1, LogicalType::BIGINT}}, options);
	unaffected.ReadRange(0, 3, output);
	REQUIRE(output.GetValue(0, 2).GetValue<int64_t>() == 42);
	REQUIRE_THROWS(BaseSegmentReader(fs, manager, root, ref, {11, 2}, {{1, LogicalType::VARCHAR}}, options));
}

TEST_CASE("Base readers share authenticated file metadata across independent rowgroup scopes",
          "[rocks_base_shared_metadata]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-shared-file-metadata");
	fs.CreateDirectory(root);
	BaseFileOptions options;
	options.max_metadata_bytes = 64 * 1024;
	DataChunk input;
	FillChunk(input, manager.GetBufferAllocator());
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 7}, Columns(), options);
	writer.Append(input);
	writer.StartRowGroup(9, Columns(), 100);
	writer.Append(input);
	auto prepared = writer.Finish();
	const auto baseline = manager.GetUsedMemory();
	DataChunk output;
	std::shared_ptr<const BaseFileMetadata> retained;
	{
		auto first = make_uniq<BaseSegmentReader>(fs, manager, root, prepared.Reference(), BaseReadScope {7, 3},
		                                          vector<BaseColumnSpec> {{1, LogicalType::BIGINT}}, options);
		auto second = make_uniq<BaseSegmentReader>(first->Metadata(), BaseReadScope {9, 3, 100},
		                                           vector<BaseColumnSpec> {{4, LogicalType::VARCHAR}});
		REQUIRE(manager.GetUsedMemory() < baseline + 2 * options.max_metadata_bytes);
		{
			BaseSegmentReader independent(fs, manager, root, prepared.Reference(), {9, 3, 100},
			                              {{4, LogicalType::VARCHAR}}, options);
			REQUIRE(second->Metrics().metadata_bytes < independent.Metrics().metadata_bytes);
		}
		REQUIRE_THROWS(BaseSegmentReader(first->Metadata(), {10, 3}, {}));
		REQUIRE_THROWS(BaseSegmentReader(first->Metadata(), {9, 2, 100}, {{1, LogicalType::BIGINT}}));
		REQUIRE_THROWS(BaseSegmentReader(first->Metadata(), {9, 3, 100}, {{1, LogicalType::VARCHAR}}));
		REQUIRE_THROWS(BaseSegmentReader(nullptr, {9, 3, 100}, {{1, LogicalType::BIGINT}}));
		retained = first->Metadata();
		first.reset();
		second->ReadRange(100, 3, output);
		REQUIRE(output.GetValue(0, 0).GetValue<string>() == string("a\0z", 3));
		REQUIRE(output.GetValue(0, 1).IsNull());
		REQUIRE(output.GetValue(0, 2).GetValue<string>().empty());
	}
	REQUIRE(output.GetValue(0, 0).GetValue<string>() == string("a\0z", 3));
	output.Destroy();
	REQUIRE(manager.GetUsedMemory() > baseline);
	retained.reset();
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Independent Base scopes concurrently read one authenticated file handle", "[rocks_base_shared_metadata]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-shared-file-concurrent");
	fs.CreateDirectory(root);
	DataChunk input;
	FillChunk(input, manager.GetBufferAllocator());
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 7}, Columns());
	writer.Append(input);
	writer.StartRowGroup(9, Columns(), 100);
	writer.Append(input);
	auto prepared = writer.Finish();
	BaseSegmentReader first(fs, manager, root, prepared.Reference(), {7, 3}, {{1, LogicalType::BIGINT}});
	const auto metadata = first.Metadata();
	std::array<std::exception_ptr, 2> errors;
	auto read = [&](idx_t worker) {
		try {
			const bool strings = worker != 0;
			BaseSegmentReader reader(metadata, strings ? BaseReadScope {9, 3, 100} : BaseReadScope {7, 3},
			                         strings ? vector<BaseColumnSpec> {{4, LogicalType::VARCHAR}}
			                                 : vector<BaseColumnSpec> {{1, LogicalType::BIGINT}});
			for (idx_t iteration = 0; iteration < 64; ++iteration) {
				DataChunk output;
				reader.ReadRange(strings ? 100 : 0, 3, output);
				const bool valid = output.GetValue(0, 1).IsNull() &&
				                   (strings ? output.GetValue(0, 0).GetValue<string>() == string("a\0z", 3)
				                            : output.GetValue(0, 2).GetValue<int64_t>() == 42);
				if (!valid) {
					throw InternalException("Concurrent Base scope read returned another range");
				}
			}
		} catch (...) {
			errors[worker] = std::current_exception();
		}
	};
	std::thread first_worker(read, 0);
	std::thread second_worker(read, 1);
	first_worker.join();
	second_worker.join();
	for (const auto &error : errors) {
		if (error) {
			std::rethrow_exception(error);
		}
	}
}

TEST_CASE("Base writer bounds metadata across many small appends and sealed rowgroups", "[rocks_base_group_scale]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-group-directory-scale");
	fs.CreateDirectory(root);
	BaseFileOptions options;
	options.max_metadata_bytes = 64 * 1024;
	options.page_rows = 3;
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	{
		auto values = FlatVector::Writer<int64_t>(input.data[0], 3);
		values.WriteValue(1);
		values.WriteValue(2);
		values.WriteValue(3);
	}
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 1}, {{1, LogicalType::BIGINT}}, options);
	for (RowGroupId group = 1; group <= 32; ++group) {
		if (group != 1) {
			writer.StartRowGroup(group, {{1, LogicalType::BIGINT}});
		}
		for (idx_t batch = 0; batch < 16; ++batch) {
			writer.Append(input);
		}
	}
	auto prepared = writer.Finish();
	for (RowGroupId group = 1; group <= 32; ++group) {
		BaseSegmentReader reader(fs, manager, root, prepared.Reference(), {group, 48}, {{1, LogicalType::BIGINT}},
		                         options);
		REQUIRE(reader.Metrics().directories_read == 1);
		DataChunk output;
		reader.ReadRange(0, 48, output);
		for (idx_t row = 0; row < 48; ++row) {
			REQUIRE(output.GetValue(0, row).GetValue<int64_t>() == int64_t(row % 3 + 1));
		}
	}
}

TEST_CASE("Base writer releases sealed pages before admitting the next schema", "[rocks_base_group_admission]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-group-release-admission");
	fs.CreateDirectory(root);
	BaseFileOptions options;
	options.max_metadata_bytes = 64 * 1024;
	options.page_rows = 3;
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	{
		auto values = FlatVector::Writer<int64_t>(input.data[0], 3);
		values.WriteValue(1);
		values.WriteValue(2);
		values.WriteValue(3);
	}
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 1}, {{1, LogicalType::BIGINT}}, options);
	for (idx_t batch = 0; batch < 123; ++batch) {
		writer.Append(input);
	}
	writer.StartRowGroup(2, {{1, LogicalType::BIGINT}});
	writer.Append(input);
	auto prepared = writer.Finish();
	BaseSegmentReader reader(fs, manager, root, prepared.Reference(), {2, 3}, {{1, LogicalType::BIGINT}}, options);
	DataChunk output;
	reader.ReadRange(0, 3, output);
	REQUIRE(output.GetValue(0, 2).GetValue<int64_t>() == 3);
}

TEST_CASE("Interleaved Base page ranges cannot overlap any rowgroup metadata", "[rocks_base_groups]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-interleaved-range-proof");
	fs.CreateDirectory(root);
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	{
		auto values = FlatVector::Writer<int64_t>(input.data[0], 3);
		values.WriteValue(1);
		values.WriteValue(2);
		values.WriteValue(3);
	}
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 1}, {{1, LogicalType::BIGINT}});
	writer.Append(input);
	writer.StartRowGroup(2, {{1, LogicalType::BIGINT}});
	writer.Append(input);
	auto prepared = writer.Finish();
	auto reference = prepared.Reference();
	{
		auto file = fs.OpenFile(fs.JoinPath(root, reference.relative_locator),
		                        FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_WRITE);
		const auto footer = ReadLE(fs, *file, reference.file_size - 32, 8);
		const auto footer_length = ReadLE(fs, *file, reference.file_size - 24, 8);
		const auto first_directory = ReadLE(fs, *file, footer + 16 + 24, 8);
		const auto second = footer + 16 + 80;
		const auto directory = ReadLE(fs, *file, second + 24, 8);
		const auto length = ReadLE(fs, *file, second + 32, 8);
		WriteLE(fs, *file, directory + 16 + 16, first_directory, 8);
		auto hash = RangeHash(fs, *file, directory, length);
		fs.Write(*file, hash.data(), hash.size(), second + 48);
		reference.footer_sha256 = RangeHash(fs, *file, footer, footer_length);
		file->Sync();
	}
	REQUIRE_THROWS_MATCHES(
	    BaseSegmentReader(fs, manager, root, reference, {2, 3}, {{1, LogicalType::BIGINT}}), std::exception,
	    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("overlaps a column directory")));
}

TEST_CASE("Base group transitions preserve failure fences file limits and private ownership", "[rocks_base_groups]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-group-transition-fences");
	fs.CreateDirectory(root);
	DataChunk input;
	FillChunk(input, manager.GetBufferAllocator());
	const auto baseline = manager.GetUsedMemory();
	for (idx_t variant = 0; variant < 5; ++variant) {
		CAPTURE(variant);
		const auto object = variant + 1;
		{
			BaseFileOptions options;
			if (variant == 4) {
				options.max_file_bytes = 128;
				options.compress_pages = false;
			}
			BaseSegmentWriter writer(fs, manager, root, {1, 2, object, 1, 7}, Columns(), options);
			if (variant == 0) {
				REQUIRE_THROWS(writer.StartRowGroup(9, Columns()));
			} else if (variant == 4) {
				REQUIRE_THROWS(writer.Append(input));
			} else {
				writer.Append(input);
				if (variant == 1) {
					REQUIRE_THROWS(writer.StartRowGroup(7, Columns()));
				} else if (variant == 2) {
					REQUIRE_THROWS(writer.StartRowGroup(9, {{1, LogicalType::BIGINT}, {1, LogicalType::BIGINT}}));
				} else {
					REQUIRE_THROWS(writer.StartRowGroup(9, Columns(), UINT64_MAX));
				}
			}
			REQUIRE_THROWS(writer.Finish());
			REQUIRE_THROWS(writer.Append(input));
		}
		REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, BaseObjectLocator(object))));
		REQUIRE(manager.GetUsedMemory() == baseline);
	}
}

TEST_CASE("Base files roundtrip projected ranges across pages and rowgroups with independent outputs",
          "[rocks_base][rocks_base_contiguous]") {
	bool selected = false;
	SECTION("range") {
	}
	SECTION("selected range") {
		selected = true;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = BufferAllocator::Get(*db.instance);
	const auto root = TestCreatePath("base-ranges");
	fs.CreateDirectory(root);
	BaseFileOptions options;
	options.page_rows = 2;
	DataChunk input;
	FillChunk(input, allocator);
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 7}, Columns(), options);
	writer.Append(input);
	writer.Append(input);
	auto prepared = writer.Finish();
	const auto ref = prepared.Reference();
	REQUIRE(ref.catalog_id == 1);
	REQUIRE(ref.table_id == 2);
	REQUIRE(ref.relative_locator == "base/0000000000000003.yhb");
	input.Destroy();
	DataChunk output;
	{
		BaseSegmentReader reader(fs, manager, root, ref, {7, 6}, {{4, LogicalType::VARCHAR}, {1, LogicalType::BIGINT}},
		                         options);
		REQUIRE(reader.RowCount() == 6);
		REQUIRE(reader.Metrics().directories_read == 2);
		ScanReadMetrics work;
		if (selected) {
			const std::array<uint32_t, 4> rows {1, 2, 3, 4};
			reader.ReadSelected(rows, output, &work);
			REQUIRE(work.base_selection_page_probes == 0);
		} else {
			reader.ReadRange(1, 4, output, &work);
		}
		REQUIRE(work.base_page_cells_copied == 0);
		REQUIRE(work.base_page_cells_decoded_direct == 8);
		REQUIRE(reader.Metrics().rows_returned == 4);
		REQUIRE(reader.Metrics().pages_decoded == 6);
	}
	REQUIRE(output.size() == 4);
	REQUIRE(output.ColumnCount() == 2);
	REQUIRE(output.GetValue(0, 0).IsNull());
	REQUIRE(output.GetValue(0, 1).GetValue<string>().empty());
	REQUIRE(output.GetValue(0, 2).GetValue<string>() == string("a\0z", 3));
	REQUIRE(output.GetValue(0, 3).IsNull());
	REQUIRE(output.GetValue(1, 0).IsNull());
	REQUIRE(output.GetValue(1, 1).GetValue<int64_t>() == 42);
	REQUIRE(output.GetValue(1, 2).GetValue<int64_t>() == -1);
	BaseSegmentReader all(fs, manager, root, ref, {7, 6}, Columns(), options);
	all.ReadRange(0, 3, output);
	REQUIRE(output.GetValue(1, 0).GetValue<double>() == 1.25);
	REQUIRE_FALSE(output.GetValue(2, 1).GetValue<bool>());
	REQUIRE(output.GetValue(2, 2).IsNull());
	REQUIRE_THROWS(all.ReadRange(5, 2, output));
	all.ReadRange(6, 0, output);
	REQUIRE(output.size() == 0);
}

TEST_CASE("Published integer pages reuse spare block bytes without changing visibility or page identity",
          "[rocks_base_packed_integers]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("published-integer-pages");
	fs.CreateDirectory(root);
	BaseFileOptions options;
	options.compress_pages = true;
	options.page_rows = 1024;
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1024);
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 7}, {{1, LogicalType::BIGINT}}, options);
	for (idx_t page = 0; page < 2; ++page) {
		input.Reset();
		{
			auto values = FlatVector::Writer<int64_t>(input.data[0], 1024);
			for (idx_t i = 0; i < 1024; ++i) {
				if (i == 17) {
					values.WriteNull();
				} else {
					values.WriteValue(page ? -int64_t(i) - 1 : int64_t(i));
				}
			}
		}
		writer.Append(input);
	}
	auto prepared = writer.Finish();
	options.verified_pages = CreateVerifiedBasePages(manager);
	const auto read = [&](idx_t expected_hits) {
		BaseSegmentReader reader(fs, manager, root, prepared.Reference(), {7, 2048}, {{1, LogicalType::BIGINT}},
		                         options);
		ScanReadMetrics work;
		DataChunk out;
		reader.ReadRange(0, 2048, out, &work);
		REQUIRE(out.size() == 2048);
		for (idx_t i = 0; i < 2048; ++i) {
			auto value = out.GetValue(0, i);
			if (i % 1024 == 17) {
				REQUIRE(value.IsNull());
			} else {
				REQUIRE(value.GetValue<int64_t>() == (i < 1024 ? int64_t(i) : -int64_t(i - 1024) - 1));
			}
		}
		REQUIRE(work.base_packed_hits == expected_hits);
		return reader.Metrics().payload_bytes;
	};
	REQUIRE(read(0) > 0);
	REQUIRE(read(0) > 0);
	options.published_version = 17;
	REQUIRE(read(0) > 0);
	REQUIRE(read(0) == 0);
	options.verified_pages = CreateVerifiedBasePages(manager, true);
	REQUIRE(read(0) > 0);
	REQUIRE(read(1) == 0);
	{
		BaseSegmentReader reader(fs, manager, root, prepared.Reference(), {7, 2048}, {{1, LogicalType::BIGINT}},
		                         options);
		ScanReadMetrics work;
		DataChunk out;
		const uint32_t selection[] = {17, 1023, 1041, 2047};
		reader.ReadSelected(selection, out, &work);
		REQUIRE(work.base_packed_hits == 1);
		REQUIRE(out.GetValue(0, 0).IsNull());
		REQUIRE(out.GetValue(0, 1).GetValue<int64_t>() == 1023);
		REQUIRE(out.GetValue(0, 2).IsNull());
		REQUIRE(out.GetValue(0, 3).GetValue<int64_t>() == -1024);
	}
	++options.published_version;
	REQUIRE(read(0) > 0);
	REQUIRE(read(1) == 0);
	options.verified_pages = CreateVerifiedBasePages(manager, true);
	REQUIRE(read(0) > 0);
}

TEST_CASE("Only resident published Base pages defer detection of payload changes", "[rocks_verified_pages]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("verified-base-pages");
	fs.CreateDirectory(root);
	BaseFileOptions options;
	const auto mode = GENERATE(0, 1, 2, 3, 4, 5);
	const idx_t rows = mode == 4 ? 64 : mode == 3 ? 2048 : 1024;
	const bool check_directory = mode == 1;
	const bool published = mode >= 2;
	options.published_version = published ? 17 : 0;
	if (check_directory) {
		options.page_rows = 64;
	}
	options.compress_pages = mode == 5;
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, rows);
	{
		auto writer = FlatVector::Writer<int64_t>(input.data[0], rows);
		for (idx_t i = 0; i < rows; ++i) {
			writer.WriteValue(int64_t(i));
		}
	}
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 7}, {{1, LogicalType::BIGINT}}, options);
	writer.Append(input);
	auto prepared = writer.Finish();
	const auto path = fs.JoinPath(root, prepared.Reference().relative_locator);
	idx_t offset;
	{
		auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
		const auto footer = ReadLE(fs, *file, prepared.Reference().file_size - 32, 8);
		const auto directory = ReadLE(fs, *file, footer + 16 + 24, 8);
		offset = check_directory ? directory : ReadLE(fs, *file, directory + 32, 8);
	}
	const auto baseline = manager.GetUsedMemory();
	options.verified_pages = CreateVerifiedBasePages(manager, mode == 5);
	idx_t payload_bytes = 0;
	auto read = [&]() {
		BaseSegmentReader reader(fs, manager, root, prepared.Reference(), {7, rows}, {{1, LogicalType::BIGINT}},
		                         options);
		DataChunk output;
		ScanReadMetrics work;
		reader.ReadRange(0, rows, output, &work);
		payload_bytes = reader.Metrics().payload_bytes;
		REQUIRE(work.base_packed_hits == (mode == 5 && !payload_bytes ? 1 : 0));
		if (work.base_packed_hits) {
			REQUIRE(output.size() == rows);
			auto values = output.data[0].Values<int64_t>();
			for (idx_t row = 0; row < rows; ++row) {
				REQUIRE(values[row].IsValid());
				REQUIRE(values[row].GetValue() == int64_t(row));
			}
		}
		return output.GetValue(0, rows - 1).GetValue<int64_t>();
	};
	REQUIRE(read() == int64_t(rows - 1));
	REQUIRE(payload_bytes > 0);
	if (mode == 3) {
		REQUIRE(payload_bytes > 16384);
	}
	if (mode == 4) {
		REQUIRE(payload_bytes >= 512);
		REQUIRE(payload_bytes < 1024);
	}
	REQUIRE(read() == int64_t(rows - 1));
	REQUIRE((payload_bytes == 0) == published);
	const auto used = manager.GetUsedMemory();
	REQUIRE(used > baseline + 8192);
	SECTION("resident") {
		if (published) {
			FlipByte(fs, path, offset + 512);
			REQUIRE(read() == int64_t(rows - 1));
			REQUIRE(payload_bytes == 0);
			++options.published_version;
			REQUIRE_THROWS_WITH(read(), Catch::Contains("Base page checksum mismatch"));
			--options.published_version;
			options.verified_pages = CreateVerifiedBasePages(manager);
			FlipByte(fs, path, offset + 512);
		}
	}
	SECTION("evicted") {
		const auto limit = manager.GetMaxMemory();
		manager.SetMemoryLimit(used - 4096);
		manager.SetMemoryLimit(limit);
		REQUIRE(manager.GetUsedMemory() < used);
	}
	FlipByte(fs, path, offset + 512);
	REQUIRE_THROWS_WITH(read(), Catch::Contains(check_directory ? "Base column directory checksum mismatch"
	                                                            : "Base page checksum mismatch"));
	FlipByte(fs, path, offset + 512);
	REQUIRE(read() == int64_t(rows - 1));
	options.verified_pages.reset();
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Published Base pages with equal digests keep distinct offsets under cache pressure",
          "[rocks_verified_page_collisions]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("verified-page-collisions");
	fs.CreateDirectory(root);
	BaseFileOptions options;
	options.page_rows = 128;
	options.compress_pages = false;
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 2048);
	{
		auto values = FlatVector::Writer<int64_t>(input.data[0], 2048);
		for (idx_t i = 0; i < 2048; ++i) {
			values.WriteValue(int64_t(i % options.page_rows));
		}
	}
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 7}, {{1, LogicalType::BIGINT}}, options);
	writer.Append(input);
	writer.Append(input);
	auto prepared = writer.Finish();
	const auto baseline = manager.GetUsedMemory();
	options.published_version = 17;
	options.verified_pages = CreateVerifiedBasePages(manager);
	const auto read = [&]() {
		BaseSegmentReader reader(fs, manager, root, prepared.Reference(), {7, 4096}, {{1, LogicalType::BIGINT}},
		                         options);
		for (idx_t first : {0, 2048}) {
			DataChunk result;
			reader.ReadRange(first, 2048, result);
			REQUIRE(result.GetValue(0, 2047).GetValue<int64_t>() == 127);
		}
		REQUIRE(reader.Metrics().pages_decoded == 32);
		return reader.Metrics().payload_bytes;
	};
	const auto cold = read();
	REQUIRE(cold >= 32 * 1024);
	REQUIRE(read() == 0);
	++options.published_version;
	REQUIRE(read() == cold);
	REQUIRE(read() == 0);
	++options.published_version;
	REQUIRE(read() == cold);
	std::array<std::exception_ptr, 3> errors {};
	auto compete = [&](idx_t worker) {
		try {
			auto local = options;
			for (idx_t pass = 0; pass < 16; ++pass) {
				local.published_version = 17 + (worker + pass) % errors.size();
				BaseSegmentReader reader(fs, manager, root, prepared.Reference(), {7, 4096}, {{1, LogicalType::BIGINT}},
				                         local);
				DataChunk result;
				reader.ReadRange((pass % 2) * 2048, 2048, result);
				for (idx_t row = 0; row < 2048; ++row) {
					if (result.GetValue(0, row).GetValue<int64_t>() != int64_t(row % local.page_rows)) {
						throw InternalException("Incorrect concurrent Base page");
					}
				}
			}
		} catch (...) {
			errors[worker] = std::current_exception();
		}
	};
	std::thread first(compete, 0);
	std::thread second(compete, 1);
	compete(2);
	first.join();
	second.join();
	for (const auto &error : errors) {
		if (error) {
			std::rethrow_exception(error);
		}
	}
	options.verified_pages.reset();
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Published Base strings survive cache destruction and reader close", "[rocks_base_pinned_strings]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("published-base-strings");
	fs.CreateDirectory(root);
	BaseFileOptions options;
	options.compress_pages = false;
	const string value = string(60, 'a') + string("\0end", 4);
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR}, 1024);
	{
		auto strings = FlatVector::Writer<string_t>(input.data[0], 1024);
		strings.WriteNull();
		strings.WriteValue(string_t("tiny"));
		for (idx_t i = 2; i < 1024; ++i) {
			strings.WriteValue(string_t(value));
		}
	}
	const idx_t pages = GENERATE(1, 2);
	options.page_rows = 1024;
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 7}, {{1, LogicalType::VARCHAR}}, options);
	writer.Append(input);
	if (pages == 2) {
		writer.Append(input);
	}
	auto prepared = writer.Finish();
	const auto baseline = manager.GetUsedMemory();
	{
		options.verified_pages = CreateVerifiedBasePages(manager);
		options.published_version = 17;
		DataChunk retained;
		{
			BaseSegmentReader reader(fs, manager, root, prepared.Reference(), {7, 1024 * pages},
			                         {{1, LogicalType::VARCHAR}}, options);
			DataChunk cold;
			reader.ReadRange(0, 1024 * pages, cold);
			const auto bytes = reader.Metrics().payload_bytes;
			REQUIRE(bytes > 0);
			reader.ReadRange(0, 1024 * pages, retained);
			REQUIRE(reader.Metrics().payload_bytes == bytes);
		}
		options.verified_pages.reset();
		REQUIRE(retained.GetValue(0, 0).IsNull());
		REQUIRE(retained.GetValue(0, 1).GetValue<string>() == "tiny");
		REQUIRE(retained.GetValue(0, 1023).GetValue<string>() == value);
		REQUIRE(retained.GetValue(0, 1024 * pages - 1).GetValue<string>() == value);
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Base projection skips other column payloads and failed late columns preserve the previous batch",
          "[rocks_base]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = BufferAllocator::Get(*db.instance);
	const auto root = TestCreatePath("base-projection-corruption");
	fs.CreateDirectory(root);
	BaseFileOptions options;
	options.compress_pages = false;
	DataChunk input;
	FillChunk(input, allocator);
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 7}, Columns(), options);
	writer.Append(input);
	auto prepared = writer.Finish();
	const auto path = fs.JoinPath(root, prepared.Reference().relative_locator);
	idx_t column_directory;
	idx_t page_offset;
	{
		auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
		const auto footer = ReadLE(fs, *file, prepared.Reference().file_size - 32, 8);
		column_directory = ReadLE(fs, *file, footer + 16 + 3 * 80 + 24, 8);
		page_offset = ReadLE(fs, *file, column_directory + 32, 8);
	}
	FlipByte(fs, path, page_offset);
	DataChunk output;
	bool selected = false;
	SECTION("range") {
	}
	SECTION("selected") {
		selected = true;
	}
	optional_ptr<ScanReadMetrics> scan_metrics;
	auto read = [&](BaseSegmentReader &reader) {
		const std::array<uint32_t, 3> probes {0, 1, 2};
		if (selected) {
			reader.ReadSelected(probes, output, scan_metrics);
		} else {
			reader.ReadRange(0, 3, output, scan_metrics);
		}
	};
	BaseSegmentReader projected(fs, manager, root, prepared.Reference(), {7, 3}, {{1, LogicalType::BIGINT}}, options);
	read(projected);
	REQUIRE(output.GetValue(0, 2).GetValue<int64_t>() == 42);
	BaseSegmentReader all(fs, manager, root, prepared.Reference(), {7, 3}, Columns(), options);
	const auto metrics = all.Metrics();
	ScanReadMetrics failed_work;
	scan_metrics = &failed_work;
	REQUIRE_THROWS(read(all));
	REQUIRE(failed_work.base_gets == 4);
	REQUIRE(failed_work.base_pages_decoded == 3);
	REQUIRE(failed_work.base_rows_decoded == 9);
	REQUIRE(failed_work.base_bytes > 0);
	REQUIRE(output.ColumnCount() == 1);
	REQUIRE(output.GetValue(0, 2).GetValue<int64_t>() == 42);
	REQUIRE(all.Metrics().payload_bytes == metrics.payload_bytes);
	REQUIRE(all.Metrics().rows_returned == 0);
	FlipByte(fs, path, column_directory);
	BaseSegmentReader still_projected(fs, manager, root, prepared.Reference(), {7, 3}, {{1, LogicalType::BIGINT}},
	                                  options);
	read(still_projected);
	REQUIRE(output.GetValue(0, 0).GetValue<int64_t>() == -1);
	REQUIRE_THROWS(BaseSegmentReader(fs, manager, root, prepared.Reference(), {7, 3}, Columns(), options));
}

TEST_CASE("Base files reject truncation unknown versions and identity mismatch without publishing", "[rocks_base]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-invalid");
	fs.CreateDirectory(root);
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 7}, Columns());
	auto prepared = writer.Finish();
	BaseSegmentReader empty(fs, manager, root, prepared.Reference(), {7, 0}, Columns());
	DataChunk output;
	empty.ReadRange(0, 0, output);
	REQUIRE(output.size() == 0);
	auto ref = prepared.Reference();
	ref.schema_version = 2;
	REQUIRE_THROWS(BaseSegmentReader(fs, manager, root, ref, {7, 0}, Columns()));
	const auto path = fs.JoinPath(root, prepared.Reference().relative_locator);
	FlipByte(fs, path, 8);
	REQUIRE_THROWS(BaseSegmentReader(fs, manager, root, prepared.Reference(), {7, 0}, Columns()));
	FlipByte(fs, path, 8);
	{
		auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE);
		file->Truncate(prepared.Reference().file_size - 1);
	}
	REQUIRE_THROWS(BaseSegmentReader(fs, manager, root, prepared.Reference(), {7, 0}, Columns()));
}

TEST_CASE("Base private owners clean only their files and metadata reservations release after outputs",
          "[rocks_base]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-ownership");
	fs.CreateDirectory(root);
	const auto baseline = manager.GetUsedMemory();
	string path;
	{
		BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 7}, Columns());
		auto prepared = writer.Finish();
		path = fs.JoinPath(root, prepared.Reference().relative_locator);
		REQUIRE(fs.FileExists(path));
	}
	REQUIRE_FALSE(fs.FileExists(path));
	REQUIRE(manager.GetUsedMemory() == baseline);
	{
		BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 7}, Columns());
		auto prepared = writer.Finish();
		prepared.Retain();
	}
	REQUIRE(fs.FileExists(path));
	REQUIRE_THROWS(BaseSegmentWriter(fs, manager, root, {1, 2, 3, 1, 7}, Columns()));
	REQUIRE(fs.FileExists(path));
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Base replacement files retain row_group coordinates for a nonzero column range", "[rocks_base]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-offset-range");
	fs.CreateDirectory(root);
	DataChunk input;
	FillChunk(input, BufferAllocator::Get(*db.instance));
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 7, 100}, Columns());
	writer.Append(input);
	auto prepared = writer.Finish();
	BaseSegmentReader reader(fs, manager, root, prepared.Reference(), {7, 3, 100}, {{1, LogicalType::BIGINT}});
	DataChunk output;
	reader.ReadRange(100, 3, output);
	REQUIRE(output.GetValue(0, 0).GetValue<int64_t>() == -1);
	REQUIRE(output.GetValue(0, 1).IsNull());
	REQUIRE(output.GetValue(0, 2).GetValue<int64_t>() == 42);
	reader.ReadRange(103, 0, output);
	REQUIRE(output.size() == 0);
	REQUIRE_THROWS(reader.ReadRange(99, 1, output));
	REQUIRE_THROWS(BaseSegmentReader(fs, manager, root, prepared.Reference(), {7, 3, 99}, Columns()));
	REQUIRE_THROWS(BaseSegmentReader(fs, manager, root, prepared.Reference(), {8, 3, 100}, Columns()));
}

TEST_CASE("Base files accept dictionary constant sliced and empty chunks while retained strings remain charged",
          "[rocks_base][rocks_chunk]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = BufferAllocator::Get(*db.instance);
	const auto root = TestCreatePath("base-native-\xE4\xB8\xAD\xE6\x96\x87");
	fs.CreateDirectory(root);
	const auto baseline = manager.GetUsedMemory();
	DataChunk output;
	const string long_text(128000, 's');
	idx_t observed_peak = baseline;
	{
		BaseFileOptions options;
		options.page_rows = 2;
		BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 7}, Columns(), options);
		DataChunk source;
		FillChunk(source, allocator);
		DataChunk dictionary;
		dictionary.InitializeEmpty(source.GetTypes());
		SelectionVector selection(3);
		selection.set_index(0, 2);
		selection.set_index(1, 0);
		selection.set_index(2, 1);
		dictionary.Slice(source, selection, 3);
		const auto vector_type = dictionary.data[0].GetVectorType();
		writer.Append(dictionary);
		observed_peak = MaxValue(observed_peak, manager.GetUsedMemory());
		REQUIRE(dictionary.data[0].GetVectorType() == vector_type);
		DataChunk empty;
		empty.Initialize(allocator, source.GetTypes());
		writer.Append(empty);
		DataChunk sliced;
		sliced.InitializeEmpty(source.GetTypes());
		sliced.Slice(source, 1, 3);
		writer.Append(sliced);
		DataChunk constants;
		constants.InitializeEmpty(source.GetTypes());
		constants.data[0].Reference(Value::BIGINT(7), count_t(3));
		constants.data[1].Reference(Value::DOUBLE(0.5), count_t(3));
		constants.data[2].Reference(Value::BOOLEAN(true), count_t(3));
		constants.data[3].Reference(Value(long_text), count_t(3));
		writer.Append(constants);
		observed_peak = MaxValue(observed_peak, manager.GetUsedMemory());
		dictionary.Destroy();
		sliced.Destroy();
		source.Destroy();
		constants.Destroy();
		auto prepared = writer.Finish();
		BaseSegmentReader reader(fs, manager, root, prepared.Reference(), {7, 8}, Columns(), options);
		reader.ReadRange(0, 8, output);
		observed_peak = MaxValue(observed_peak, manager.GetUsedMemory());
		REQUIRE(output.GetValue(0, 0).GetValue<int64_t>() == 42);
		REQUIRE(output.GetValue(0, 1).GetValue<int64_t>() == -1);
		REQUIRE(output.GetValue(0, 2).IsNull());
		REQUIRE(output.GetValue(0, 3).IsNull());
		REQUIRE(output.GetValue(0, 4).GetValue<int64_t>() == 42);
		REQUIRE(reader.Metrics().payload_bytes < 4096);
	}
	for (idx_t row = 5; row < 8; ++row) {
		REQUIRE(output.GetValue(0, row).GetValue<int64_t>() == 7);
		REQUIRE(output.GetValue(3, row).GetValue<string>() == long_text);
	}
	const auto retained = manager.GetUsedMemory();
	REQUIRE(retained >= baseline + 3 * long_text.size());
	output.Destroy();
	const auto released = manager.GetUsedMemory();
	REQUIRE(released == baseline);
	string report = "baseline_bytes,observed_pool_peak_bytes,retained_output_bytes,after_release_bytes\n" +
	                std::to_string(baseline) + "," + std::to_string(observed_peak) + "," + std::to_string(retained) +
	                "," + std::to_string(released) + "\n";
	auto file = fs.OpenFile(TestCreatePath("base-resource.csv"), FileFlags::FILE_FLAGS_WRITE |
	                                                                 FileFlags::FILE_FLAGS_FILE_CREATE |
	                                                                 FileFlags::FILE_FLAGS_EXCLUSIVE_CREATE);
	fs.Write(*file, report.data(), report.size(), 0);
}

TEST_CASE("Base authenticated metadata rejects overflowing lengths counts flags and ranges before allocation",
          "[rocks_base]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-metadata-bounds");
	fs.CreateDirectory(root);
	DataChunk input;
	FillChunk(input, BufferAllocator::Get(*db.instance));
	for (idx_t variant = 0; variant < 8; ++variant) {
		CAPTURE(variant);
		BaseSegmentWriter writer(fs, manager, root, {1, 2, variant + 1, 1, 7}, Columns());
		writer.Append(input);
		auto prepared = writer.Finish();
		auto reference = prepared.Reference();
		{
			auto file = fs.OpenFile(fs.JoinPath(root, reference.relative_locator),
			                        FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_WRITE);
			const auto root_offset = ReadLE(fs, *file, reference.file_size - 32, 8);
			const auto root_length = ReadLE(fs, *file, reference.file_size - 24, 8);
			const auto directory = ReadLE(fs, *file, root_offset + 16 + 24, 8);
			const auto directory_length = ReadLE(fs, *file, root_offset + 16 + 32, 8);
			if (variant == 0) {
				WriteLE(fs, *file, reference.file_size - 24, UINT64_MAX, 8);
			} else if (variant == 1) {
				WriteLE(fs, *file, root_offset + 12, UINT32_MAX, 4);
			} else if (variant == 2) {
				WriteLE(fs, *file, root_offset + 16 + 24, UINT64_MAX, 8);
			} else if (variant == 3) {
				WriteLE(fs, *file, root_offset + 16 + 32, UINT64_MAX, 8);
			} else {
				if (variant == 4) {
					WriteLE(fs, *file, directory + 16 + 32, UINT64_MAX, 8);
				} else if (variant == 5) {
					WriteLE(fs, *file, directory + 16 + 16, UINT64_MAX, 8);
				} else if (variant == 6) {
					WriteLE(fs, *file, directory + 16 + 44, 2, 1);
				} else {
					WriteLE(fs, *file, directory + 16 + 45, UINT32_MAX, 4);
				}
				auto hash = RangeHash(fs, *file, directory, directory_length);
				fs.Write(*file, hash.data(), hash.size(), root_offset + 16 + 48);
			}
			reference.footer_sha256 = RangeHash(fs, *file, root_offset, root_length);
			file->Sync();
		}
		const auto baseline = manager.GetUsedMemory();
		REQUIRE_THROWS(BaseSegmentReader(fs, manager, root, reference, {7, 3}, Columns()));
		REQUIRE(manager.GetUsedMemory() == baseline);
	}
}

TEST_CASE("Base writer budget failures invalidate the private file and never leave a prepared partial result",
          "[rocks_base]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-budget-failure");
	fs.CreateDirectory(root);
	DataChunk input;
	FillChunk(input, BufferAllocator::Get(*db.instance));
	const auto baseline = manager.GetUsedMemory();
	for (idx_t variant = 0; variant < 2; ++variant) {
		CAPTURE(variant);
		BaseFileOptions options;
		if (variant == 0) {
			options.max_metadata_bytes = 2048;
		} else {
			options.max_page_bytes = 8;
		}
		{
			BaseSegmentWriter writer(fs, manager, root, {1, 2, variant + 1, 1, 7}, Columns(), options);
			REQUIRE_THROWS(writer.Append(input));
			REQUIRE_THROWS(writer.Finish());
			REQUIRE_THROWS(writer.Append(input));
		}
		REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, BaseObjectLocator(variant + 1))));
		REQUIRE(manager.GetUsedMemory() == baseline);
	}
}

TEST_CASE("One wide new RG fits the unchanged Base directory budget", "[rocks_rg_geometry_directory]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("rg-geometry-directory");
	fs.CreateDirectory(root);
	vector<BaseColumnSpec> columns;
	vector<LogicalType> types;
	for (uint32_t column = 0; column < 64; ++column) {
		columns.push_back({column + 1, LogicalType::BIGINT});
		types.push_back(LogicalType::BIGINT);
	}
	DataChunk rows;
	rows.Initialize(manager.GetBufferAllocator(), types, 1024);
	for (idx_t column = 0; column < rows.ColumnCount(); ++column) {
		auto values = FlatVector::Writer<int64_t>(rows.data[column], 1024);
		for (idx_t i = 0; i < 1024; ++i) {
			values.WriteValue(int64_t(column * 1000000 + i));
		}
	}
	rows.SetChildCardinality(1024);
	BaseFileOptions options;
	options.compress_pages = false;
	BaseSegmentWriter writer(fs, manager, root, {1, 1, 1, 1, 1}, columns, options);
	idx_t appended = 0;
	while (appended < 524288 && uint64_t(appended / 1024) * 64 * (1024 * 8 + 64) < 128ULL << 20) {
		CAPTURE(appended);
		writer.Append(rows);
		appended += rows.size();
	}
	REQUIRE(appended > 250000);
	auto prepared = writer.Finish();
	BaseSegmentReader reader(fs, manager, root, prepared.Reference(), {1, appended, 0}, columns, options);
	DataChunk result;
	reader.ReadRange(appended - 1, 1, result);
	REQUIRE(result.GetValue(63, 0).GetValue<int64_t>() == 63001023);
	const auto used = manager.GetUsedMemory();
	auto small = options;
	small.max_metadata_bytes = 256ULL << 10;
	REQUIRE_THROWS(BaseSegmentReader(fs, manager, root, prepared.Reference(), {1, appended, 0}, columns, small));
	REQUIRE(manager.GetUsedMemory() == used);
	BaseSegmentReader projected(fs, manager, root, prepared.Reference(), {1, appended, 0}, {columns.back()}, small);
	projected.ReadRange(1024, 1, result);
	REQUIRE(result.GetValue(0, 0).GetValue<int64_t>() == 63000000);
}

TEST_CASE("Shared Base layouts keep read limits metrics and decoded pages caller local", "[rocks_base_layout_state]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-layout-reader-state");
	fs.CreateDirectory(root);
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	{
		auto values = FlatVector::Writer<int64_t>(input.data[0], 3);
		values.WriteValue(11);
		values.WriteNull();
		values.WriteValue(33);
	}
	const vector<BaseColumnSpec> columns {{1, LogicalType::BIGINT}};
	BaseSegmentWriter writer(fs, manager, root, {1, 1, 1, 1, 1}, columns);
	writer.Append(input);
	auto prepared = writer.Finish();
	BaseFileOptions options;
	options.max_read_rows = 1;
	BaseSegmentReader source(fs, manager, root, prepared.Reference(), {1, 3}, columns, options);
	auto layout = source.Layout();
	BaseSegmentReader small(layout, 1), large(layout, 3);
	REQUIRE_THROWS(BaseSegmentReader(layout, 0));
	REQUIRE_THROWS(BaseSegmentReader(layout, idx_t(UINT32_MAX) + 1));
	DataChunk data;
	REQUIRE_THROWS(small.ReadRange(0, 3, data));
	small.ReadRange(0, 1, data);
	REQUIRE(data.GetValue(0, 0).GetValue<int64_t>() == 11);
	large.ReadRange(0, 3, data);
	REQUIRE(data.GetValue(0, 0).GetValue<int64_t>() == 11);
	REQUIRE(data.GetValue(0, 1).IsNull());
	REQUIRE(data.GetValue(0, 2).GetValue<int64_t>() == 33);
	REQUIRE(source.Metrics().pages_decoded == 0);
	REQUIRE(small.Metrics().rows_returned == 1);
	REQUIRE(large.Metrics().rows_returned == 3);
	REQUIRE(small.Metrics().pages_decoded == 1);
	REQUIRE(large.Metrics().pages_decoded == 1);
	REQUIRE(small.Metrics().metadata_bytes == 0);
	REQUIRE(large.Metrics().metadata_bytes == 0);
}

TEST_CASE("Owned hash buffers preserve bytes across offsets backends and concurrent calls", "[rocks_hash_buffer]") {
	DuckDB db(nullptr);
	auto portable = db.instance->GetMbedTLSUtil(true);
	auto selected = db.instance->GetHashUtil(CryptoHashFunction::SHA256);
	for (idx_t size : {0, 1, 55, 56, 63, 64, 65, 127, 128, 129, 4095, 4096, 4097, 16384, 65536}) {
		vector<uint8_t> input(size + 8);
		for (idx_t index = 0; index < input.size(); ++index) {
			input[index] = uint8_t(index * 131 + 17);
		}
		const auto original = input;
		for (idx_t offset = 0; offset < 8; ++offset) {
			std::array<uint8_t, 32> expected, actual;
			portable->Hash(CryptoHashFunction::SHA256, input.data() + offset, size, expected.data());
			for (const auto &provider : {portable, selected}) {
				provider->HashBuffer(CryptoHashFunction::SHA256, input.data() + offset, size, actual.data());
				REQUIRE(actual == expected);
				REQUIRE(input == original);
			}
		}
	}
	for (auto function : {CryptoHashFunction::MD5, CryptoHashFunction::SHA1}) {
		std::array<uint8_t, 32> expected {}, actual {};
		string text = "fallback hash buffer";
		portable->Hash(function, const_data_ptr_cast(text.data()), text.size(), expected.data());
		portable->HashBuffer(function, data_ptr_cast(text.data()), text.size(), actual.data());
		REQUIRE(actual == expected);
		REQUIRE(text == "fallback hash buffer");
	}
	std::array<std::exception_ptr, 4> errors;
	vector<std::thread> workers;
	for (idx_t thread = 0; thread < errors.size(); ++thread) {
		workers.emplace_back([&, thread] {
			try {
				vector<uint8_t> input(4097, uint8_t(thread));
				const auto original = input;
				std::array<uint8_t, 32> expected, actual;
				portable->Hash(CryptoHashFunction::SHA256, input.data(), input.size(), expected.data());
				for (idx_t pass = 0; pass < 32; ++pass) {
					selected->HashBuffer(CryptoHashFunction::SHA256, input.data(), input.size(), actual.data());
					if (actual != expected || input != original) {
						throw InvalidInputException("Concurrent hash buffer result or input changed");
					}
				}
			} catch (...) {
				errors[thread] = std::current_exception();
			}
		});
	}
	for (auto &worker : workers) {
		worker.join();
	}
	for (auto error : errors) {
		REQUIRE_FALSE(error);
	}
}

TEST_CASE("Base authentication uses configured native SHA256 without changing files or failure boundaries",
          "[rocks_base][rocks_base_crypto]") {
	auto provider = make_shared_ptr<ObservedSHA256Provider>();
	DBConfig config;
	DuckDB db(nullptr, &config);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &settings = DBConfig::GetConfig(*db.instance);
	settings.encryption_util = provider;
	REQUIRE(settings.encryption_util.get() == provider.get());
	const auto root = TestCreatePath("base-native-sha256");
	fs.CreateDirectory(root);
	const auto legacy_root = fs.JoinPath(root, "legacy"), configured_root = fs.JoinPath(root, "configured");
	fs.CreateDirectory(legacy_root);
	fs.CreateDirectory(configured_root);
	DataChunk input;
	FillChunk(input, manager.GetBufferAllocator());
	BaseFileOptions options;
	auto write = [&](const string &directory) {
		BaseSegmentWriter writer(fs, manager, directory, {1, 2, 9801, 1, 7}, Columns(), options);
		writer.Append(input);
		return writer.Finish();
	};
	auto bytes = [&](const string &directory, const BaseFileRef &reference) {
		auto file = fs.OpenFile(fs.JoinPath(directory, reference.relative_locator), FileFlags::FILE_FLAGS_READ);
		string result(reference.file_size, '\0');
		fs.Read(*file, result.data(), result.size(), 0);
		return result;
	};
	auto check = [&](DataChunk &output) {
		REQUIRE(output.size() == input.size());
		REQUIRE(output.ColumnCount() == input.ColumnCount());
		for (idx_t column = 0; column < input.ColumnCount(); ++column) {
			for (idx_t row = 0; row < input.size(); ++row) {
				REQUIRE(Value::NotDistinctFrom(output.GetValue(column, row), input.GetValue(column, row)));
			}
		}
	};
	auto legacy = write(legacy_root);
	REQUIRE(provider->calls.load() == 0);
	provider->supported = true;
	const auto before_write = provider->buffer_calls.load();
	auto configured = write(configured_root);
	REQUIRE(provider->buffer_calls.load() - before_write == Columns().size() + 1);
	REQUIRE(provider->calls.load() > 0);
	REQUIRE(bytes(legacy_root, legacy.Reference()) == bytes(configured_root, configured.Reference()));
	REQUIRE(legacy.Reference().footer_sha256 == configured.Reference().footer_sha256);
	DataChunk output;
	const auto before_metadata = provider->buffer_calls.load();
	BaseSegmentReader reader(fs, manager, legacy_root, legacy.Reference(), {7, 3}, Columns(), options);
	REQUIRE(provider->buffer_calls.load() - before_metadata == Columns().size() + 1);
	const auto before_payload = provider->calls.load();
	const auto before_buffers = provider->buffer_calls.load();
	ScanReadMetrics work;
	reader.ReadRange(0, 3, output, &work);
	check(output);
	REQUIRE(provider->calls.load() - before_payload == work.base_gets);
	REQUIRE(work.base_gets > 0);
	REQUIRE(provider->buffer_calls.load() - before_buffers == work.base_gets);
	provider->supported = false;
	const auto before_fallback = provider->calls.load();
	BaseSegmentReader fallback(fs, manager, configured_root, configured.Reference(), {7, 3}, Columns(), options);
	fallback.ReadRange(0, 3, output);
	check(output);
	REQUIRE(provider->calls.load() == before_fallback);
	provider->supported = true;
	settings.SetOptionByName("debug_force_mbedtls_unsafe", Value::BOOLEAN(true));
	const auto before_forced = provider->calls.load();
	BaseSegmentReader forced(fs, manager, configured_root, configured.Reference(), {7, 3}, Columns(), options);
	forced.ReadRange(0, 3, output);
	check(output);
	REQUIRE(provider->calls.load() == before_forced);
	settings.SetOptionByName("debug_force_mbedtls_unsafe", Value::BOOLEAN(false));
	provider->fail = true;
	REQUIRE_THROWS(reader.ReadRange(0, 3, output));
	check(output);
	REQUIRE_THROWS(BaseSegmentReader(reader.Metadata(), {7, 3}, Columns()));
	REQUIRE_THROWS(BaseSegmentReader(fs, manager, configured_root, configured.Reference(), {7, 3}, Columns(), options));
	const auto image = bytes(configured_root, configured.Reference());
	REQUIRE_THROWS(ValidateUnpublishedBaseFile(fs, manager, configured_root, configured.Reference(),
	                                           std::string_view(image).substr(0, 64), options));
	{
		BaseSegmentWriter failed(fs, manager, configured_root, {1, 2, 9802, 1, 7}, Columns(), options);
		REQUIRE_THROWS(failed.Append(input));
		REQUIRE_THROWS(failed.Finish());
	}
	REQUIRE_FALSE(fs.FileExists(fs.JoinPath(configured_root, BaseObjectLocator(9802))));
	REQUIRE(bytes(configured_root, configured.Reference()) == image);
}

TEST_CASE("Hash utilities select configured and forced capabilities with independent caller states",
          "[rocks_hash_util]") {
	DuckDB db(nullptr);
	auto provider = make_shared_ptr<ObservedSHA256Provider>();
	auto &config = DBConfig::GetConfig(*db.instance);
	config.encryption_util = provider;
	provider->supported = true;
	REQUIRE(db.instance->GetHashUtil(CryptoHashFunction::SHA256).get() == provider.get());
	config.SetOptionByName("debug_force_mbedtls_unsafe", Value::BOOLEAN(true));
	REQUIRE(db.instance->GetHashUtil(CryptoHashFunction::SHA256).get() != provider.get());
	config.SetOptionByName("debug_force_mbedtls_unsafe", Value::BOOLEAN(false));
	provider->supported = false;
	REQUIRE(db.instance->GetHashUtil(CryptoHashFunction::SHA256).get() != provider.get());
	config.encryption_util.reset();
	auto selected = db.instance->GetHashUtil(CryptoHashFunction::SHA256);
	auto portable = db.instance->GetMbedTLSUtil(true);
	for (idx_t size : {0, 1, 55, 56, 63, 64, 65, 127, 128, 129, 4095, 4096, 4097, 16384, 65536, 1048576}) {
		vector<uint8_t> input(size + 8);
		for (idx_t index = 0; index < input.size(); ++index) {
			input[index] = uint8_t(index * 131 + 17);
		}
		const auto original = input;
		for (idx_t offset = 0; offset < 8; ++offset) {
			std::array<uint8_t, 32> expected, actual;
			portable->Hash(CryptoHashFunction::SHA256, input.data() + offset, size, expected.data());
			selected->Hash(CryptoHashFunction::SHA256, input.data() + offset, size, actual.data());
			REQUIRE(actual == expected);
			auto state = selected->CreateHashState(CryptoHashFunction::SHA256);
			state->Hash(input.data() + offset, size, actual.data());
			REQUIRE(actual == expected);
			state->Hash(input.data() + offset, size, actual.data());
			REQUIRE(actual == expected);
			REQUIRE(input == original);
		}
	}
	std::atomic<bool> correct {true};
	vector<std::thread> workers;
	for (idx_t worker = 0; worker < 4; ++worker) {
		workers.emplace_back([&, worker] {
			try {
				vector<uint8_t> input(65536, uint8_t(worker));
				std::array<uint8_t, 32> expected, actual;
				portable->Hash(CryptoHashFunction::SHA256, input.data(), input.size(), expected.data());
				auto state = selected->CreateHashState(CryptoHashFunction::SHA256);
				for (idx_t call = 0; call < 64; ++call) {
					selected->Hash(CryptoHashFunction::SHA256, input.data(), input.size(), actual.data());
					if (actual != expected) {
						correct = false;
					}
					state->Hash(input.data(), input.size(), actual.data());
					if (actual != expected) {
						correct = false;
					}
				}
			} catch (...) {
				correct = false;
			}
		});
	}
	for (auto &worker : workers) {
		worker.join();
	}
	REQUIRE(correct.load());
	Connection connection(db);
	REQUIRE_NO_FAIL(connection.Query("SET autoinstall_known_extensions=false; SET autoload_known_extensions=false"));
	auto result = connection.Query("SELECT sha256('abc')");
	REQUIRE(CHECK_COLUMN(result, 0, {Value("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")}));
	REQUIRE_NO_FAIL(connection.Query("SET debug_force_mbedtls_unsafe=true"));
	result = connection.Query("SELECT sha256('abc')");
	REQUIRE(CHECK_COLUMN(result, 0, {Value("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")}));
}

TEST_CASE("Private Base ranges avoid a second payload copy while preserving output ownership",
          "[rocks_base_page_output]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-page-owned-output");
	fs.CreateDirectory(root);
	BaseFileOptions options;
	bool multiple_pages = false;
	SECTION("one physical page per column") {
	}
	SECTION("many physical pages with unaligned NULL bitmap offsets") {
		multiple_pages = true;
	}
	options.page_rows = multiple_pages ? 65 : 4096;
	options.max_read_rows = 4096;
	const vector<BaseColumnSpec> columns {{1, LogicalType::BIGINT}, {2, LogicalType::VARCHAR}};
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR}, 4096);
	{
		auto numbers = FlatVector::Writer<int64_t>(input.data[0], 4096);
		auto strings = FlatVector::Writer<string_t>(input.data[1], 4096);
		for (idx_t row = 0; row < 4096; ++row) {
			if (row % 17 == 0) {
				numbers.WriteNull();
				strings.WriteNull();
			} else {
				numbers.WriteValue(int64_t(row));
				strings.WriteValue(string_t(string(80, char('a' + row % 20))));
			}
		}
	}
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 9901, 1, 7}, columns, options);
	writer.Append(input);
	auto file = writer.Finish();
	DataChunk retained;
	{
		BaseSegmentReader reader(fs, manager, root, file.Reference(), {7, 4096}, columns, options);
		ScanReadMetrics work;
		reader.ReadRange(0, 4096, retained, &work);
		REQUIRE(retained.GetCapacity() >= 4096);
		for (idx_t row = 0; row < 4096; ++row) {
			for (idx_t column = 0; column < 2; ++column) {
				REQUIRE(Value::NotDistinctFrom(retained.GetValue(column, row), input.GetValue(column, row)));
			}
		}
		DataChunk subsequent;
		ScanReadMetrics partial;
		reader.ReadRange(3, 133, subsequent, &partial);
		REQUIRE(subsequent.size() == 133);
		for (idx_t row = 0; row < subsequent.size(); ++row) {
			for (idx_t col = 0; col < 2; ++col) {
				REQUIRE(Value::NotDistinctFrom(subsequent.GetValue(col, row), input.GetValue(col, row + 3)));
			}
		}
		REQUIRE(partial.base_page_cells_copied == 0);
		REQUIRE(partial.base_page_cells_decoded_direct == 266);
		REQUIRE(partial.base_page_cells_reused == 0);
		REQUIRE(retained.GetValue(0, 1).GetValue<int64_t>() == 1);
		REQUIRE(work.base_page_cells_copied == 0);
		REQUIRE(work.base_page_cells_reused == (multiple_pages ? 0 : 8192));
		REQUIRE(work.base_page_cells_decoded_direct == (multiple_pages ? 8192 : 0));
	}
	input.Reset();
	REQUIRE(retained.GetValue(1, 1).GetValue<string>() == string(80, 'b'));
	retained.Reset();
	REQUIRE(retained.GetCapacity() >= 4096);
}

TEST_CASE("Base page transfer keeps shared decoded pages independent from mutable caller output",
          "[rocks_base_page_output_cache]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-page-output-cache");
	fs.CreateDirectory(root);
	DataChunk input;
	FillChunk(input, manager.GetBufferAllocator());
	BaseFileOptions options;
	options.page_rows = 2;
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 9902, 1, 7}, Columns(), options);
	writer.Append(input);
	auto file = writer.Finish();
	BaseSegmentReader reader(fs, manager, root, file.Reference(), {7, 3}, Columns(), options);
	reader.RetainDecodedPages(std::make_shared<int>(1));
	DataChunk first, second;
	ScanReadMetrics work;
	reader.ReadRange(0, 2, first, &work);
	const auto original = first.GetValue(0, 0);
	first.SetValue(0, 0, Value::BIGINT(999));
	reader.ReadRange(0, 2, second, &work);
	REQUIRE(Value::NotDistinctFrom(second.GetValue(0, 0), original));
	REQUIRE(work.base_page_cells_reused == 0);
	REQUIRE(work.base_page_cells_copied == 2 * 2 * input.ColumnCount());

	const std::array<uint32_t, 3> rows {1, 0, 0};
	ScanReadMetrics selected;
	reader.ReadSelected(rows, first, &selected);
	REQUIRE(first.GetValue(0, 0).IsNull());
	REQUIRE(Value::NotDistinctFrom(first.GetValue(0, 1), original));
	first.SetValue(0, 1, Value::BIGINT(999));
	reader.ReadSelected(rows, second, &selected);
	REQUIRE(Value::NotDistinctFrom(second.GetValue(0, 1), original));
	REQUIRE(Value::NotDistinctFrom(second.GetValue(0, 2), original));
	REQUIRE(selected.base_pages_decoded == 0);
	REQUIRE(selected.base_page_cells_decoded_direct == 0);
	REQUIRE(selected.base_page_cells_copied == 2 * rows.size() * input.ColumnCount());

	BaseSegmentReader direct(fs, manager, root, file.Reference(), {7, 3}, Columns(), options);
	ScanReadMetrics private_work;
	const std::array<uint32_t, 4> probes {2, 1, 0, 2};
	direct.ReadSelected(probes, second, &private_work);
	for (idx_t row = 0; row < probes.size(); ++row) {
		for (idx_t col = 0; col < input.ColumnCount(); ++col) {
			REQUIRE(Value::NotDistinctFrom(second.GetValue(col, row), input.GetValue(col, probes[row])));
		}
	}
	REQUIRE(private_work.base_page_cells_decoded_direct == 3 * probes.size());
	REQUIRE(private_work.base_page_cells_copied == probes.size());
}
