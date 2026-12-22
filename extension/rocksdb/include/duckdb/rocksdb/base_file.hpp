#pragma once

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/rocksdb/storage_contracts.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include <memory>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>

namespace rocksdb {
class RateLimiter;
}

namespace duckdb {
namespace rocks_storage {

enum class BaseFileLevel : uint8_t { L0, L1 };

struct BaseColumnSpec {
	uint32_t column_id;
	LogicalType type;
};

struct BaseFileLayout {
	CatalogId catalog_id;
	TableId table_id;
	ObjectId object_id;
	SchemaVersion schema_version;
	RowGroupId row_group_id;
	idx_t first_row = 0;
};

class VerifiedBasePages;
std::shared_ptr<VerifiedBasePages> CreateVerifiedBasePages(BufferManager &manager, bool read_only = false);

struct BaseFileOptions {
	idx_t page_rows = STANDARD_VECTOR_SIZE;
	idx_t max_page_bytes = 4 * 1024 * 1024;
	idx_t max_metadata_bytes = 4 * 1024 * 1024;
	idx_t max_read_rows = STANDARD_VECTOR_SIZE;
	idx_t max_file_bytes = idx_t(INT64_MAX);
	bool compress_pages = true;
	std::shared_ptr<rocksdb::RateLimiter> rate_limiter;
	std::shared_ptr<VerifiedBasePages> verified_pages;
	// Set only when opening a published, immutable file in its storage domain.
	CommitVersion published_version = 0;
	// Runs after the exclusive file header is synced, before any user payload is written.
	std::function<std::shared_ptr<const void>(const BaseFileRef &, std::string_view)> register_creation;
};

struct BaseReadScope {
	RowGroupId row_group_id;
	idx_t row_count;
	idx_t first_row = 0;
};

struct BaseReadMetrics {
	uint64_t metadata_bytes = 0;
	uint64_t payload_bytes = 0;
	uint64_t directories_read = 0;
	uint64_t pages_decoded = 0;
	uint64_t rows_returned = 0;
};

struct BaseFileFragmentation {
	uint64_t file_bytes = 0, live_bytes = 0, dead_bytes = 0;
	uint64_t physical_groups = 0, live_groups = 0, reference_count = 0, input_bytes = 0;
	BaseReadMetrics metrics;
};

// The filesystem and database must outlive prepared files and readers.
class PreparedBaseFile {
public:
	PreparedBaseFile(PreparedBaseFile &&) noexcept;
	PreparedBaseFile &operator=(PreparedBaseFile &&) noexcept;
	~PreparedBaseFile();
	const BaseFileRef &Reference() const;
	BaseFileLevel Level() const;
	// Called only when a durable commit owns, or may own, this file.
	void Retain() noexcept;

private:
	friend class BaseSegmentWriter;
	struct State;
	explicit PreparedBaseFile(unique_ptr<State> state);
	unique_ptr<State> state;
};

class BaseSegmentWriter {
public:
	BaseSegmentWriter(FileSystem &fs, BufferManager &manager, string catalog_root, BaseFileLayout layout,
	                  vector<BaseColumnSpec> columns, BaseFileOptions options = {},
	                  BaseFileLevel level = BaseFileLevel::L0);
	~BaseSegmentWriter();
	void Append(const DataChunk &input);
	// Close the current group before appending a distinct immutable group to this file.
	void StartRowGroup(RowGroupId group, vector<BaseColumnSpec> columns, idx_t first_row = 0);
	bool CanStartRowGroup(idx_t columns, idx_t pages) const;
	idx_t SizeIfFinished() const;
	static idx_t RowGroupMetadataBytes(idx_t columns, idx_t pages);
	PreparedBaseFile Finish();

private:
	struct State;
	unique_ptr<State> state;
};

// Authenticate an owned output; only an open reporting a missing file returns false.
bool ValidateUnpublishedBaseFile(FileSystem &fs, BufferManager &manager, const string &catalog_root,
                                 const BaseFileRef &identity, std::string_view expected_header,
                                 BaseFileOptions options = {});

struct ScanReadMetrics;
struct BaseFileMetadata;
struct BaseSegmentLayout;

class BaseFileRowGroupCursor {
public:
	~BaseFileRowGroupCursor();
	std::optional<RowGroupId> Next();
	const BaseReadMetrics &Metrics() const;

private:
	friend class StorageSnapshot;
	struct State;
	BaseFileRowGroupCursor(FileSystem &fs, BufferManager &manager, string root, BaseFileRef reference,
	                       BaseFileOptions options, std::stop_token stop, std::shared_ptr<const void> owner,
	                       uint64_t max_input_bytes = UINT64_MAX);
	BaseFileFragmentation Inspect(uint32_t max_groups, uint64_t max_input_bytes,
	                              const std::function<uint64_t(RowGroupId, uint64_t &)> &references);
	unique_ptr<State> state;
};

class BaseSegmentReader {
public:
	BaseSegmentReader(FileSystem &fs, BufferManager &manager, string catalog_root, BaseFileRef reference,
	                  BaseReadScope scope, vector<BaseColumnSpec> projection, BaseFileOptions options = {},
	                  unique_ptr<FileHandle> opened = nullptr);
	BaseSegmentReader(std::shared_ptr<const BaseFileMetadata> metadata, BaseReadScope scope,
	                  vector<BaseColumnSpec> projection);
	~BaseSegmentReader();
	std::shared_ptr<const BaseFileMetadata> Metadata() const;
	// Share authenticated directories, keeping mutable read state and limits local.
	BaseSegmentReader(std::shared_ptr<const BaseSegmentLayout> layout, idx_t max_read_rows);
	std::shared_ptr<const BaseSegmentLayout> Layout() const;
	idx_t LayoutMemoryBytes() const;
	void ReadRange(idx_t first_row, idx_t count, DataChunk &output,
	               optional_ptr<ScanReadMetrics> scan_metrics = nullptr);
	void ReadSelected(std::span<const uint32_t> row_ordinals, DataChunk &output,
	                  optional_ptr<ScanReadMetrics> scan_metrics = nullptr);
	// Retain validated physical sources within an already admitted logical-page workspace.
	void RetainDecodedPages(std::shared_ptr<const void> owner);
	idx_t RowCount() const;
	// Reconstruct the original 64-byte-header page length from projected metadata.
	idx_t LogicalPageBytes(uint32_t column_id, idx_t first_row, idx_t count) const;
	// Cold input footprint: authenticated root, selected directories and encoded pages, without payload reads.
	idx_t EncodedScopeBytes() const;
	const BaseReadMetrics &Metrics() const;

private:
	struct State;
	unique_ptr<State> state;
};

} // namespace rocks_storage
} // namespace duckdb
