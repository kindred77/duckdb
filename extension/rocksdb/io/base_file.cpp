#include "duckdb/rocksdb/base_file.hpp"
#include "duckdb/rocksdb/base_codec.hpp"
#include "mbedtls_wrapper.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <tuple>

namespace duckdb {
namespace rocks_storage {
namespace {
using Hash = std::array<uint8_t, 32>;

idx_t Add(idx_t left, idx_t right, idx_t limit = std::numeric_limits<idx_t>::max()) {
	if (left > limit || right > limit - left) {
		throw InvalidInputException("Base file size, range or counter overflow");
	}
	return left + right;
}

void Require(bool condition, const char *message) {
	if (!condition) {
		throw InvalidInputException(message);
	}
}

Hash Digest(std::string_view bytes) {
	Hash result;
	duckdb_mbedtls::MbedTlsWrapper::ComputeSha256Hash(bytes.data(), bytes.size(),
	                                                  reinterpret_cast<char *>(result.data()));
	return result;
}

void UInt(string &data, uint64_t value, idx_t width) {
	for (idx_t i = 0; i < width; ++i) {
		data.push_back(char(value >> (i * 8)));
	}
}

void PutHash(string &data, const Hash &value) {
	data.append(reinterpret_cast<const char *>(value.data()), value.size());
}

class Cursor {
public:
	explicit Cursor(std::string_view data) : data(data) {
	}
	std::string_view Take(idx_t count) {
		Require(count <= data.size() - position, "Truncated Base metadata");
		auto result = data.substr(position, count);
		position += count;
		return result;
	}
	uint64_t UInt(idx_t width) {
		auto bytes = Take(width);
		uint64_t result = 0;
		for (idx_t i = 0; i < width; ++i) {
			result |= uint64_t(uint8_t(bytes[i])) << (i * 8);
		}
		return result;
	}
	Hash ReadHash() {
		Hash result;
		auto bytes = Take(result.size());
		memcpy(result.data(), bytes.data(), result.size());
		return result;
	}
	void Header(std::string_view magic) {
		Require(Take(8) == magic && UInt(2) == 1 && UInt(2) == 0, "Unknown Base metadata format or flags");
	}
	void End() const {
		Require(position == data.size(), "Trailing bytes in Base metadata");
	}

private:
	std::string_view data;
	idx_t position = 0;
};

BaseFileOptions CheckOptions(BaseFileOptions options) {
	Require(options.page_rows > 0 && options.page_rows <= UINT32_MAX && options.max_read_rows > 0 &&
	            options.max_read_rows <= UINT32_MAX,
	        "Invalid Base row budget");
	Require(options.max_page_bytes > 0 && options.max_page_bytes <= idx_t(INT32_MAX) &&
	            options.max_metadata_bytes >= 112 && options.max_metadata_bytes <= idx_t(INT32_MAX),
	        "Invalid Base byte budget");
	return options;
}

void CheckColumns(const vector<BaseColumnSpec> &columns) {
	Require(!columns.empty(), "Base projection/schema must contain at least one column");
	vector<uint32_t> ids;
	for (const auto &column : columns) {
		StoragePhysicalType(column.type);
		Require(column.column_id != UINT32_MAX && (column.column_id != 0 || column.type == LogicalType::VARCHAR),
		        "Invalid Base column identity/type");
		ids.push_back(column.column_id);
	}
	std::sort(ids.begin(), ids.end());
	Require(std::adjacent_find(ids.begin(), ids.end()) == ids.end(), "Duplicate Base column identity");
}

class MetadataBudget {
public:
	MetadataBudget(BufferManager &manager, idx_t bytes) : manager(manager), bytes(bytes) {
		manager.ReserveMemory(bytes);
	}
	~MetadataBudget() {
		manager.FreeReservedMemory(bytes);
	}
	void Take(idx_t amount) {
		used = Add(used, amount, bytes);
	}
	MetadataBudget(const MetadataBudget &) = delete;
	MetadataBudget &operator=(const MetadataBudget &) = delete;

private:
	BufferManager &manager;
	idx_t bytes;
	idx_t used = 0;
};

struct Page {
	idx_t first_row;
	uint32_t row_count;
	uint16_t encoding;
	uint8_t compression;
	idx_t offset;
	idx_t stored_length;
	idx_t decoded_length;
	uint32_t null_count;
	Hash digest;
};

struct ColumnDirectory {
	uint64_t rowgroup;
	uint32_t column_id;
	uint8_t physical_type;
	idx_t offset = 0;
	idx_t length = 0;
	Hash digest {};
	vector<Page> pages;
};

string SerializeDirectory(const ColumnDirectory &column) {
	string result("YHBCOL01", 8);
	UInt(result, 1, 2);
	UInt(result, 0, 2);
	UInt(result, column.pages.size(), 4);
	for (const auto &page : column.pages) {
		UInt(result, page.first_row, 8);
		UInt(result, page.row_count, 4);
		UInt(result, page.encoding, 2);
		UInt(result, page.compression, 1);
		UInt(result, 0, 1);
		UInt(result, page.offset, 8);
		UInt(result, page.stored_length, 8);
		UInt(result, page.decoded_length, 8);
		UInt(result, page.null_count, 4);
		UInt(result, 0, 1);
		UInt(result, 0, 4);
		PutHash(result, page.digest);
	}
	return result;
}

void Range(idx_t offset, idx_t length, idx_t upper) {
	Require(offset >= 64 && offset <= upper && length <= upper - offset, "Invalid Base file range");
}
} // namespace

struct PreparedBaseFile::State {
	State(FileSystem &fs, string path, BaseFileRef reference)
	    : fs(fs), path(std::move(path)), reference(std::move(reference)) {
	}
	~State() {
		file.reset();
		if (owned && !retained) {
			try {
				fs.TryRemoveFile(path);
			} catch (...) {
				// A cleanup error leaves an unreferenced orphan; it cannot delete a committed file.
			}
		}
	}
	FileSystem &fs;
	string path;
	BaseFileRef reference;
	unique_ptr<FileHandle> file;
	bool owned = false;
	bool retained = false;
};

PreparedBaseFile::PreparedBaseFile(unique_ptr<State> state) : state(std::move(state)) {
}
PreparedBaseFile::PreparedBaseFile(PreparedBaseFile &&) noexcept = default;
PreparedBaseFile &PreparedBaseFile::operator=(PreparedBaseFile &&) noexcept = default;
PreparedBaseFile::~PreparedBaseFile() = default;
const BaseFileRef &PreparedBaseFile::Reference() const {
	Require(bool(state), "Moved-from prepared Base file");
	return state->reference;
}
void PreparedBaseFile::Retain() noexcept {
	if (state) {
		state->retained = true;
	}
}

struct BaseSegmentWriter::State {
	State(FileSystem &fs, BufferManager &manager, string root, BaseFileLayout layout, vector<BaseColumnSpec> columns,
	      BaseFileOptions options)
	    : fs(fs), allocator(manager.GetBufferAllocator()), root(std::move(root)), layout(layout),
	      columns(std::move(columns)), options(CheckOptions(options)),
	      budget(manager, this->options.max_metadata_bytes) {
		Require(this->columns.size() <= this->options.max_metadata_bytes / 256,
		        "Base schema exceeds its metadata budget");
		CheckColumns(this->columns);
		budget.Take(Add(1024, this->columns.size() * 256));
		EncodeRowLocation({1, layout.rowset_id, layout.layout_epoch, 0});
		Add(layout.first_row, 0, UINT64_MAX - 1);
		BaseFileRef reference {layout.catalog_id, layout.table_id, layout.object_id, layout.schema_version};
		reference.file_size = 112;
		reference.relative_locator = BaseObjectLocator(layout.object_id);
		EncodeBaseFileRef(reference);
		Require(fs.DirectoryExists(this->root), "Base catalog root must already exist");
		base_directory = fs.JoinPath(this->root, "base");
		created_directory = fs.CreateDirectoryExtended(base_directory, {});
		owner = make_uniq<PreparedBaseFile::State>(fs, fs.JoinPath(this->root, reference.relative_locator), reference);
		owner->file = fs.OpenFile(owner->path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE |
		                                           FileFlags::FILE_FLAGS_EXCLUSIVE_CREATE);
		owner->owned = true;
		Require(owner->file->file_system.IsLocalFileSystem(), "Base durability currently requires a local filesystem");
		string header("YHBASE01", 8);
		UInt(header, 1, 2);
		UInt(header, 0, 2);
		UInt(header, 64, 4);
		for (auto id : {layout.catalog_id, layout.table_id, layout.object_id, layout.schema_version}) {
			UInt(header, id, 8);
		}
		header.append(16, '\0');
		Write(header);
	}

	void Write(void *bytes, idx_t length) {
		const auto next = Add(position, length, idx_t(INT64_MAX));
		fs.Write(*owner->file, bytes, length, position);
		position = next;
	}
	void Write(string &bytes) {
		Write(bytes.data(), bytes.size());
	}

	FileSystem &fs;
	Allocator &allocator;
	string root;
	string base_directory;
	BaseFileLayout layout;
	vector<BaseColumnSpec> columns;
	BaseFileOptions options;
	MetadataBudget budget;
	unique_ptr<PreparedBaseFile::State> owner;
	vector<ColumnDirectory> directories;
	idx_t position = 0;
	idx_t row_count = 0;
	uint64_t rowgroup = 0;
	bool created_directory = false;
	bool failed = false;
};

BaseSegmentWriter::BaseSegmentWriter(FileSystem &fs, BufferManager &manager, string root, BaseFileLayout layout,
                                     vector<BaseColumnSpec> columns, BaseFileOptions options)
    : state(make_uniq<State>(fs, manager, std::move(root), layout, std::move(columns), options)) {
}
BaseSegmentWriter::~BaseSegmentWriter() = default;

void BaseSegmentWriter::Append(const DataChunk &input) {
	Require(state && !state->failed, "Base writer is closed or failed");
	auto &s = *state;
	try {
		Require(input.ColumnCount() == s.columns.size(), "Base input column count mismatch");
		for (idx_t i = 0; i < s.columns.size(); ++i) {
			Require(input.data[i].GetType() == s.columns[i].type, "Base input column type mismatch");
		}
		if (input.size() == 0) {
			return;
		}
		const auto next_rows = Add(s.row_count, input.size(), UINT64_MAX - 1);
		Add(s.layout.first_row, next_rows, UINT64_MAX - 1);
		const auto group = NextVersion(s.rowgroup);
		for (idx_t i = 0; i < s.columns.size(); ++i) {
			s.budget.Take(1024);
			ColumnDirectory directory {group, s.columns[i].column_id, StoragePhysicalType(s.columns[i].type)};
			for (idx_t offset = 0; offset < input.size();) {
				s.budget.Take(512);
				const auto count = MinValue<idx_t>(s.options.page_rows, input.size() - offset);
				auto encoded = EncodeColumnPage(input.data[i], offset, count, s.allocator, s.options.max_page_bytes,
				                                s.options.compress_pages);
				auto view = encoded.View();
				directory.pages.push_back({s.layout.first_row + s.row_count + offset, uint32_t(count), encoded.encoding,
				                           encoded.compression, s.position, encoded.byte_count, encoded.decoded_length,
				                           encoded.null_count, Digest(view.bytes)});
				s.Write(encoded.bytes.get(), encoded.byte_count);
				offset += count;
			}
			s.directories.push_back(std::move(directory));
		}
		s.row_count = next_rows;
		s.rowgroup = group;
	} catch (...) {
		s.failed = true;
		throw;
	}
}

PreparedBaseFile BaseSegmentWriter::Finish() {
	Require(state && !state->failed, "Base writer is closed or failed");
	auto &s = *state;
	try {
		std::sort(s.directories.begin(), s.directories.end(), [](const ColumnDirectory &a, const ColumnDirectory &b) {
			return std::tie(a.rowgroup, a.column_id) < std::tie(b.rowgroup, b.column_id);
		});
		for (auto &directory : s.directories) {
			auto bytes = SerializeDirectory(directory);
			directory.offset = s.position;
			directory.length = bytes.size();
			directory.digest = Digest(bytes);
			s.Write(bytes);
		}
		string root("YHBDIR01", 8);
		UInt(root, 1, 2);
		UInt(root, 0, 2);
		UInt(root, s.directories.size(), 4);
		for (const auto &directory : s.directories) {
			UInt(root, s.layout.rowset_id, 8);
			UInt(root, s.layout.layout_epoch, 8);
			UInt(root, directory.rowgroup, 8);
			UInt(root, directory.column_id, 4);
			UInt(root, directory.physical_type, 1);
			UInt(root, 0, 3);
			UInt(root, directory.offset, 8);
			UInt(root, directory.length, 8);
			UInt(root, directory.pages.size(), 4);
			UInt(root, 0, 4);
			PutHash(root, directory.digest);
		}
		const auto root_offset = s.position;
		s.Write(root);
		string trailer;
		UInt(trailer, root_offset, 8);
		UInt(trailer, root.size(), 8);
		UInt(trailer, 1, 2);
		UInt(trailer, 0, 2);
		UInt(trailer, 32, 4);
		trailer.append("YHBFEND1", 8);
		s.Write(trailer);
		s.owner->reference.file_size = s.position;
		s.owner->reference.footer_sha256 = Digest(root);
		EncodeBaseFileRef(s.owner->reference);
		s.fs.FileSync(*s.owner->file);
		s.fs.DirectorySync(s.base_directory);
		if (s.created_directory) {
			s.fs.DirectorySync(s.root);
		}
		s.owner->file.reset();
		auto owner = std::move(s.owner);
		state.reset();
		return PreparedBaseFile(std::move(owner));
	} catch (...) {
		if (state) {
			state->failed = true;
		}
		throw;
	}
}

struct BaseSegmentReader::State {
	State(FileSystem &fs, BufferManager &manager, string root, BaseFileRef reference, BaseReadScope scope,
	      vector<BaseColumnSpec> projection, BaseFileOptions options)
	    : fs(fs), allocator(manager.GetBufferAllocator()), reference(std::move(reference)), scope(scope),
	      projection(std::move(projection)), options(CheckOptions(options)),
	      budget(manager, this->options.max_metadata_bytes) {
		Require(this->projection.size() <= this->options.max_metadata_bytes / 256,
		        "Base projection exceeds its metadata budget");
		CheckColumns(this->projection);
		EncodeBaseFileRef(this->reference);
		EncodeRowLocation({1, scope.rowset_id, scope.layout_epoch, 0});
		const auto row_end = Add(scope.first_row, scope.row_count, UINT64_MAX - 1);
		budget.Take(Add(1024, this->projection.size() * 256));
		file = fs.OpenFile(fs.JoinPath(root, this->reference.relative_locator), FileFlags::FILE_FLAGS_READ);
		const auto file_size = fs.GetFileSize(*file);
		Require(file_size >= 0 && idx_t(file_size) == this->reference.file_size, "Base file length mismatch");
		auto header_bytes = ReadMetadata(0, 64);
		Cursor header(header_bytes);
		header.Header("YHBASE01");
		Require(header.UInt(4) == 64, "Invalid Base header size");
		for (auto id : {this->reference.catalog_id, this->reference.table_id, this->reference.object_id,
		                this->reference.schema_version}) {
			Require(header.UInt(8) == id, "Base file logical identity mismatch");
		}
		Require(header.Take(16) == std::string_view("\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16),
		        "Invalid Base header reserved bytes");
		header.End();
		const auto end = this->reference.file_size - 32;
		auto trailer_bytes = ReadMetadata(end, 32);
		Cursor trailer(trailer_bytes);
		const auto root_offset = trailer.UInt(8);
		const auto root_length = trailer.UInt(8);
		Require(trailer.UInt(2) == 1 && trailer.UInt(2) == 0 && trailer.UInt(4) == 32 && trailer.Take(8) == "YHBFEND1",
		        "Invalid Base trailer format");
		Range(root_offset, root_length, end);
		Require(root_length >= 16 && root_offset + root_length == end, "Invalid Base footer range");
		auto root_bytes = ReadMetadata(root_offset, root_length);
		Require(Digest(root_bytes) == this->reference.footer_sha256, "Base footer checksum mismatch");
		Cursor cursor(root_bytes);
		cursor.Header("YHBDIR01");
		const auto count = cursor.UInt(4);
		Require(count == (root_length - 16) / 88 && (root_length - 16) % 88 == 0, "Invalid Base footer item count");
		Require((count == 0) == (scope.row_count == 0), "Base empty-file manifest mismatch");
		columns.resize(this->projection.size());
		vector<std::pair<idx_t, idx_t>> directory_ranges;
		std::tuple<uint64_t, uint64_t, uint64_t, uint32_t> previous {};
		idx_t payload_end = root_offset;
		for (idx_t i = 0; i < count; ++i) {
			budget.Take(1024);
			const auto rowset = cursor.UInt(8);
			const auto layout = cursor.UInt(8);
			const auto group = cursor.UInt(8);
			const auto column = uint32_t(cursor.UInt(4));
			const auto physical_type = uint8_t(cursor.UInt(1));
			StorageLogicalType(physical_type);
			const auto coordinate = std::make_tuple(rowset, layout, group, column);
			Require(rowset == scope.rowset_id && layout == scope.layout_epoch && group > 0 && group != UINT64_MAX &&
			            column != UINT32_MAX && (column != 0 || physical_type == 4) &&
			            (i == 0 || previous < coordinate) && cursor.UInt(3) == 0,
			        "Invalid Base footer coordinate or ordering");
			previous = coordinate;
			const auto offset = cursor.UInt(8);
			const auto length = cursor.UInt(8);
			const auto pages = cursor.UInt(4);
			Require(cursor.UInt(4) == 0 && pages > 0 && length >= 16 && pages <= (length - 16) / 81,
			        "Invalid Base column directory count");
			auto digest = cursor.ReadHash();
			Range(offset, length, root_offset);
			directory_ranges.emplace_back(offset, offset + length);
			payload_end = MinValue(payload_end, offset);
			for (idx_t col = 0; col < this->projection.size(); ++col) {
				if (column != this->projection[col].column_id) {
					continue;
				}
				Require(StoragePhysicalType(this->projection[col].type) == physical_type,
				        "Base projected type mismatch");
				auto bytes = ReadMetadata(offset, length);
				Require(Digest(bytes) == digest, "Base column directory checksum mismatch");
				Cursor directory(bytes);
				directory.Header("YHBCOL01");
				Require(directory.UInt(4) == pages, "Base column directory page count mismatch");
				for (idx_t j = 0; j < pages; ++j) {
					budget.Take(512);
					Page page;
					page.first_row = directory.UInt(8);
					page.row_count = uint32_t(directory.UInt(4));
					page.encoding = uint16_t(directory.UInt(2));
					page.compression = uint8_t(directory.UInt(1));
					Require(directory.UInt(1) == 0, "Invalid Base page reserved flags");
					page.offset = directory.UInt(8);
					page.stored_length = directory.UInt(8);
					page.decoded_length = directory.UInt(8);
					page.null_count = uint32_t(directory.UInt(4));
					const auto stats = directory.UInt(1);
					const auto stats_length = directory.UInt(4);
					page.digest = directory.ReadHash();
					Require(stats <= 1 && (stats != 0 || stats_length == 0), "Invalid Base page statistics flags");
					if (stats == 1) {
						Cursor bounds(directory.Take(stats_length));
						bounds.Take(bounds.UInt(4));
						bounds.Take(bounds.UInt(4));
						bounds.End(); // Statistics are not used as pruning proofs by this reader.
					}
					Require(page.row_count > 0 && page.first_row >= scope.first_row && page.first_row <= row_end &&
					            page.row_count <= row_end - page.first_row && page.null_count <= page.row_count &&
					            page.stored_length > 0 && page.stored_length <= this->options.max_page_bytes &&
					            page.decoded_length <= this->options.max_page_bytes && page.compression <= 1 &&
					            page.encoding == (physical_type == 4 ? 2 : 1),
					        "Invalid Base page metadata");
					columns[col].push_back(page);
				}
				directory.End();
				metrics.directories_read = Add(metrics.directories_read, 1);
			}
		}
		cursor.End();
		std::sort(directory_ranges.begin(), directory_ranges.end());
		for (idx_t i = 1; i < directory_ranges.size(); ++i) {
			Require(directory_ranges[i].first >= directory_ranges[i - 1].second, "Overlapping Base column directories");
		}
		vector<std::pair<idx_t, idx_t>> page_ranges;
		for (const auto &column : columns) {
			idx_t next = scope.first_row;
			for (const auto &page : column) {
				Require(page.first_row == next, "Incomplete or overlapping Base projected row coverage");
				next = Add(next, page.row_count, row_end);
				Range(page.offset, page.stored_length, payload_end);
				page_ranges.emplace_back(page.offset, page.offset + page.stored_length);
			}
			Require(next == row_end, "Base projected column missing rows");
		}
		std::sort(page_ranges.begin(), page_ranges.end());
		for (idx_t i = 1; i < page_ranges.size(); ++i) {
			Require(page_ranges[i].first >= page_ranges[i - 1].second, "Overlapping Base projected pages");
		}
	}

	string ReadMetadata(idx_t offset, idx_t length) {
		Require(offset <= reference.file_size && length <= reference.file_size - offset &&
		            length <= options.max_metadata_bytes / 4,
		        "Base metadata range exceeds its budget");
		string bytes(length, '\0');
		if (length) {
			fs.Read(*file, bytes.data(), length, offset);
		}
		metrics.metadata_bytes = Add(metrics.metadata_bytes, length);
		return bytes;
	}

	FileSystem &fs;
	Allocator &allocator;
	BaseFileRef reference;
	BaseReadScope scope;
	vector<BaseColumnSpec> projection;
	BaseFileOptions options;
	MetadataBudget budget;
	unique_ptr<FileHandle> file;
	vector<vector<Page>> columns;
	BaseReadMetrics metrics;
};

BaseSegmentReader::BaseSegmentReader(FileSystem &fs, BufferManager &manager, string root, BaseFileRef reference,
                                     BaseReadScope scope, vector<BaseColumnSpec> projection, BaseFileOptions options)
    : state(
          make_uniq<State>(fs, manager, std::move(root), std::move(reference), scope, std::move(projection), options)) {
}
BaseSegmentReader::~BaseSegmentReader() = default;

void BaseSegmentReader::ReadRange(idx_t first, idx_t count, DataChunk &output) {
	auto &s = *state;
	const auto row_end = Add(s.scope.first_row, s.scope.row_count, UINT64_MAX - 1);
	Require(first >= s.scope.first_row && first <= row_end && count <= row_end - first &&
	            count <= s.options.max_read_rows,
	        "Base read range exceeds row coverage or batch budget");
	vector<LogicalType> types;
	for (const auto &spec : s.projection) {
		types.push_back(spec.type);
	}
	DataChunk staging;
	staging.Initialize(s.allocator, types, MaxValue<idx_t>(count, 1));
	auto metrics = s.metrics;
	for (idx_t col = 0; col < s.columns.size(); ++col) {
		const auto &pages = s.columns[col];
		auto cursor = std::lower_bound(pages.begin(), pages.end(), first, [](const Page &page, idx_t row) {
			return page.first_row + page.row_count <= row;
		});
		for (; cursor != pages.end() && cursor->first_row < first + count; ++cursor) {
			const auto &page = *cursor;
			const auto begin = MaxValue(first, page.first_row);
			const auto end = MinValue(first + count, page.first_row + page.row_count);
			if (begin >= end) {
				continue;
			}
			auto payload = s.allocator.Allocate(page.stored_length);
			s.fs.Read(*s.file, payload.get(), page.stored_length, page.offset);
			auto bytes = std::string_view(reinterpret_cast<const char *>(payload.get()), page.stored_length);
			Require(Digest(bytes) == page.digest, "Base page checksum mismatch");
			Vector decoded(types[col], nullptr);
			DecodeColumnPage({StoragePhysicalType(types[col]), page.row_count, page.encoding, page.compression,
			                  page.null_count, page.decoded_length, bytes},
			                 s.allocator, decoded, s.options.max_page_bytes);
			Vector slice(decoded, begin - page.first_row, end - page.first_row);
			staging.data[col].Append(slice, end - begin);
			metrics.payload_bytes = Add(metrics.payload_bytes, page.stored_length);
			metrics.pages_decoded = Add(metrics.pages_decoded, 1);
		}
	}
	staging.CheckCardinality(count);
	metrics.rows_returned = Add(metrics.rows_returned, count);
	output.Move(staging);
	s.metrics = metrics;
}

idx_t BaseSegmentReader::RowCount() const {
	return state->scope.row_count;
}
const BaseReadMetrics &BaseSegmentReader::Metrics() const {
	return state->metrics;
}

} // namespace rocks_storage
} // namespace duckdb
