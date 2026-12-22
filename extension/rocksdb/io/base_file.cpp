#include "duckdb/rocksdb/scan_read_metrics.hpp"
#include "duckdb/rocksdb/base_file.hpp"
#include "duckdb/rocksdb/base_codec.hpp"
#include "duckdb/common/bitpacking.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/storage/buffer/block_handle.hpp"
#include "duckdb/common/encryption_state.hpp"
#include "duckdb/rocksdb/storage_encoding.hpp"
#include "../storage/storage_reservation.hpp"
#include "verified_synopsis.hpp"
#include "rocksdb/rate_limiter.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <map>
#include <tuple>

namespace duckdb {
namespace rocks_storage {
namespace {
using Hash = std::array<uint8_t, 32>;
constexpr idx_t WRITER_CONTROL_BYTES = 1024;
constexpr idx_t READER_STATE_BYTES = 512;
constexpr idx_t HASH_PROVIDER_CONTROL_BYTES = 64;
constexpr idx_t WRITER_GROUP_BYTES = 128;
constexpr idx_t WRITER_COLUMN_BYTES = 256;
constexpr idx_t WRITER_DIRECTORY_BYTES = 1024;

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

idx_t BaseIOGrant(const BaseFileOptions &options, idx_t bytes, rocksdb::RateLimiter::OpType operation) {
	if (!options.rate_limiter) {
		return bytes;
	}
	const auto granted = options.rate_limiter->RequestToken(bytes, 0, rocksdb::Env::IO_USER, nullptr, operation);
	Require(granted > 0 && granted <= bytes, "Invalid Base IO limiter grant");
	return granted;
}

void ReadBase(FileSystem &fs, FileHandle &file, void *data, idx_t bytes, idx_t offset, const BaseFileOptions &options,
              optional_ptr<ScanReadMetrics> metrics = nullptr) {
	auto target = static_cast<char *>(data);
	while (bytes) {
		idx_t granted;
		{
			ScanReadTimer timer(options.rate_limiter ? metrics : nullptr, &ScanReadMetrics::base_io_grant_ns);
			granted = BaseIOGrant(options, bytes, rocksdb::RateLimiter::OpType::kRead);
		}
		{
			ScanReadTimer timer(metrics, &ScanReadMetrics::base_payload_file_read_ns);
			fs.Read(file, target, granted, offset);
		}
		target += granted;
		offset += granted;
		bytes -= granted;
	}
}

shared_ptr<EncryptionUtil> GetHashProvider(BufferManager &manager) {
	return manager.GetDatabase().GetHashUtil(CryptoHashFunction::SHA256);
}

Hash Digest(std::string_view bytes, const EncryptionUtil &provider) {
	Hash result;
	provider.Hash(CryptoHashFunction::SHA256, reinterpret_cast<const_data_ptr_t>(bytes.data()), bytes.size(),
	              result.data());
	return result;
}

Hash MetadataDigest(string &bytes, const EncryptionUtil &provider) {
	Hash result;
	provider.HashBuffer(CryptoHashFunction::SHA256, data_ptr_cast(bytes.data()), bytes.size(), result.data());
	return result;
}

Hash MetadataDigest(string &bytes, BufferManager &manager) {
	auto provider = GetHashProvider(manager);
	return MetadataDigest(bytes, *provider);
}

void UInt(string &data, uint64_t value, idx_t width) {
	detail::AppendStorageUInt<detail::StorageByteOrder::LITTLE>(data, value, width);
}

void PutHash(string &data, const Hash &value) {
	data.append(reinterpret_cast<const char *>(value.data()), value.size());
}

class Cursor : public detail::StorageRecordReader<detail::StorageByteOrder::LITTLE> {
public:
	using StorageRecordReader::StorageRecordReader;
	uint64_t UInt(idx_t width) {
		return Get(width);
	}
	Hash ReadHash() {
		Hash result;
		auto bytes = Take(result.size());
		memcpy(result.data(), bytes.data(), result.size());
		return result;
	}
	void Header(std::string_view magic) {
		ReadHeader(magic, BASE_FORMAT_VERSION);
		Require(Get(2) == 0, "Unknown Base metadata flags");
	}
};

void CheckBaseFileHeader(std::string_view bytes, const BaseFileRef &identity) {
	Cursor header(bytes);
	header.Header("YHBASE01");
	Require(header.UInt(4) == 64, "Invalid Base header size");
	for (auto id : {identity.catalog_id, identity.table_id, identity.object_id, identity.schema_version}) {
		Require(header.UInt(8) == id, "Base file logical identity mismatch");
	}
	Require(header.Take(16) == std::string_view("\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16),
	        "Invalid Base header reserved bytes");
	header.End();
}

BaseFileOptions CheckOptions(BaseFileOptions options) {
	Require(options.max_file_bytes >= 112 && options.max_file_bytes <= idx_t(INT64_MAX), "Invalid Base file budget");
	Require(options.page_rows > 0 && options.page_rows <= UINT32_MAX && options.max_read_rows > 0 &&
	            options.max_read_rows <= UINT32_MAX,
	        "Invalid Base row budget");
	Require(options.max_page_bytes > 0 && options.max_page_bytes <= idx_t(INT32_MAX) &&
	            options.max_metadata_bytes >= 112 && options.max_metadata_bytes <= idx_t(INT32_MAX),
	        "Invalid Base byte budget");
	return options;
}

void CheckColumns(const vector<BaseColumnSpec> &columns, bool allow_empty = false) {
	Require(allow_empty || !columns.empty(), "Base schema must contain at least one column");
	vector<uint32_t> ids;
	for (const auto &column : columns) {
		StoragePhysicalType(column.type);
		Require(column.column_id != UINT32_MAX, "Invalid Base column identity/type");
		ids.push_back(column.column_id);
	}
	std::sort(ids.begin(), ids.end());
	Require(std::adjacent_find(ids.begin(), ids.end()) == ids.end(), "Duplicate Base column identity");
}

using MetadataBudget = StorageReservation;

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

// BaseSegmentLayout verifies contiguous, ordered page coverage before any reader can use it.
auto FindBasePage(const vector<Page> &pages, idx_t first) {
	// A short page at an append boundary can shift every subsequent page.
	if (!pages.empty() && first >= pages.front().first_row) {
		const auto index = (first - pages.front().first_row) / pages.front().row_count;
		if (index < pages.size()) {
			const auto &page = pages[index];
			if (first >= page.first_row && first - page.first_row < page.row_count) {
				return pages.begin() + index;
			}
		}
	}
	return std::lower_bound(pages.begin(), pages.end(), first,
	                        [](const Page &page, idx_t row) { return page.first_row + page.row_count <= row; });
}

Page ReadPageMetadata(Cursor &directory, uint8_t physical_type, const BaseFileOptions &options) {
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
		bounds.End();
	}
	Require(page.row_count > 0 && page.null_count <= page.row_count && page.stored_length > 0 &&
	            page.stored_length <= options.max_page_bytes && page.decoded_length <= options.max_page_bytes &&
	            page.compression <= 1 && page.encoding == (physical_type == 4 ? 2 : 1),
	        "Invalid Base page metadata");
	return page;
}

struct ColumnDirectory {
	RowGroupId row_group;
	uint64_t batch_index;
	uint32_t column_id;
	uint8_t physical_type;
	idx_t offset = 0;
	idx_t length = 0;
	Hash digest {};
	vector<Page> pages;
	uint32_t page_count = 0;
};

string SerializeDirectory(const ColumnDirectory &column) {
	Require(column.pages.size() <= (UINT64_MAX - 16) / 81, "Base directory size overflow");
	string result("YHBCOL01", 8);
	result.reserve(16 + column.pages.size() * 81);
	UInt(result, BASE_FORMAT_VERSION, 2);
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

string SerializeRoot(const vector<ColumnDirectory> &directories) {
	string root("YHBDIR01", 8);
	UInt(root, BASE_FORMAT_VERSION, 2);
	UInt(root, 0, 2);
	UInt(root, directories.size(), 4);
	for (const auto &directory : directories) {
		UInt(root, directory.row_group, 8);
		UInt(root, directory.batch_index, 8);
		UInt(root, directory.column_id, 4);
		UInt(root, directory.physical_type, 1);
		UInt(root, 0, 3);
		UInt(root, directory.offset, 8);
		UInt(root, directory.length, 8);
		UInt(root, directory.page_count, 4);
		UInt(root, 0, 4);
		PutHash(root, directory.digest);
	}
	return root;
}

struct DirectorySizes {
	idx_t column_header, page, root_header, root_entry;
};
DirectorySizes MeasureDirectorySizes() {
	ColumnDirectory sample {};
	const auto header = SerializeDirectory(sample).size();
	const auto root = SerializeRoot({}).size();
	const auto entry = SerializeRoot({sample}).size() - root;
	sample.pages.emplace_back();
	return {header, SerializeDirectory(sample).size() - header, root, entry};
}

void Range(idx_t offset, idx_t length, idx_t upper) {
	Require(offset >= 64 && offset <= upper && length <= upper - offset, "Invalid Base file range");
}
} // namespace

struct PreparedBaseFile::State {
	State(FileSystem &fs, string path, BaseFileRef reference, BaseFileLevel level)
	    : fs(fs), path(std::move(path)), reference(std::move(reference)), level(level) {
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
	BaseFileLevel level;
	unique_ptr<FileHandle> file;
	std::shared_ptr<const void> creation_owner;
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
BaseFileLevel PreparedBaseFile::Level() const {
	Require(bool(state), "Moved-from prepared Base file");
	return state->level;
}
void PreparedBaseFile::Retain() noexcept {
	if (state) {
		state->retained = true;
	}
}

struct BaseSegmentWriter::State {
	State(FileSystem &fs, BufferManager &manager, string root, BaseFileLayout layout, vector<BaseColumnSpec> columns,
	      BaseFileOptions options, BaseFileLevel level)
	    : fs(fs), allocator(manager.GetBufferAllocator()), root(std::move(root)), layout(layout),
	      columns(std::move(columns)), options(CheckOptions(options)), hash_provider(GetHashProvider(manager)),
	      budget(manager, this->options.max_metadata_bytes) {
		Require(level == BaseFileLevel::L0 || level == BaseFileLevel::L1, "Invalid Base file level");
		Require(this->columns.size() <= this->options.max_metadata_bytes / WRITER_COLUMN_BYTES,
		        "Base schema exceeds its metadata budget");
		CheckColumns(this->columns);
		budget.Take(Add(WRITER_CONTROL_BYTES, this->columns.size() * WRITER_COLUMN_BYTES));
		active_directories.assign(this->columns.size(), DConstants::INVALID_INDEX);
		ValidateRowLocation({1, layout.row_group_id, 0});
		row_groups.push_back(layout.row_group_id);
		Add(layout.first_row, 0, UINT64_MAX - 1);
		BaseFileRef reference {layout.catalog_id, layout.table_id, layout.object_id, layout.schema_version};
		reference.file_size = 112;
		reference.relative_locator = BaseObjectLocator(layout.object_id);
		ValidateBaseFileRef(reference);
		Require(fs.DirectoryExists(this->root), "Base catalog root must already exist");
		base_directory = fs.JoinPath(this->root, "base");
		fs.CreateDirectoryExtended(base_directory, {});
		owner = make_uniq<PreparedBaseFile::State>(fs, fs.JoinPath(this->root, reference.relative_locator), reference,
		                                           level);
		owner->file = fs.OpenFile(owner->path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE |
		                                           FileFlags::FILE_FLAGS_EXCLUSIVE_CREATE);
		owner->owned = true;
		Require(owner->file->file_system.IsLocalFileSystem(), "Base durability currently requires a local filesystem");
		string header("YHBASE01", 8);
		UInt(header, BASE_FORMAT_VERSION, 2);
		UInt(header, 0, 2);
		UInt(header, 64, 4);
		for (auto id : {layout.catalog_id, layout.table_id, layout.object_id, layout.schema_version}) {
			UInt(header, id, 8);
		}
		header.append(16, '\0');
		Write(header);
		if (this->options.register_creation) {
			fs.FileSync(*owner->file);
			owner->creation_owner = this->options.register_creation(reference, header);
			Require(bool(owner->creation_owner), "Base creation registration must retain its owner");
		}
	}

	void Write(void *bytes, idx_t length) {
		const auto next = Add(position, length, options.max_file_bytes);
		auto source = static_cast<char *>(bytes);
		while (length) {
			const auto granted = BaseIOGrant(options, length, rocksdb::RateLimiter::OpType::kWrite);
			fs.Write(*owner->file, source, granted, position);
			source += granted;
			position += granted;
			length -= granted;
		}
		position = next;
	}
	void Write(string &bytes) {
		Write(bytes.data(), bytes.size());
	}
	void ReservePage(ColumnDirectory &directory) {
		if (directory.pages.size() < directory.pages.capacity()) {
			return;
		}
		const auto previous = directory.pages.capacity();
		const auto capacity = previous ? Add(previous, previous) : 1;
		Require(capacity <= options.max_metadata_bytes / sizeof(Page), "Base page directory exceeds metadata budget");
		budget.Take(capacity * sizeof(Page));
		directory.pages.reserve(capacity);
		Require(directory.pages.capacity() == capacity, "Unexpected Base page vector capacity");
		budget.used -= previous * sizeof(Page);
	}
	void FlushRowGroup() {
		for (auto index : active_directories) {
			if (index == DConstants::INVALID_INDEX) {
				continue;
			}
			auto &directory = directories[index];
			Require(directory.pages.size() <= UINT32_MAX, "Base directory page count overflow");
			const auto sizes = MeasureDirectorySizes();
			const auto encoded = Add(sizes.column_header, directory.pages.size() * sizes.page);
			Require(encoded <= options.max_metadata_bytes / 4, "Base column directory exceeds read metadata budget");
			budget.Take(encoded * 2);
			auto bytes = SerializeDirectory(directory);
			Require(bytes.capacity() <= encoded * 2, "Unexpected Base directory encoding capacity");
			directory.offset = position;
			directory.length = bytes.size();
			directory.digest = MetadataDigest(bytes, *hash_provider);
			directory.page_count = uint32_t(directory.pages.size());
			Write(bytes);
			const auto released = directory.pages.capacity() * sizeof(Page);
			vector<Page>().swap(directory.pages);
			string().swap(bytes);
			budget.used -= released + encoded * 2;
		}
		active_directories.assign(columns.size(), DConstants::INVALID_INDEX);
	}

	FileSystem &fs;
	Allocator &allocator;
	string root;
	string base_directory;
	BaseFileLayout layout;
	vector<BaseColumnSpec> columns;
	BaseFileOptions options;
	shared_ptr<EncryptionUtil> hash_provider;
	MetadataBudget budget;
	unique_ptr<PreparedBaseFile::State> owner;
	vector<ColumnDirectory> directories;
	vector<idx_t> active_directories;
	vector<RowGroupId> row_groups;
	idx_t position = 0;
	idx_t row_count = 0;
	bool failed = false;
};

BaseSegmentWriter::BaseSegmentWriter(FileSystem &fs, BufferManager &manager, string root, BaseFileLayout layout,
                                     vector<BaseColumnSpec> columns, BaseFileOptions options, BaseFileLevel level)
    : state(make_uniq<State>(fs, manager, std::move(root), layout, std::move(columns), options, level)) {
}
BaseSegmentWriter::~BaseSegmentWriter() = default;

void BaseSegmentWriter::StartRowGroup(RowGroupId group, vector<BaseColumnSpec> columns, idx_t first_row) {
	Require(state && !state->failed, "Base writer is closed or failed");
	auto &s = *state;
	try {
		ValidateRowLocation({1, group, 0});
		Add(first_row, 0, UINT64_MAX - 1);
		Require(s.row_count > 0, "Cannot close an empty Base rowgroup");
		Require(std::find(s.row_groups.begin(), s.row_groups.end(), group) == s.row_groups.end(),
		        "Base rowgroup cannot be reopened in the same file");
		Require(columns.size() <= s.options.max_metadata_bytes / WRITER_COLUMN_BYTES,
		        "Base schema exceeds its metadata budget");
		CheckColumns(columns);
		s.FlushRowGroup();
		s.budget.Take(Add(WRITER_GROUP_BYTES, columns.size() * WRITER_COLUMN_BYTES));
		s.row_groups.push_back(group);
		s.columns = std::move(columns);
		s.active_directories.assign(s.columns.size(), DConstants::INVALID_INDEX);
		s.layout.row_group_id = group;
		s.layout.first_row = first_row;
		s.row_count = 0;
	} catch (...) {
		s.failed = true;
		throw;
	}
}

bool BaseSegmentWriter::CanStartRowGroup(idx_t columns, idx_t pages) const {
	Require(state && !state->failed && state->row_count, "Base writer has no completed RG");
	const auto &s = *state;
	auto retained = s.budget.used;
	for (const auto index : s.active_directories) {
		if (index != DConstants::INVALID_INDEX) {
			const auto released = s.directories[index].pages.capacity() * sizeof(Page);
			Require(released <= retained, "Invalid Base writer metadata accounting");
			retained -= released;
		}
	}
	auto remaining = s.options.max_metadata_bytes - retained;
	if (!columns || remaining < WRITER_GROUP_BYTES) {
		return false;
	}
	remaining -= WRITER_GROUP_BYTES;
	if (columns > remaining / (WRITER_COLUMN_BYTES + WRITER_DIRECTORY_BYTES)) {
		return false;
	}
	remaining -= columns * (WRITER_COLUMN_BYTES + WRITER_DIRECTORY_BYTES);
	const auto per_column = pages / columns + (pages % columns != 0);
	idx_t capacity = 1;
	while (capacity < per_column) {
		if (capacity > remaining / sizeof(Page) / 2) {
			return false;
		}
		capacity *= 2;
	}
	if (columns > remaining / sizeof(Page) / capacity) {
		return false;
	}
	remaining -= columns * capacity * sizeof(Page);
	const auto sizes = MeasureDirectorySizes();
	if (per_column >
	    (s.options.max_metadata_bytes / 4 - MinValue(sizes.column_header, s.options.max_metadata_bytes / 4)) /
	        sizes.page) {
		return false;
	}
	const auto encoding = 2 * (sizes.column_header + per_column * sizes.page);
	const auto growth = capacity > 1 ? capacity / 2 * sizeof(Page) : 0;
	return remaining >= MaxValue(encoding, growth);
}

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
		for (idx_t i = 0; i < s.columns.size(); ++i) {
			if (s.active_directories[i] == DConstants::INVALID_INDEX) {
				s.budget.Take(WRITER_DIRECTORY_BYTES);
				s.active_directories[i] = s.directories.size();
				s.directories.push_back(
				    {s.layout.row_group_id, 1, s.columns[i].column_id, StoragePhysicalType(s.columns[i].type)});
			}
			auto &directory = s.directories[s.active_directories[i]];
			for (idx_t offset = 0; offset < input.size();) {
				s.ReservePage(directory);
				const auto count = MinValue<idx_t>(s.options.page_rows, input.size() - offset);
				auto encoded = EncodeColumnPage(input.data[i], offset, count, s.allocator, s.options.max_page_bytes,
				                                s.options.compress_pages);
				auto view = encoded.View();
				directory.pages.push_back({s.layout.first_row + s.row_count + offset, uint32_t(count), encoded.encoding,
				                           encoded.compression, s.position, encoded.byte_count, encoded.decoded_length,
				                           encoded.null_count, Digest(view.bytes, *s.hash_provider)});
				s.Write(encoded.bytes.get(), encoded.byte_count);
				offset += count;
			}
		}
		s.row_count = next_rows;
	} catch (...) {
		s.failed = true;
		throw;
	}
}

idx_t BaseSegmentWriter::SizeIfFinished() const {
	Require(state && !state->failed, "Base writer is closed or failed");
	const auto &s = *state;
	const auto sizes = MeasureDirectorySizes();
	Require(s.directories.size() <= UINT64_MAX / sizes.root_entry, "Base root size estimate overflow");
	auto bytes = Add(Add(s.position, Add(sizes.root_header, s.directories.size() * sizes.root_entry)), 32);
	for (auto index : s.active_directories) {
		if (index != DConstants::INVALID_INDEX) {
			const auto pages = s.directories[index].pages.size();
			Require(pages <= UINT64_MAX / sizes.page, "Base directory size estimate overflow");
			bytes = Add(bytes, Add(sizes.column_header, pages * sizes.page));
		}
	}
	return bytes;
}

idx_t BaseSegmentWriter::RowGroupMetadataBytes(idx_t columns, idx_t pages) {
	const auto sizes = MeasureDirectorySizes();
	const auto column = Add(sizes.column_header, sizes.root_entry);
	Require(columns <= UINT64_MAX / column && pages <= UINT64_MAX / sizes.page, "Base rowgroup size estimate overflow");
	return Add(columns * column, pages * sizes.page);
}

PreparedBaseFile BaseSegmentWriter::Finish() {
	Require(state && !state->failed, "Base writer is closed or failed");
	auto &s = *state;
	try {
		s.FlushRowGroup();
		std::sort(s.directories.begin(), s.directories.end(), [](const ColumnDirectory &a, const ColumnDirectory &b) {
			return std::tie(a.row_group, a.batch_index, a.column_id) <
			       std::tie(b.row_group, b.batch_index, b.column_id);
		});
		auto root = SerializeRoot(s.directories);
		const auto root_offset = s.position;
		s.Write(root);
		string trailer;
		UInt(trailer, root_offset, 8);
		UInt(trailer, root.size(), 8);
		UInt(trailer, BASE_FORMAT_VERSION, 2);
		UInt(trailer, 0, 2);
		UInt(trailer, 32, 4);
		trailer.append("YHBFEND1", 8);
		s.Write(trailer);
		s.owner->reference.file_size = s.position;
		s.owner->reference.footer_sha256 = MetadataDigest(root, *s.hash_provider);
		ValidateBaseFileRef(s.owner->reference);
		s.fs.FileSync(*s.owner->file);
		s.fs.DirectorySync(s.base_directory);
		// Another unfinished writer may have created the Base directory.
		s.fs.DirectorySync(s.root);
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

struct BaseFileMetadata {
	struct Entry {
		RowGroupId row_group;
		uint64_t batch;
		uint32_t column;
		uint8_t physical_type;
		idx_t offset, length;
		uint32_t pages;
		Hash digest;
	};

	BaseFileMetadata(FileSystem &fs, BufferManager &manager, string root, BaseFileRef reference,
	                 BaseFileOptions options, uint64_t max_input_bytes = UINT64_MAX,
	                 unique_ptr<FileHandle> opened = nullptr)
	    : fs(fs), manager(manager), reference(std::move(reference)), options(CheckOptions(options)),
	      budget(manager, this->options.max_metadata_bytes), max_input_bytes(max_input_bytes) {
		budget.Take(sizeof(*this) + 128);
		ValidateBaseFileRef(this->reference);
		const auto path = fs.JoinPath(root, this->reference.relative_locator);
		file = opened && opened->GetPath() == path ? std::move(opened) : fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
		const auto file_size = fs.GetFileSize(*file);
		Require(file_size >= 0 && idx_t(file_size) == this->reference.file_size, "Base file length mismatch");
		auto header_bytes = ReadMetadata(0, 64);
		CheckBaseFileHeader(header_bytes, this->reference);
		const auto end = this->reference.file_size - 32;
		auto trailer_bytes = ReadMetadata(end, 32);
		Cursor trailer(trailer_bytes);
		root_offset = trailer.UInt(8);
		const auto root_length = trailer.UInt(8);
		Require(trailer.UInt(2) == BASE_FORMAT_VERSION && trailer.UInt(2) == 0 && trailer.UInt(4) == 32 &&
		            trailer.Take(8) == "YHBFEND1",
		        "Invalid Base trailer format");
		Range(root_offset, root_length, end);
		Require(root_length >= 16 && root_offset + root_length == end, "Invalid Base footer range");
		auto root_bytes = ReadMetadata(root_offset, root_length);
		Require(MetadataDigest(root_bytes, manager) == this->reference.footer_sha256, "Base footer checksum mismatch");
		Cursor cursor(root_bytes);
		cursor.Header("YHBDIR01");
		const auto count = cursor.UInt(4);
		Require(count == (root_length - 16) / 80 && (root_length - 16) % 80 == 0, "Invalid Base footer item count");
		budget.Take(count * 512);
		entries.reserve(count);
		directory_ranges.reserve(count);
		std::tuple<uint64_t, uint64_t, uint32_t> previous {};
		for (idx_t i = 0; i < count; ++i) {
			Entry entry;
			entry.row_group = cursor.UInt(8);
			entry.batch = cursor.UInt(8);
			entry.column = uint32_t(cursor.UInt(4));
			entry.physical_type = uint8_t(cursor.UInt(1));
			StorageLogicalType(entry.physical_type);
			const auto coordinate = std::make_tuple(entry.row_group, entry.batch, entry.column);
			ValidateRowLocation({1, entry.row_group, 0});
			Require(entry.batch > 0 && entry.batch != UINT64_MAX && entry.column != UINT32_MAX &&
			            (entry.column != 0 || entry.physical_type == 4) && (i == 0 || previous < coordinate) &&
			            cursor.UInt(3) == 0,
			        "Invalid Base footer coordinate or ordering");
			previous = coordinate;
			entry.offset = cursor.UInt(8);
			entry.length = cursor.UInt(8);
			entry.pages = uint32_t(cursor.UInt(4));
			Require(cursor.UInt(4) == 0 && entry.pages > 0 && entry.length >= 16 &&
			            entry.pages <= (entry.length - 16) / 81,
			        "Invalid Base column directory count");
			entry.digest = cursor.ReadHash();
			Range(entry.offset, entry.length, root_offset);
			directory_ranges.emplace_back(entry.offset, entry.offset + entry.length);
			entries.push_back(entry);
		}
		cursor.End();
		std::sort(directory_ranges.begin(), directory_ranges.end());
		for (idx_t i = 1; i < directory_ranges.size(); ++i) {
			Require(directory_ranges[i].first >= directory_ranges[i - 1].second, "Overlapping Base column directories");
		}
		budget.Resize(budget.used);
	}

	string ReadMetadata(idx_t offset, idx_t length) {
		Require(offset <= reference.file_size && length <= reference.file_size - offset &&
		            length <= options.max_metadata_bytes / 4,
		        "Base metadata range exceeds its budget");
		Require(metadata_bytes <= max_input_bytes && length <= max_input_bytes - metadata_bytes,
		        "Base metadata input budget exceeded");
		string bytes(length, '\0');
		if (length) {
			ReadBase(fs, *file, bytes.data(), length, offset, options);
		}
		metadata_bytes = Add(metadata_bytes, length);
		return bytes;
	}

	FileSystem &fs;
	BufferManager &manager;
	BaseFileRef reference;
	BaseFileOptions options;
	MetadataBudget budget;
	unique_ptr<FileHandle> file;
	vector<Entry> entries;
	vector<std::pair<idx_t, idx_t>> directory_ranges;
	idx_t root_offset = 0;
	idx_t metadata_bytes = 0;
	uint64_t max_input_bytes;
};

namespace {
bool VerifyDirectory(const BaseFileMetadata &metadata, string &bytes, const Hash &expected);

template <class READ, class VISIT>
void VisitColumnDirectory(const BaseFileMetadata::Entry &entry, const BaseFileMetadata &metadata, READ &&read,
                          VISIT &&visit) {
	auto bytes = read(entry.offset, entry.length);
	Require(VerifyDirectory(metadata, bytes, entry.digest), "Base column directory checksum mismatch");
	Cursor directory(bytes);
	directory.Header("YHBCOL01");
	Require(directory.UInt(4) == entry.pages, "Base column directory page count mismatch");
	for (idx_t page = 0; page < entry.pages; ++page) {
		visit(ReadPageMetadata(directory, entry.physical_type, metadata.options));
	}
	directory.End();
}
void CheckPageFileRange(const Page &page, const BaseFileMetadata &metadata) {
	Range(page.offset, page.stored_length, metadata.root_offset);
	const auto directory =
	    std::lower_bound(metadata.directory_ranges.begin(), metadata.directory_ranges.end(), page.offset,
	                     [](const std::pair<idx_t, idx_t> &range, idx_t offset) { return range.second <= offset; });
	Require(directory == metadata.directory_ranges.end() || page.offset + page.stored_length <= directory->first,
	        "Base page overlaps a column directory");
}
} // namespace

bool ValidateUnpublishedBaseFile(FileSystem &fs, BufferManager &manager, const string &root,
                                 const BaseFileRef &identity, std::string_view expected_header,
                                 BaseFileOptions options) {
	options = CheckOptions(options);
	ValidateBaseFileRef(identity);
	CheckBaseFileHeader(expected_header, identity);
	const auto path = fs.JoinPath(root, identity.relative_locator);
	auto completed = identity;
	{
		MetadataBudget budget(manager, options.max_metadata_bytes);
		budget.Take(256);
		auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_NULL_IF_NOT_EXISTS);
		if (!file) {
			return false;
		}
		const auto size = file->GetFileSize();
		Require(size >= 64, "Registered Base is missing its durable creation header");
		string header(64, '\0');
		ReadBase(fs, *file, header.data(), header.size(), 0, options);
		Require(header == expected_header, "Registered Base creation header mismatch");
		if (size < 112) {
			return true;
		}
		string trailer(32, '\0');
		ReadBase(fs, *file, trailer.data(), trailer.size(), idx_t(size) - 32, options);
		if (std::string_view(trailer).substr(24) != "YHBFEND1") {
			return true;
		}
		Cursor cursor(trailer);
		const auto offset = cursor.UInt(8), length = cursor.UInt(8);
		Require(cursor.UInt(2) == BASE_FORMAT_VERSION && cursor.UInt(2) == 0 && cursor.UInt(4) == 32 &&
		            cursor.Take(8) == "YHBFEND1",
		        "Invalid Base trailer format");
		const auto end = idx_t(size) - 32;
		Range(offset, length, end);
		Require(length >= 16 && offset + length == end, "Invalid Base footer range");
		Require(length <= options.max_metadata_bytes / 4, "Base metadata range exceeds its budget");
		budget.Take(length * 2);
		string bytes(length, '\0');
		ReadBase(fs, *file, bytes.data(), bytes.size(), offset, options);
		completed.file_size = idx_t(size);
		completed.footer_sha256 = MetadataDigest(bytes, manager);
	}
	// The creation record authenticates ownership, not a checksum of an unfinished footer.
	BaseFileMetadata metadata(fs, manager, root, completed, options);
	MetadataBudget directory_memory(manager, options.max_metadata_bytes - metadata.budget.bytes);
	for (const auto &entry : metadata.entries) {
		directory_memory.Take(Add(entry.length * 2, 128));
		idx_t next_row = 0;
		bool first_page = true;
		VisitColumnDirectory(
		    entry, metadata, [&](idx_t offset, idx_t length) { return metadata.ReadMetadata(offset, length); },
		    [&](const Page &page) {
			    Require(first_page || next_row == page.first_row, "Invalid Base footprint row coverage");
			    next_row = Add(page.first_row, page.row_count, UINT64_MAX - 1);
			    first_page = false;
			    CheckPageFileRange(page, metadata);
		    });
		directory_memory.used = 0;
	}
	return true;
}

struct BaseFileRowGroupCursor::State {
	State(FileSystem &fs, BufferManager &manager, string root, BaseFileRef reference, BaseFileOptions options,
	      std::stop_token stop, std::shared_ptr<const void> owner, uint64_t max_input_bytes)
	    : owner(std::move(owner)), stop_token(stop) {
		if (stop_token.stop_requested()) {
			throw InterruptException("Base file RG discovery cancelled");
		}
		metadata = std::make_shared<BaseFileMetadata>(fs, manager, std::move(root), std::move(reference), options,
		                                              max_input_bytes);
		metrics.metadata_bytes = metadata->metadata_bytes;
		if (stop_token.stop_requested()) {
			throw InterruptException("Base file RG discovery cancelled");
		}
	}
	~State() {
		Close();
	}
	void Close() {
		metadata.reset();
		owner.reset();
		done = true;
	}
	std::shared_ptr<const void> owner;
	std::shared_ptr<const BaseFileMetadata> metadata;
	std::stop_token stop_token;
	BaseReadMetrics metrics;
	std::exception_ptr failure;
	idx_t next = 0;
	bool done = false;
};
BaseFileRowGroupCursor::BaseFileRowGroupCursor(FileSystem &fs, BufferManager &manager, string root,
                                               BaseFileRef reference, BaseFileOptions options, std::stop_token stop,
                                               std::shared_ptr<const void> owner, uint64_t max_input_bytes)
    : state(make_uniq<State>(fs, manager, std::move(root), std::move(reference), options, stop, std::move(owner),
                             max_input_bytes)) {
}
BaseFileRowGroupCursor::~BaseFileRowGroupCursor() = default;
std::optional<RowGroupId> BaseFileRowGroupCursor::Next() {
	auto &s = *state;
	if (s.failure) {
		std::rethrow_exception(s.failure);
	}
	if (s.done) {
		return std::nullopt;
	}
	try {
		if (s.stop_token.stop_requested()) {
			throw InterruptException("Base file RG discovery cancelled");
		}
		if (s.next == s.metadata->entries.size()) {
			s.Close();
			return std::nullopt;
		}
		const auto group = s.metadata->entries[s.next].row_group;
		do {
			++s.next;
		} while (s.next < s.metadata->entries.size() && s.metadata->entries[s.next].row_group == group);
		if (s.next == s.metadata->entries.size()) {
			s.Close();
		}
		return group;
	} catch (...) {
		s.failure = std::current_exception();
		s.Close();
		throw;
	}
}
const BaseReadMetrics &BaseFileRowGroupCursor::Metrics() const {
	return state->metrics;
}

namespace {
std::shared_ptr<const BaseFileMetadata> CheckMetadata(std::shared_ptr<const BaseFileMetadata> metadata) {
	Require(bool(metadata), "Base reader requires authenticated file metadata");
	return metadata;
}
idx_t ScopeMetadataBytes(const BaseFileMetadata &metadata) {
	Require(metadata.budget.bytes < metadata.options.max_metadata_bytes, "Base metadata leaves no scope workspace");
	return metadata.options.max_metadata_bytes - metadata.budget.bytes;
}
idx_t LayoutMetadataBytes(const BaseFileMetadata &metadata) {
	const auto bytes = ScopeMetadataBytes(metadata);
	Require(bytes >= READER_STATE_BYTES, "Base metadata leaves no reader state workspace");
	return bytes - READER_STATE_BYTES;
}
} // namespace

BaseFileFragmentation
BaseFileRowGroupCursor::Inspect(uint32_t max_groups, uint64_t max_input_bytes,
                                const std::function<uint64_t(RowGroupId, uint64_t &)> &references) {
	auto &s = *state;
	Require(!s.done && s.metadata, "Base footprint cursor is closed");
	try {
		auto stop = [&] {
			if (s.stop_token.stop_requested()) {
				throw InterruptException("Base file fragmentation cancelled");
			}
		};
		stop();
		const auto &metadata = *s.metadata;
		MetadataBudget budget(metadata.manager, ScopeMetadataBytes(metadata));
		budget.Take(512);
		BaseFileFragmentation result;
		result.file_bytes = metadata.reference.file_size;
		result.input_bytes = s.metrics.metadata_bytes;
		vector<std::pair<idx_t, idx_t>> live;
		live.emplace_back(0, 64);
		live.emplace_back(metadata.root_offset, metadata.root_offset + 16);
		live.emplace_back(result.file_bytes - 32, result.file_bytes);
		RowGroupId previous = 0;
		bool used = false;
		for (idx_t index = 0; index < metadata.entries.size(); ++index) {
			stop();
			const auto &entry = metadata.entries[index];
			if (entry.row_group != previous) {
				Require(result.physical_groups < max_groups, "Base fragmentation group budget exceeded");
				++result.physical_groups;
				const auto count = references(entry.row_group, result.input_bytes);
				result.reference_count = Add(result.reference_count, count, UINT64_MAX - 1);
				used = count > 0;
				result.live_groups += used;
				previous = entry.row_group;
			}
			budget.Take(512);
			if (used) {
				live.emplace_back(entry.offset, entry.offset + entry.length);
				live.emplace_back(metadata.root_offset + 16 + index * 80, metadata.root_offset + 16 + (index + 1) * 80);
			}
			idx_t next_row = 0;
			bool first_page = true;
			VisitColumnDirectory(
			    entry, metadata,
			    [&](idx_t offset, idx_t length) {
				    stop();
				    result.input_bytes = Add(result.input_bytes, length, max_input_bytes);
				    Require(length <= metadata.options.max_metadata_bytes / 4,
				            "Base metadata range exceeds its budget");
				    string bytes(length, '\0');
				    ReadBase(metadata.fs, *metadata.file, bytes.data(), length, offset, metadata.options);
				    s.metrics.metadata_bytes = Add(s.metrics.metadata_bytes, length);
				    return bytes;
			    },
			    [&](const Page &page) {
				    stop();
				    budget.Take(512);
				    Require(first_page || next_row == page.first_row, "Invalid Base footprint row coverage");
				    next_row = Add(page.first_row, page.row_count, UINT64_MAX - 1);
				    first_page = false;
				    CheckPageFileRange(page, metadata);
				    if (used) {
					    live.emplace_back(page.offset, page.offset + page.stored_length);
				    }
			    });
			++s.metrics.directories_read;
		}
		stop();
		std::sort(live.begin(), live.end());
		idx_t end = 0;
		for (const auto &range : live) {
			if (range.second > end) {
				result.live_bytes =
				    Add(result.live_bytes, range.second - MaxValue(end, range.first), result.file_bytes);
				end = range.second;
			}
		}
		result.dead_bytes = result.file_bytes - result.live_bytes;
		result.metrics = s.metrics;
		s.Close();
		return result;
	} catch (...) {
		s.failure = std::current_exception();
		s.Close();
		throw;
	}
}

struct BaseSegmentLayout {
	BaseSegmentLayout(std::shared_ptr<const BaseFileMetadata> file_metadata, BaseReadScope scope,
	                  vector<BaseColumnSpec> projection, bool include_file_work = false)
	    : metadata(CheckMetadata(std::move(file_metadata))), fs(this->metadata->fs), manager(this->metadata->manager),
	      allocator(manager.GetBufferAllocator()), reference(this->metadata->reference), scope(scope),
	      projection(std::move(projection)), options(this->metadata->options),
	      budget(manager, LayoutMetadataBytes(*this->metadata)) {
		Require(this->projection.size() <= budget.bytes / 256, "Base projection exceeds its metadata budget");
		CheckColumns(this->projection, true);
		ValidateRowLocation({1, scope.row_group_id, 0});
		const auto row_end = Add(scope.first_row, scope.row_count, UINT64_MAX - 1);
		budget.Take(Add(512, this->projection.size() * 256));
		if (include_file_work) {
			metrics.metadata_bytes = this->metadata->metadata_bytes;
		}
		Require(this->metadata->entries.empty() == (scope.row_count == 0), "Base empty-file manifest mismatch");
		columns.resize(this->projection.size());
		idx_t total_pages = 0;
		bool group_found = this->metadata->entries.empty();
		for (const auto &entry : this->metadata->entries) {
			if (entry.row_group != scope.row_group_id) {
				continue;
			}
			group_found = true;
			const auto column = entry.column;
			const auto physical_type = entry.physical_type;
			for (idx_t col = 0; col < this->projection.size(); ++col) {
				if (column != this->projection[col].column_id) {
					continue;
				}
				Require(StoragePhysicalType(this->projection[col].type) == physical_type,
				        "Base projected type mismatch");
				budget.Take(512);
				const auto encoded = entry.length * 2;
				budget.Take(encoded);
				auto &pages = columns[col];
				const auto count = Add(pages.size(), entry.pages, budget.bytes / sizeof(Page));
				const auto previous = pages.capacity();
				if (count > previous) {
					budget.Take(count * sizeof(Page));
					pages.reserve(count);
					Require(pages.capacity() == count, "Unexpected Base read page vector capacity");
					budget.used -= previous * sizeof(Page);
				}
				total_pages = Add(total_pages, entry.pages, budget.bytes / sizeof(std::pair<idx_t, idx_t>));
				VisitColumnDirectory(
				    entry, *metadata, [&](idx_t offset, idx_t length) { return ReadMetadata(offset, length); },
				    [&](const Page &page) {
					    Require(page.first_row >= scope.first_row && page.first_row <= row_end &&
					                page.row_count <= row_end - page.first_row,
					            "Invalid Base page metadata");
					    columns[col].push_back(page);
				    });
				budget.used -= encoded;
				metrics.directories_read = Add(metrics.directories_read, 1);
			}
		}
		Require(group_found, "Base rowgroup is not present in the file");
		vector<std::pair<idx_t, idx_t>> page_ranges;
		budget.Take(total_pages * sizeof(std::pair<idx_t, idx_t>));
		page_ranges.reserve(total_pages);
		Require(page_ranges.capacity() == total_pages, "Unexpected Base page range capacity");
		for (const auto &column : columns) {
			idx_t next = scope.first_row;
			for (const auto &page : column) {
				Require(page.first_row == next, "Incomplete or overlapping Base projected row coverage");
				next = Add(next, page.row_count, row_end);
				CheckPageFileRange(page, *metadata);
				page_ranges.emplace_back(page.offset, page.offset + page.stored_length);
			}
			Require(next == row_end, "Base projected column missing rows");
		}
		std::sort(page_ranges.begin(), page_ranges.end());
		for (idx_t i = 1; i < page_ranges.size(); ++i) {
			Require(page_ranges[i].first >= page_ranges[i - 1].second, "Overlapping Base projected pages");
		}
		budget.Resize(budget.used);
	}

	string ReadMetadata(idx_t offset, idx_t length) {
		Require(offset <= reference.file_size && length <= reference.file_size - offset &&
		            length <= options.max_metadata_bytes / 4,
		        "Base metadata range exceeds its budget");
		string bytes(length, '\0');
		if (length) {
			ReadBase(fs, *metadata->file, bytes.data(), length, offset, options);
		}
		metrics.metadata_bytes = Add(metrics.metadata_bytes, length);
		directory_bytes = Add(directory_bytes, length, reference.file_size);
		return bytes;
	}

	std::shared_ptr<const BaseFileMetadata> metadata;
	FileSystem &fs;
	BufferManager &manager;
	Allocator &allocator;
	const BaseFileRef &reference;
	BaseReadScope scope;
	vector<BaseColumnSpec> projection;
	const BaseFileOptions &options;
	MetadataBudget budget;
	vector<vector<Page>> columns;
	idx_t directory_bytes = 0;
	BaseReadMetrics metrics;
};

static constexpr idx_t MAX_VERIFIED_SYNOPSIS_BYTES = 480;

// The immutable block keeps its encoded payload. Only use spare bytes after it.
struct PackedPage {
	static bool UnpackAllValid(const Page &page, const LogicalType &type, const_data_ptr_t src, uint8_t width,
	                           Allocator &allocator, DataChunk &output) {
		if constexpr (std::endian::native != std::endian::little) {
			return false;
		}
		if (page.null_count || page.encoding != 1 || output.ColumnCount()) {
			return false;
		}
		const auto mask = page.row_count / 8;
		if (!std::all_of(src, src + mask, [](uint8_t value) { return value == 0xff; })) {
			return false;
		}
		output.Initialize(allocator, {type}, page.row_count);
		BitpackingPrimitives::UnPackBuffer<uint64_t>(FlatVector::GetDataMutable(output.data[0]), src + mask,
		                                             page.row_count, width);
		output.SetChildCardinality(page.row_count);
		return true;
	}
	static constexpr idx_t HEADER_SIZE = 2 * sizeof(uint64_t);
	static constexpr idx_t BYTES_PER_EIGHT_ROWS = 1 + 8 * sizeof(uint64_t);

	static bool Eligible(const Page &page, const LogicalType &type) {
		return page.compression == 1 && type.id() == LogicalTypeId::BIGINT && page.row_count % 64 == 0 &&
		       page.row_count <= STANDARD_VECTOR_SIZE &&
		       page.decoded_length == idx_t(page.row_count) / 8 * BYTES_PER_EIGHT_ROWS &&
		       page.stored_length < page.decoded_length;
	}

	static idx_t Header(idx_t length) {
		return (length + 7) & ~idx_t(7);
	}
	static void Save(BufferHandle &buffer, idx_t length, std::span<uint8_t> raw) {
		const auto offset = Header(length);
		const auto capacity = buffer.GetFileBuffer().Size();
		if (capacity < offset + HEADER_SIZE) {
			return;
		}
		auto dst = buffer.GetDataMutable() + offset;
		Store<uint64_t>(0, dst);
		if (raw.empty()) {
			return;
		}
		const auto mask = raw.size() / BYTES_PER_EIGHT_ROWS;
		const auto count = mask * 8;
		auto values = reinterpret_cast<uint64_t *>(raw.data() + mask);
		uint64_t bits = 0;
		for (idx_t i = 0; i < count; ++i) {
			bits |= values[i];
		}
		const auto width = uint8_t(std::bit_width(bits));
		if (!width || width == 64 ||
		    offset + HEADER_SIZE + mask + BitpackingPrimitives::GetRequiredSize(count, width) > capacity) {
			return;
		}
		memcpy(dst + HEADER_SIZE, raw.data(), mask);
		BitpackingPrimitives::PackBuffer<uint64_t, true>(dst + HEADER_SIZE + mask, values, count, width);
		Store<uint64_t>(width, dst + 8);
		Store<uint64_t>(raw.size(), dst);
	}
	static uint8_t Width(BufferHandle &buffer, const Page &page) {
		const auto offset = Header(page.stored_length);
		const auto capacity = buffer.GetFileBuffer().Size();
		if (capacity < offset + HEADER_SIZE) {
			return 0;
		}
		auto src = buffer.Ptr() + offset;
		if (Load<uint64_t>(src) != page.decoded_length) {
			return 0;
		}
		const auto width = Load<uint64_t>(src + 8);
		return width < 64 && offset + HEADER_SIZE + (page.row_count / 8) * (width + 1) <= capacity ? uint8_t(width) : 0;
	}
};

class VerifiedBasePages {
public:
	struct Identity {
		ObjectId object;
		CommitVersion version;
		idx_t offset;
		Hash footer;
		bool operator==(const Identity &) const = default;
	};

private:
	struct Entry {
		std::mutex lock;
		Hash digest {};
		Identity identity {};
		idx_t length = 0;
		shared_ptr<BlockHandle> block;
		idx_t capacity = 0;
		idx_t allocated = 0;
		bool referenced = false;
	};
	static constexpr idx_t SLOT_COUNT = 2048;
	static constexpr idx_t SYNOPSIS_SLOTS = 1024;
	static constexpr idx_t DIRECTORY_SLOTS = 8;
	static constexpr idx_t PAGE_WAYS = 16;
	// Keep each set within its original byte budget even when pages are smaller than a block.
	static constexpr idx_t EXTRA_WAYS = PAGE_WAYS * 3;
	static constexpr idx_t DIRECTORY_WAYS = 4;
	static_assert(SLOT_COUNT % PAGE_WAYS == 0 && DIRECTORY_SLOTS % DIRECTORY_WAYS == 0);
	static constexpr idx_t MAX_LENGTH = 16384;
	static constexpr idx_t MIN_PUBLISHED_LENGTH = 512;

public:
	VerifiedBasePages(BufferManager &manager, bool read_only) : metadata(manager, 0), read_only(read_only) {
	}
	bool PacksIntegers() const {
		return read_only;
	}
	bool Owns(BufferManager &manager) const {
		return &manager == &metadata.manager;
	}
	bool Read(const Identity &identity, const Page &page, BufferHandle &output) {
		return page.stored_length >= MIN_PUBLISHED_LENGTH && page.stored_length <= metadata.manager.GetBlockSize() &&
		       AccessSlot(page.digest, nullptr, page.stored_length, false, false, &identity, &output);
	}
	bool Matches(const Hash &digest, const_data_ptr_t data, idx_t length) {
		return length >= 1024 && length <= MAX_LENGTH && AccessSlot(digest, data, length, false);
	}
	void Remember(const Hash &digest, const_data_ptr_t data, idx_t length, optional_ptr<const Identity> identity,
	              std::span<uint8_t> raw) {
		if (length >= (identity ? MIN_PUBLISHED_LENGTH : 1024) &&
		    length <= (identity ? metadata.manager.GetBlockSize() : MAX_LENGTH)) {
			AccessSlot(digest, data, length, true, false, identity, nullptr, raw);
		}
	}
	bool VerifyColumn(BufferManager &manager, string &bytes, const Hash &expected) {
		if (&manager != &metadata.manager || bytes.size() < 1024 || bytes.size() > 65536) {
			return MetadataDigest(bytes, manager) == expected;
		}
		if (AccessSlot(expected, const_data_ptr_cast(bytes.data()), bytes.size(), false, true)) {
			return true;
		}
		if (MetadataDigest(bytes, manager) != expected) {
			return false;
		}
		AccessSlot(expected, const_data_ptr_cast(bytes.data()), bytes.size(), true, true);
		return true;
	}
	bool VerifySynopsis(const Hash &expected, std::string_view payload) {
		const auto data = const_data_ptr_cast(payload.data());
		if (AccessSlot(expected, data, payload.size(), false)) {
			return true;
		}
		if (synopsis::Digest(payload) != expected) {
			return false;
		}
		AccessSlot(expected, data, payload.size(), true);
		return true;
	}

private:
	static bool AccessSynopsis(BufferManager &manager, Entry &entry, const Hash &digest, const_data_ptr_t data,
	                           idx_t length, bool publish) {
		constexpr idx_t stride = sizeof(uint16_t) + sizeof(Hash) + MAX_VERIFIED_SYNOPSIS_BYTES;
		std::unique_lock<std::mutex> guard(entry.lock, std::try_to_lock);
		if (!guard || length > MAX_VERIFIED_SYNOPSIS_BYTES) {
			return false;
		}
		auto &count = entry.length;
		try {
			BufferHandle buffer;
			if (entry.block && entry.block->GetMemory().GetState() == BlockState::BLOCK_LOADED) {
				buffer = manager.Pin(entry.block);
			}
			if (!buffer.IsValid()) {
				if (!publish) {
					return false;
				}
				buffer = manager.Allocate(MemoryTag::EXTENSION, length, true);
				count = 0;
				entry.block = buffer.GetBlockHandle();
			}
			// Use only complete records within the existing allocation. The pin never escapes this lock.
			const auto capacity = MinValue<idx_t>(8, buffer.GetFileBuffer().Size() / stride);
			if (!capacity || count > capacity) {
				return false;
			}
			for (idx_t i = 0; i < count; ++i) {
				const auto record = buffer.Ptr() + i * stride;
				if (Load<uint16_t>(record) == length &&
				    memcmp(record + sizeof(uint16_t), digest.data(), digest.size()) == 0 &&
				    memcmp(record + sizeof(uint16_t) + digest.size(), data, length) == 0) {
					return true;
				}
			}
			if (publish) {
				const auto slot = count < capacity ? count : Load<uint32_t>(digest.data() + 4) % capacity;
				auto record = buffer.GetDataMutable() + slot * stride;
				Store<uint16_t>(uint16_t(length), record);
				memcpy(record + sizeof(uint16_t), digest.data(), digest.size());
				memcpy(record + sizeof(uint16_t) + digest.size(), data, length);
				count = MaxValue<idx_t>(count, slot + 1);
			}
		} catch (const OutOfMemoryException &) {
			return false;
		}
		return false;
	}

	bool Expand(unsafe_unique_array<Entry> &extra) {
		std::unique_lock<std::mutex> guard(expansion_lock, std::try_to_lock);
		if (!guard) {
			return false;
		}
		const auto original = metadata.bytes;
		const auto total = original + EXTRA_WAYS * (sizeof(Entry) + sizeof(BlockHandle) + 128);
		if (total > metadata.manager.GetMaxMemory() / 64 || !metadata.TryGrow(total)) {
			return false;
		}
		try {
			extra = make_unsafe_uniq_array<Entry>(EXTRA_WAYS);
			return true;
		} catch (const std::bad_alloc &) {
			metadata.Resize(original);
			return false;
		}
	}

	bool AccessSlot(const Hash &digest, const_data_ptr_t data, idx_t length, bool publish, bool directory = false,
	                optional_ptr<const Identity> identity = nullptr, optional_ptr<BufferHandle> output = nullptr,
	                std::span<uint8_t> raw = {}) {
		auto &manager = metadata.manager;
		std::call_once(initialize, [&] {
			constexpr auto per_slot = sizeof(Entry) + sizeof(BlockHandle) + 128;
			constexpr auto bytes = sizeof(*this) + (SLOT_COUNT + DIRECTORY_SLOTS) * per_slot;
			if (bytes <= manager.GetMaxMemory() / 64 && metadata.TryGrow(bytes)) {
				constexpr auto combined = bytes + SYNOPSIS_SLOTS * per_slot;
				synopses = combined <= manager.GetMaxMemory() / 64 && metadata.TryGrow(combined);
				entries = make_unsafe_uniq_array<Entry>(SLOT_COUNT + DIRECTORY_SLOTS + (synopses ? SYNOPSIS_SLOTS : 0));
			}
		});
		// Small synopses must never displace verified Base data during planning.
		const bool synopsis = !identity && length < 1024;
		if (!entries || (synopsis && !synopses)) {
			return false;
		}
		const auto hash = Load<uint32_t>(digest.data());
		if (synopsis) {
			return AccessSynopsis(manager, entries[SLOT_COUNT + DIRECTORY_SLOTS + hash % SYNOPSIS_SLOTS], digest, data,
			                      length, publish);
		}
		const auto ways = directory ? DIRECTORY_WAYS : PAGE_WAYS;
		const auto first =
		    directory ? SLOT_COUNT + (hash % DIRECTORY_SLOTS) / ways * ways : (hash % SLOT_COUNT) / ways * ways;
		// The first slot's lock covers the entire set. Never wait for a concurrent reader.
		std::unique_lock<std::mutex> guard(entries[first].lock, std::try_to_lock);
		if (!guard) {
			return false;
		}
		unsafe_unique_array<Entry> no_overflow;
		auto &extra = directory ? no_overflow : overflow[first / PAGE_WAYS];
		const auto slots = extra ? ways + EXTRA_WAYS : ways;
		const auto at = [&](idx_t i) -> Entry & {
			return i < ways ? entries[first + i] : extra[i - ways];
		};
		idx_t slot = hash % slots;
		idx_t occupied = 0;
		bool full = true;
		for (idx_t i = 0; i < slots; ++i) {
			auto &candidate = at(i);
			if (candidate.length == length && candidate.digest == digest &&
			    (!identity || candidate.identity == *identity)) {
				if (publish && identity && candidate.block &&
				    candidate.block->GetMemory().GetState() == BlockState::BLOCK_LOADED) {
					return true;
				}
				slot = i;
				full = false;
				if (!publish) {
					break;
				}
			}
			if (publish) {
				if (!candidate.block || candidate.block->GetMemory().GetState() != BlockState::BLOCK_LOADED) {
					slot = i;
					full = false;
				} else {
					occupied += candidate.allocated;
				}
			}
		}
		const auto allocation = publish ? BufferManager::GetAllocSize(length + Storage::DEFAULT_BLOCK_HEADER_SIZE) : 0;
		const auto limit = publish && !directory ? PAGE_WAYS * manager.GetBlockAllocSize() : 0;
		if (publish && identity && full && !extra && occupied + allocation <= limit && Expand(extra)) {
			slot = ways;
		}
		auto &entry = at(slot);
		const bool resident = entry.block && entry.block->GetMemory().GetState() == BlockState::BLOCK_LOADED;
		try {
			if (publish) {
				// Give resident pages a second chance when sequential scans collide in the same slot.
				if (resident && entry.referenced) {
					entry.referenced = false;
					return false;
				}
				// Published blocks remain immutable while readers decode outside the set lock.
				if (resident && entry.identity.version && entry.block->GetMemory().GetReaders() != 0) {
					return false;
				}
				BufferHandle buffer;
				if (resident && !entry.identity.version && entry.capacity >= length) {
					buffer = manager.Pin(entry.block);
				}
				if (!buffer.IsValid()) {
					const auto retained = resident ? occupied - entry.allocated : occupied;
					if (!directory && retained + allocation > limit) {
						return false;
					}
					buffer = manager.Allocate(MemoryTag::EXTENSION, length, true);
					entry.allocated = allocation;
					entry.capacity = length;
					entry.block = buffer.GetBlockHandle();
				}
				memcpy(buffer.GetDataMutable(), data, length);
				if (identity && PacksIntegers()) {
					PackedPage::Save(buffer, length, raw);
				}
				entry.identity = identity ? *identity : Identity {};
				entry.digest = digest;
				entry.length = length;
				entry.referenced = true;
			} else if (resident && entry.length == length && entry.digest == digest &&
			           (!identity || entry.identity == *identity)) {
				auto buffer = manager.Pin(entry.block);
				if (buffer.IsValid() && (output || memcmp(buffer.Ptr(), data, length) == 0)) {
					if (output) {
						*output = std::move(buffer);
					}
					entry.referenced = true;
					return true;
				}
			}
		} catch (const OutOfMemoryException &) {
			return false;
		}
		return false;
	}

private:
	StorageReservation metadata;
	const bool read_only;
	std::once_flag initialize;
	bool synopses = false;
	unsafe_unique_array<Entry> entries;
	std::mutex expansion_lock;
	std::array<unsafe_unique_array<Entry>, SLOT_COUNT / PAGE_WAYS> overflow;
};

namespace {
bool VerifyDirectory(const BaseFileMetadata &metadata, string &bytes, const Hash &expected) {
	const auto &config = DBConfig::GetConfig(metadata.manager.GetDatabase());
	if (metadata.options.verified_pages && !config.encryption_util &&
	    !Settings::Get<ForceMbedtlsUnsafeSetting>(config)) {
		return metadata.options.verified_pages->VerifyColumn(metadata.manager, bytes, expected);
	}
	return MetadataDigest(bytes, metadata.manager) == expected;
}
} // namespace

std::shared_ptr<VerifiedBasePages> CreateVerifiedBasePages(BufferManager &manager, bool read_only) {
	return std::make_shared<VerifiedBasePages>(manager, read_only);
}

bool synopsis::VerifyPayload(VerifiedBasePages &cache, std::string_view payload,
                             const std::array<uint8_t, 32> &expected) {
	if (payload.size() < 96 || payload.size() > MAX_VERIFIED_SYNOPSIS_BYTES) {
		return synopsis::Digest(payload) == expected;
	}
	return cache.VerifySynopsis(expected, payload);
}

struct BaseSegmentReader::State {
	explicit State(std::shared_ptr<const BaseSegmentLayout> prepared, bool include_layout_work = false,
	               idx_t read_rows = 0)
	    : layout(CheckLayout(std::move(prepared))), metadata(layout->metadata), fs(layout->fs),
	      manager(layout->manager), allocator(layout->allocator), reference(layout->reference), scope(layout->scope),
	      projection(layout->projection), options(layout->options), columns(layout->columns),
	      max_read_rows(read_rows ? read_rows : options.max_read_rows), budget(manager, READER_STATE_BYTES),
	      metrics(include_layout_work ? layout->metrics : BaseReadMetrics {}) {
		budget.Take(sizeof(*this) + HASH_PROVIDER_CONTROL_BYTES);
		auto &config = DBConfig::GetConfig(manager.GetDatabase());
		reuse = !config.encryption_util && !Settings::Get<ForceMbedtlsUnsafeSetting>(config);
		// Published cache hits need no hash provider. Keep the full reservation for a later miss.
		if (!reuse || !options.published_version || !options.verified_pages) {
			hash_provider = GetHashProvider(manager);
		}
	}
	static std::shared_ptr<const BaseSegmentLayout> CheckLayout(std::shared_ptr<const BaseSegmentLayout> layout) {
		Require(bool(layout), "Base reader requires an authenticated layout");
		return layout;
	}
	void ReadPage(const Page &page, const LogicalType &type, DataChunk &decoded, BaseReadMetrics &sample,
	              optional_ptr<ScanReadMetrics> scan_metrics, optional_ptr<AllocatedData> append_buffer = nullptr,
	              optional_ptr<Vector> target = nullptr, std::span<const ColumnScatterPosition> positions = {},
	              std::optional<ColumnPageSlice> slice = {}) {
		Require(!slice || append_buffer, "Base page slice requires private append workspace");
		Require(!append_buffer || !retained_owner, "Shared decoded Base pages cannot append into caller output");
		Require(!target || (!retained_owner && !append_buffer), "Selected Base output requires a private target");
		if (append_buffer && append_buffer->IsSet() &&
		    (!page.compression || append_buffer->GetSize() != page.decoded_length)) {
			append_buffer->Reset();
		}
		if (retained_owner) {
			const auto found = decoded_pages.find(page.offset);
			if (found != decoded_pages.end()) {
				decoded.InitializeEmpty({type});
				decoded.data[0].Reference(found->second);
				return;
			}
		}
		AllocatedData payload;
		BufferHandle pinned;
		auto cache = reuse ? options.verified_pages.get() : nullptr;
		const VerifiedBasePages::Identity identity {reference.object_id, options.published_version, page.offset,
		                                            reference.footer_sha256};
		const bool published = cache && identity.version && cache->Owns(manager);
		bool remember = false;
		if (published && cache->Read(identity, page, pinned)) {
			if (scan_metrics) {
				++scan_metrics->base_cached_pages;
				scan_metrics->base_cached_bytes += page.stored_length;
			}
		} else {
			payload = allocator.Allocate(page.stored_length);
			{
				ScanReadTimer sample(scan_metrics, &ScanReadMetrics::base_payload_read_ns);
				ReadBase(fs, *metadata->file, payload.get(), page.stored_length, page.offset, options, scan_metrics);
			}
			if (scan_metrics) {
				++scan_metrics->base_gets;
				scan_metrics->base_bytes += page.stored_length;
			}
			sample.payload_bytes = Add(sample.payload_bytes, page.stored_length);
			ScanReadTimer timer(scan_metrics, &ScanReadMetrics::base_payload_auth_ns);
			if (published || !cache || !cache->Matches(page.digest, payload.get(), page.stored_length)) {
				Hash digest;
				if (!hash_provider) {
					hash_provider = GetHashProvider(manager);
				}
				hash_provider->HashBuffer(CryptoHashFunction::SHA256, payload.get(), page.stored_length, digest.data());
				Require(digest == page.digest, "Base page checksum mismatch");
				if (scan_metrics) {
					scan_metrics->base_hashed_bytes += page.stored_length;
				}
				remember = cache != nullptr;
			}
		}
		const auto encoded = pinned.IsValid() ? pinned.Ptr() : payload.get();
		auto bytes = std::string_view(reinterpret_cast<const char *>(encoded), page.stored_length);
		AllocatedData unpacked;
		std::span<uint8_t> raw;
		bool restored = false;
		if (published && cache->PacksIntegers() && PackedPage::Eligible(page, type) &&
		    page.decoded_length <= options.max_page_bytes) {
			auto width = pinned.IsValid() ? PackedPage::Width(pinned, page) : 0;
			if (width && !target && !append_buffer && !retained_owner) {
				ScanReadTimer restore(scan_metrics, &ScanReadMetrics::base_decode_ns);
				const auto src = encoded + PackedPage::Header(page.stored_length) + PackedPage::HEADER_SIZE;
				restored = PackedPage::UnpackAllValid(page, type, src, uint8_t(width), allocator, decoded);
				if (restored && scan_metrics) {
					++scan_metrics->base_packed_hits;
				}
			}
			if (!restored && (width || remember)) {
				auto &scratch = append_buffer ? *append_buffer : unpacked;
				if (!scratch.get()) {
					scratch = allocator.Allocate(page.decoded_length);
				}
				auto dst = scratch.get();
				ScanReadTimer restore(scan_metrics, &ScanReadMetrics::base_decode_ns);
				if (width) {
					auto src = encoded + PackedPage::Header(page.stored_length) + PackedPage::HEADER_SIZE;
					if (scan_metrics) {
						++scan_metrics->base_packed_hits;
					}
					auto mask = page.row_count / 8;
					memcpy(dst, src, mask);
					BitpackingPrimitives::UnPackBuffer<uint64_t>(dst + mask, src + mask, page.row_count,
					                                             uint8_t(width));
				} else {
					DecompressColumnPage(bytes, {dst, page.decoded_length});
				}
				raw = {dst, page.decoded_length};
				bytes = {reinterpret_cast<const char *>(dst), page.decoded_length};
			}
		}
		if (!restored) {
			ScanReadTimer sample(scan_metrics, &ScanReadMetrics::base_decode_ns);
			const ColumnPageView view {StoragePhysicalType(type),
			                           page.row_count,
			                           page.encoding,
			                           raw.empty() ? page.compression : uint8_t(0),
			                           page.null_count,
			                           page.decoded_length,
			                           bytes};
			if (target) {
				ScatterSelectedPageInto(view, allocator, *target, positions, options.max_page_bytes);
			} else if (pinned.IsValid() && !retained_owner && !page.compression &&
			           type.id() == LogicalTypeId::VARCHAR &&
			           page.stored_length > page.row_count * (2ULL * string_t::INLINE_LENGTH + sizeof(uint32_t)) &&
			           (!append_buffer || (slice && !slice->first && slice->count == page.row_count &&
			                               page.row_count >= STANDARD_VECTOR_SIZE / 2 &&
			                               decoded.size() + page.row_count <= STANDARD_VECTOR_SIZE))) {
				DecodePinnedStringPageInto(view, allocator, decoded, options.max_page_bytes, pinned,
				                           bool(append_buffer));
			} else if (append_buffer) {
				std::span<uint8_t> scratch;
				if (view.compression && type.id() != LogicalTypeId::VARCHAR && page.decoded_length) {
					if (!append_buffer->get()) {
						*append_buffer = allocator.Allocate(page.decoded_length);
					}
					scratch = {append_buffer->get(), page.decoded_length};
				}
				AppendColumnPageInto(view, allocator, decoded, scratch, options.max_page_bytes, slice);
			} else {
				DecodeColumnPageInto(view, allocator, decoded, {}, options.max_page_bytes);
			}
		}
		if (remember) {
			cache->Remember(page.digest, payload.get(), page.stored_length, published ? &identity : nullptr, raw);
		}
		if (scan_metrics) {
			++scan_metrics->base_pages_decoded;
			scan_metrics->base_rows_decoded += page.row_count;
		}
		sample.pages_decoded = Add(sample.pages_decoded, 1);
		if (retained_owner) {
			decoded_pages.emplace(page.offset, Vector::Ref(decoded.data[0]));
		}
	}

	std::shared_ptr<const BaseSegmentLayout> layout;
	const std::shared_ptr<const BaseFileMetadata> &metadata;
	FileSystem &fs;
	BufferManager &manager;
	Allocator &allocator;
	const BaseFileRef &reference;
	BaseReadScope scope;
	const vector<BaseColumnSpec> &projection;
	const BaseFileOptions &options;
	const vector<vector<Page>> &columns;
	shared_ptr<EncryptionUtil> hash_provider;
	bool reuse = false;
	idx_t max_read_rows;
	MetadataBudget budget;
	BaseReadMetrics metrics;
	std::shared_ptr<const void> retained_owner;
	std::map<idx_t, Vector> decoded_pages;
};

BaseSegmentReader::BaseSegmentReader(FileSystem &fs, BufferManager &manager, string root, BaseFileRef reference,
                                     BaseReadScope scope, vector<BaseColumnSpec> projection, BaseFileOptions options,
                                     unique_ptr<FileHandle> opened)
    : state(make_uniq<State>(std::make_shared<BaseSegmentLayout>(
                                 std::make_shared<BaseFileMetadata>(fs, manager, std::move(root), std::move(reference),
                                                                    options, UINT64_MAX, std::move(opened)),
                                 scope, std::move(projection), true),
                             true)) {
}
BaseSegmentReader::BaseSegmentReader(std::shared_ptr<const BaseFileMetadata> metadata, BaseReadScope scope,
                                     vector<BaseColumnSpec> projection)
    : state(make_uniq<State>(std::make_shared<BaseSegmentLayout>(std::move(metadata), scope, std::move(projection)),
                             true)) {
}
BaseSegmentReader::BaseSegmentReader(std::shared_ptr<const BaseSegmentLayout> layout, idx_t max_read_rows)
    : state(make_uniq<State>(std::move(layout), false, max_read_rows)) {
	Require(max_read_rows > 0 && max_read_rows <= UINT32_MAX, "Invalid Base read row limit");
}
std::shared_ptr<const BaseSegmentLayout> BaseSegmentReader::Layout() const {
	return state->layout;
}
BaseSegmentReader::~BaseSegmentReader() = default;
std::shared_ptr<const BaseFileMetadata> BaseSegmentReader::Metadata() const {
	return state->metadata;
}
idx_t BaseSegmentReader::LayoutMemoryBytes() const {
	return Add(state->metadata->budget.bytes, state->layout->budget.bytes);
}
void BaseSegmentReader::RetainDecodedPages(std::shared_ptr<const void> owner) {
	Require(owner && !state->retained_owner, "Base source cache requires a single admitted owner");
	state->retained_owner = std::move(owner);
}

void BaseSegmentReader::ReadRange(idx_t first, idx_t count, DataChunk &output,
                                  optional_ptr<ScanReadMetrics> scan_metrics) {
	auto &s = *state;
	const auto row_end = Add(s.scope.first_row, s.scope.row_count, UINT64_MAX - 1);
	Require(first >= s.scope.first_row && first <= row_end && count <= row_end - first && count <= s.max_read_rows,
	        "Base read range exceeds row coverage or batch budget");
	vector<LogicalType> types;
	for (const auto &spec : s.projection) {
		types.push_back(spec.type);
	}
	DataChunk staging;
	auto metrics = s.metrics;
	for (idx_t col = 0; col < s.columns.size(); ++col) {
		const auto &pages = s.columns[col];
		auto cursor = FindBasePage(pages, first);
		const bool transfer =
		    !s.retained_owner && cursor != pages.end() && cursor->first_row == first && cursor->row_count == count;
		DataChunk column;
		if (transfer) {
			s.ReadPage(*cursor, types[col], column, metrics, scan_metrics);
		} else {
			column.Initialize(s.allocator, {types[col]}, MaxValue<idx_t>(count, 1));
			AllocatedData append_buffer;
			for (; cursor != pages.end() && cursor->first_row < first + count; ++cursor) {
				const auto &page = *cursor;
				const auto begin = MaxValue(first, page.first_row);
				const auto end = MinValue(first + count, page.first_row + page.row_count);
				if (begin >= end) {
					continue;
				}
				if (!s.retained_owner) {
					const ColumnPageSlice slice {begin - page.first_row, end - begin};
					s.ReadPage(page, types[col], column, metrics, scan_metrics, &append_buffer, nullptr, {}, slice);
					if (scan_metrics) {
						scan_metrics->base_page_cells_decoded_direct += end - begin;
					}
					continue;
				}
				DataChunk decoded;
				s.ReadPage(page, types[col], decoded, metrics, scan_metrics);
				ScanReadTimer copy_time(scan_metrics, &ScanReadMetrics::base_copy_ns);
				Vector slice(decoded.data[0], begin - page.first_row, end - page.first_row);
				column.data[0].Append(slice, end - begin);
				if (scan_metrics) {
					scan_metrics->base_page_cells_copied += end - begin;
				}
			}
		}
		column.CheckCardinality(count);
		{
			ScanReadTimer transfer_time(scan_metrics, &ScanReadMetrics::base_copy_ns);
			if (col == 0) {
				staging.Move(column);
			} else {
				staging.Fuse(column);
			}
		}
		if (transfer && scan_metrics) {
			scan_metrics->base_page_cells_reused += count;
		}
	}
	if (types.empty()) {
		staging.Initialize(s.allocator, types, MaxValue<idx_t>(count, 1));
		staging.SetChildCardinality(count);
	}
	staging.CheckCardinality(count);
	metrics.rows_returned = Add(metrics.rows_returned, count);
	output.Move(staging);
	s.metrics = metrics;
}

void BaseSegmentReader::ReadSelected(std::span<const uint32_t> rows, DataChunk &output,
                                     optional_ptr<ScanReadMetrics> scan_metrics) {
	auto &s = *state;
	Require(rows.size() <= s.max_read_rows, "Base selection exceeds its row budget");
	const auto end = Add(s.scope.first_row, s.scope.row_count);
	for (auto row : rows) {
		Require(row >= s.scope.first_row && row < end, "Base selected row is outside coverage");
	}
	const bool range_bounds = !rows.empty() && idx_t(rows.back()) == idx_t(rows.front()) + rows.size() - 1;
	if (range_bounds && std::adjacent_find(rows.begin(), rows.end(), [](uint32_t left, uint32_t right) {
		                    return idx_t(right) != idx_t(left) + 1;
	                    }) == rows.end()) {
		ReadRange(rows.front(), rows.size(), output, scan_metrics);
		return;
	}
	MetadataBudget scratch(s.manager, Add(1024, rows.size() * 128, idx_t(INT64_MAX)));
	vector<LogicalType> types;
	for (const auto &column : s.projection) {
		types.push_back(column.type);
	}
	DataChunk staging;
	staging.Initialize(s.allocator, types, MaxValue<idx_t>(rows.size(), 1));
	for (auto &column : staging.data) {
		FlatVector::SetSize(column, rows.size());
	}
	auto metrics = s.metrics;
	const bool ordered = std::is_sorted(rows.begin(), rows.end());
	vector<ColumnScatterPosition> run;
	if (ordered) {
		run.reserve(rows.size());
	}
	for (idx_t column = 0; column < s.columns.size(); ++column) {
		const auto &pages = s.columns[column];
		auto read_selected_page = [&](idx_t index, const vector<ColumnScatterPosition> &positions) {
			DataChunk decoded;
			if (!s.retained_owner && (types[column] == LogicalType::BIGINT || types[column] == LogicalType::DOUBLE ||
			                          types[column] == LogicalType::VARCHAR)) {
				s.ReadPage(pages[index], types[column], decoded, metrics, scan_metrics, nullptr, &staging.data[column],
				           positions);
				if (scan_metrics) {
					scan_metrics->base_page_cells_decoded_direct += positions.size();
				}
				return;
			}
			s.ReadPage(pages[index], types[column], decoded, metrics, scan_metrics);
			ScanReadTimer copy_time(scan_metrics, &ScanReadMetrics::base_copy_ns);
			ScatterStorageColumn(decoded.data[0], positions, staging.data[column]);
			if (scan_metrics) {
				scan_metrics->base_page_cells_copied += positions.size();
			}
		};
		std::map<idx_t, vector<ColumnScatterPosition>> selected;
		for (idx_t probe = 0; probe < rows.size();) {
			idx_t index;
			{
				ScanReadTimer plan_time(scan_metrics, &ScanReadMetrics::base_selection_plan_ns);
				if (scan_metrics) {
					++scan_metrics->base_selection_page_probes;
				}
				const auto page = FindBasePage(pages, rows[probe]);
				Require(page != pages.end() && rows[probe] >= page->first_row, "Base selected row has no page");
				index = idx_t(page - pages.begin());
				auto &positions = ordered ? run : selected[index];
				const auto page_end = page->first_row + page->row_count;
				do {
					positions.push_back({rows[probe] - page->first_row, probe});
					++probe;
				} while (probe < rows.size() && rows[probe] >= page->first_row && rows[probe] < page_end);
			}
			// Ordered probes cannot revisit a page, even when the same row occurs more than once.
			if (ordered) {
				read_selected_page(index, run);
				run.clear();
			}
		}
		for (const auto &entry : selected) {
			read_selected_page(entry.first, entry.second);
		}
	}
	staging.SetChildCardinality(rows.size());
	metrics.rows_returned = Add(metrics.rows_returned, rows.size());
	output.Move(staging);
	s.metrics = metrics;
}

idx_t BaseSegmentReader::LogicalPageBytes(uint32_t column_id, idx_t first, idx_t count) const {
	const auto &s = *state;
	const auto column = std::find_if(s.projection.begin(), s.projection.end(),
	                                 [&](const BaseColumnSpec &spec) { return spec.column_id == column_id; });
	Require(column != s.projection.end() && count > 0, "Logical Base page is not projected or is empty");
	const auto end = Add(first, count);
	const auto &pages = s.columns[column - s.projection.begin()];
	const bool variable = column->type == LogicalType::VARCHAR;
	idx_t size = Add(64, count / 8 + (count % 8 != 0));
	if (variable) {
		size = Add(size, 4);
	}
	idx_t next = first;
	for (auto cursor = FindBasePage(pages, first); cursor != pages.end(); ++cursor) {
		const auto &page = *cursor;
		if (page.first_row >= end) {
			break;
		}
		Require(page.first_row == next && page.row_count <= end - next,
		        "Logical Base page is not aligned with its physical pages");
		const auto validity = page.row_count / 8 + (page.row_count % 8 != 0);
		const auto overhead = validity + (variable ? 4 : 0);
		Require(page.decoded_length >= overhead, "Invalid decoded Base page length");
		size = Add(size, page.decoded_length - overhead);
		next += page.row_count;
	}
	Require(next == end, "Logical Base page is missing physical rows");
	return size;
}

idx_t BaseSegmentReader::RowCount() const {
	return state->scope.row_count;
}
idx_t BaseSegmentReader::EncodedScopeBytes() const {
	const auto &s = *state;
	auto bytes = Add(s.metadata->metadata_bytes, s.layout->directory_bytes, s.reference.file_size);
	for (const auto &column : s.columns) {
		for (const auto &page : column) {
			bytes = Add(bytes, page.stored_length, s.reference.file_size);
		}
	}
	return bytes;
}

const BaseReadMetrics &BaseSegmentReader::Metrics() const {
	return state->metrics;
}

} // namespace rocks_storage
} // namespace duckdb
