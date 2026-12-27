#include "storage_domain_internal.hpp"
#include "sparse_delete_waits.hpp"
#include "mbedtls_wrapper.hpp"
#include <random>
#include "duckdb/rocksdb/column_page_codec.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/common/profiler.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include <array>
#include <numeric>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace duckdb {
namespace rocks_storage {
namespace domain_detail {
string SnapshotCore::PositionProof(TableId table, const RowLocation &location) const {
	std::call_once(position_init, [&] {
		std::random_device source;
		for (auto &byte : position_secret) {
			byte = char(source() & 255);
		}
	});
	const auto message = EncodeRowIdentity({domain->catalog, table, {}}) + EncodeRowLocation(location);
	string proof(POSITION_PROOF_BYTES, '\0');
	duckdb_mbedtls::MbedTlsWrapper::Hmac256(position_secret.data(), position_secret.size(), message.data(),
	                                        message.size(), proof.data());
	return proof;
}
idx_t ReadMetadataBytesPerRow(const StorageOptions &options, const StorageTableDefinition &table,
                              std::span<const uint32_t> columns, bool include_targets) {
	idx_t column_count = columns.size();
	if (include_targets && table.primary_key_column &&
	    std::find(columns.begin(), columns.end(), table.primary_key_column) == columns.end()) {
		++column_count;
	}
	const idx_t overhead = include_targets ? 256 : 128;
	Require(column_count <= (options.max_metadata_bytes - MinValue(overhead, options.max_metadata_bytes)) / 96,
	        "Storage read projection exceeds metadata budget");
	return Add(overhead, column_count * 96, options.max_metadata_bytes);
}

static idx_t OwnedSliceBytes(rocksdb::PinnableSlice &value) {
	return value.IsPinned() ? 0 : value.GetSelf()->capacity() + 1;
}

class StorageBaseReader {
public:
	StorageBaseReader(const SnapshotCore &snapshot, TabletId tablet, const BaseEntry &entry,
	                  vector<BaseColumnSpec> projection, BaseFileOptions options,
	                  unique_ptr<FileHandle> opened = nullptr)
	    : snapshot(snapshot), tablet(tablet), entry(entry), projection(std::move(projection)),
	      options(std::move(options)) {
		Require(entry.pending || !entry.pending_data, "External Base cannot own private pending pages");
		if (!entry.pending) {
			const bool committed =
			    entry.commit_version && entry.commit_version <= snapshot.descriptor.commit_version && !entry.prepared;
			this->options.published_version = committed ? entry.commit_version : 0;
			auto layout =
			    committed ? snapshot.BaseLayout(tablet, entry.reference, entry.scope, this->projection, this->options)
			              : nullptr;
			if (layout) {
				file = make_uniq<BaseSegmentReader>(std::move(layout), this->options.max_read_rows);
			} else {
				file = make_uniq<BaseSegmentReader>(snapshot.domain->fs, snapshot.domain->manager,
				                                    snapshot.domain->root, entry.reference, entry.scope,
				                                    this->projection, this->options, std::move(opened));
				if (committed) {
					snapshot.RememberBaseLayout(tablet, entry.reference, entry.scope, this->projection, this->options,
					                            file->Layout(), file->LayoutMemoryBytes());
				}
			}
		} else {
			// Pending records retain the original envelope; file page limits cover only its values.
			this->options.max_page_bytes = Add(this->options.max_page_bytes, 64, UINT64_MAX);
			Require(entry.scope.row_count > 0 && entry.scope.row_count <= UINT32_MAX, "Invalid pending Base row count");
			for (const auto &column : this->projection) {
				const auto &page = Page(column.column_id);
				Require(page.bytes <= this->options.max_page_bytes, "Pending Base page exceeds byte limit");
			}
		}
	}
	void RetainDecodedPages(std::shared_ptr<const void> owner) {
		if (file) {
			file->RetainDecodedPages(std::move(owner));
		} else {
			retained = std::move(owner);
		}
	}
	const BaseReadMetrics &Metrics() const {
		return file ? file->Metrics() : metrics;
	}
	bool HasOriginalDirectoryProof(const StorageTableInfo &table, const StorageRowGroupInfo &group,
	                               optional_ptr<ScanReadMetrics> scan) const {
		return file && snapshot.HasOriginalDirectoryProof(tablet, entry, *file->Layout(), table, group, scan);
	}
	void RememberOriginalDirectoryProof(const StorageTableInfo &table, const StorageRowGroupInfo &group,
	                                    optional_ptr<ScanReadMetrics> scan) const {
		if (file) {
			snapshot.RememberOriginalDirectoryProof(tablet, entry, *file->Layout(), table, group, scan);
		}
	}
	idx_t EncodedScopeBytes() const {
		if (file) {
			return file->EncodedScopeBytes();
		}
		idx_t bytes = EncodeBaseSource(entry).size();
		for (const auto &column : projection) {
			bytes = Add(bytes, Page(column.column_id).bytes, UINT64_MAX);
			bytes = Add(bytes,
			            PendingBaseKey(entry.Catalog(), entry.Table(), tablet, entry.scope.row_group_id, entry.Object(),
			                           column.column_id)
			                .size(),
			            UINT64_MAX);
		}
		return bytes;
	}
	idx_t LogicalPageBytes(uint32_t column, idx_t first, idx_t count) const {
		if (file) {
			return file->LogicalPageBytes(column, first, count);
		}
		Require(first == entry.scope.first_row && count == entry.scope.row_count, "Invalid pending Base logical page");
		return Page(column).bytes;
	}
	bool MatchesOriginalPage(uint32_t column, uint32_t ordinal, uint32_t page) const {
		return file || (Page(column).column_ordinal == ordinal && Page(column).page_ordinal == page);
	}
	void ReadRange(idx_t first, idx_t count, DataChunk &output, optional_ptr<ScanReadMetrics> scan = nullptr) {
		if (file) {
			file->ReadRange(first, count, output, scan);
			return;
		}
		Read(first, count, {}, output, scan);
	}
	void ReadSelected(std::span<const uint32_t> rows, DataChunk &output, optional_ptr<ScanReadMetrics> scan = nullptr) {
		if (file) {
			file->ReadSelected(rows, output, scan);
			return;
		}
		Read(entry.scope.first_row, rows.size(), rows, output, scan);
	}

private:
	const PendingBaseRef::Page &Page(uint32_t column) const {
		for (const auto &page : entry.pending->pages) {
			if (page.column_id == column) {
				return page;
			}
		}
		throw InvalidInputException("Pending Base projection has no page");
	}
	void DecodePage(const BaseColumnSpec &column, BaseReadMetrics &sample, optional_ptr<ScanReadMetrics> scan,
	                DataChunk &values) {
		const auto &page = Page(column.column_id);
		// Keep the charge until the slice has released its owned copy.
		Reservation encoded(snapshot.domain->manager, 0);
		rocksdb::PinnableSlice value;
		std::string_view bytes;
		if (entry.pending_data) {
			Require(entry.pending_data->PageCount() == entry.pending->pages.size(),
			        "Private pending page count differs from its directory");
			bytes = entry.pending_data->Page(idx_t(&page - entry.pending->pages.data()));
		} else {
			const auto key = PendingBaseKey(entry.Catalog(), entry.Table(), tablet, entry.scope.row_group_id,
			                                entry.Object(), column.column_id);
			if (scan) {
				++scan->base_gets;
			}
			const auto status = [&] {
				ScanReadTimer sample(scan, &ScanReadMetrics::base_payload_read_ns);
				return snapshot.domain->db->Get(snapshot.Reads(), snapshot.domain->db->DefaultColumnFamily(), key,
				                                &value);
			}();
			Require(!status.IsNotFound(), "Committed pending Base page is missing");
			CheckRead(status);
			encoded.Resize(OwnedSliceBytes(value));
			bytes = value.ToStringView();
		}
		Require(bytes.size() == page.bytes, "Pending Base page length differs from its directory");
		const auto view = [&] {
			ScanReadTimer sample(scan, &ScanReadMetrics::base_payload_auth_ns);
			return ReadOriginalColumnPage(bytes, uint32_t(entry.scope.row_group_id), page.column_ordinal,
			                              page.page_ordinal, uint32_t(entry.scope.row_count), options.max_page_bytes);
		}();
		Require(StorageLogicalType(view.physical_type) == column.type,
		        "Pending Base type differs from physical schema");
		{
			ScanReadTimer sample(scan, &ScanReadMetrics::base_decode_ns);
			DecodeColumnPageInto(view, snapshot.domain->manager.GetBufferAllocator(), values, {},
			                     options.max_page_bytes);
		}
		if (!entry.pending_data) {
			sample.payload_bytes = Add(sample.payload_bytes, page.bytes, UINT64_MAX);
		}
		++sample.pages_decoded;
		if (scan) {
			if (!entry.pending_data) {
				scan->base_bytes += page.bytes;
			}
			++scan->base_pages_decoded;
			scan->base_rows_decoded += entry.scope.row_count;
		}
	}
	Vector Decode(const BaseColumnSpec &column, BaseReadMetrics &sample, optional_ptr<ScanReadMetrics> scan) {
		const auto found = decoded.find(column.column_id);
		if (found != decoded.end()) {
			return Vector::Ref(found->second);
		}
		DataChunk values;
		DecodePage(column, sample, scan, values);
		if (retained) {
			decoded.emplace(column.column_id, Vector::Ref(values.data[0]));
		}
		return Vector::Ref(values.data[0]);
	}
	void Read(idx_t first, idx_t count, std::span<const uint32_t> selected, DataChunk &output,
	          optional_ptr<ScanReadMetrics> scan) {
		Require(count <= options.max_read_rows && first >= entry.scope.first_row,
		        "Pending Base read exceeds row budget");
		const auto end = Add(entry.scope.first_row, entry.scope.row_count, UINT64_MAX - 1);
		if (selected.empty()) {
			Require(first <= end && count <= end - first, "Pending Base read exceeds coverage");
		} else {
			for (auto row : selected) {
				Require(row >= entry.scope.first_row && row < end, "Pending Base selected row exceeds coverage");
			}
		}
		const bool transfer = !retained && selected.empty() && count == entry.scope.row_count;
		DataChunk staging;
		if (!transfer || projection.empty()) {
			vector<LogicalType> types;
			for (const auto &column : projection) {
				types.push_back(column.type);
			}
			staging.Initialize(snapshot.domain->manager.GetBufferAllocator(), types, MaxValue<idx_t>(count, 1));
		}
		auto sample = metrics;
		for (idx_t column = 0; column < projection.size(); ++column) {
			if (transfer) {
				DataChunk values;
				DecodePage(projection[column], sample, scan, values);
				ScanReadTimer copy_time(scan, &ScanReadMetrics::base_copy_ns);
				if (column == 0) {
					staging.Move(values);
				} else {
					staging.Fuse(values);
				}
				if (scan) {
					scan->base_page_cells_reused += count;
				}
				continue;
			}
			if (count == 0) {
				FlatVector::SetSize(staging.data[column], 0);
				continue;
			}
			auto values = Decode(projection[column], sample, scan);
			ScanReadTimer copy_time(scan, &ScanReadMetrics::base_copy_ns);
			if (selected.empty()) {
				Vector slice(values, first - entry.scope.first_row, first - entry.scope.first_row + count);
				staging.data[column].Append(slice, count);
			} else {
				FlatVector::SetSize(staging.data[column], count);
				vector<ColumnScatterPosition> positions;
				for (idx_t slot = 0; slot < selected.size(); ++slot) {
					positions.push_back({selected[slot] - entry.scope.first_row, slot});
				}
				ScatterStorageColumn(values, positions, staging.data[column]);
			}
		}
		if (projection.empty()) {
			staging.SetChildCardinality(count);
		}
		staging.CheckCardinality(count);
		sample.rows_returned = Add(sample.rows_returned, count, UINT64_MAX);
		output.Move(staging);
		metrics = sample;
	}
	const SnapshotCore &snapshot;
	TabletId tablet;
	BaseEntry entry;
	vector<BaseColumnSpec> projection;
	BaseFileOptions options;
	unique_ptr<BaseSegmentReader> file;
	BaseReadMetrics metrics;
	std::shared_ptr<const void> retained;
	std::map<uint32_t, Vector> decoded;
};

struct ReadDataCache::State {
	struct Delta {
		string encoded;
		std::optional<DeltaRecordView> record;
		unique_ptr<Vector> decoded;
		std::map<uint32_t, idx_t> indexes;
	};
	explicit State(std::shared_ptr<const void> owner, bool index_rows)
	    : owner(std::move(owner)), index_rows(index_rows) {
	}
	std::shared_ptr<const void> owner;
	bool index_rows;
	StorageReadMetrics preflight_metrics;
	optional_ptr<const SnapshotCore> snapshot;
	optional_ptr<const MetadataChanges> overlay;
	TableId table = 0;
	TabletId tablet = 0;
	RowGroupId group = 0;
	idx_t first = 0, count = 0;
	vector<uint32_t> columns;
	bool targets = false;
	std::optional<TabletMetadata> policy;
	std::map<ObjectId, unique_ptr<StorageBaseReader>> bases;
	std::map<string, unique_ptr<Delta>> deltas;
};
ReadDataCache::ReadDataCache(std::shared_ptr<const void> owner, bool index_rows)
    : state(make_uniq<State>(std::move(owner), index_rows)) {
	Require(bool(state->owner), "Prepared read page requires an admitted owner");
}
ReadDataCache::~ReadDataCache() = default;

namespace {

uint64_t OriginalPageBytes(const DataChunk &input, const TabletMetadata &policy, vector<uint32_t> &sizes) {
	Require(policy.page_max_bytes >= 64, "Original column page header exceeds page limit");
	uint64_t bytes = 0;
	for (idx_t column = 0; column < input.ColumnCount(); ++column) {
		const auto page_bytes =
		    64 + ColumnPageDecodedSize(input.data[column], 0, input.size(), policy.page_max_bytes - 64);
		bytes = Add(bytes, page_bytes, UINT64_MAX);
		sizes.push_back(uint32_t(page_bytes));
	}
	return bytes;
}

const StorageColumn &Column(const StorageTableInfo &table, uint32_t id) {
	for (const auto &column : table.definition.columns) {
		if (column.column_id == id) {
			return column;
		}
	}
	throw InvalidInputException("Unknown storage column ID");
}

template <class T>
idx_t PrimaryKeySize(const T &value) {
	if constexpr (std::is_same<T, string_t>::value) {
		return EncodedPrimaryKeySize(std::string_view(value.GetData(), value.GetSize()));
	} else {
		return EncodedPrimaryKeySize(value);
	}
}
template <class T>
idx_t PrimaryKeyBytes(const Vector &input, idx_t limit, idx_t key_limit) {
	Require(input.size() <= limit / sizeof(string), "Primary key vector exceeds its byte budget");
	idx_t bytes = input.size() * sizeof(string);
	auto values = input.Values<T>();
	if constexpr (std::is_same<T, int64_t>::value) {
		if (input.size() && !values.CanHaveNull()) {
			const auto size = PrimaryKeySize(int64_t(0));
			Require(size <= key_limit, "Primary target exceeds the metadata read budget");
			Require(size > 0 && input.size() <= (limit - bytes) / size, "Storage resource budget exceeded");
			return bytes + input.size() * size;
		}
	}
	for (auto entry : values) {
		Require(entry.IsValid(), "Storage primary key cannot be NULL");
		const auto size = PrimaryKeySize(entry.GetValue());
		Require(size <= key_limit, "Primary target exceeds the metadata read budget");
		bytes = Add(bytes, size, limit);
	}
	return bytes;
}

template <class T>
void CheckTargetCapacity(const Vector &primary, const SelectionVector &active, idx_t count, idx_t bytes_per_row,
                         idx_t limit) {
	auto values = primary.Values<T>();
	if constexpr (std::is_same<T, int64_t>::value) {
		if (count && primary.size() == count && !values.CanHaveNull()) {
			// A complete selection contains every physical slot in order.
			const auto size = PrimaryKeySize(int64_t(0));
			Require(size <= limit && sizeof(string) <= limit - size, "Primary target exceeds the metadata read budget");
			const auto payload = sizeof(string) + size;
			Require(bytes_per_row <= limit - payload, "Primary target exceeds the metadata read budget");
			const auto prefix = limit / (bytes_per_row + payload);
			if (prefix < count) {
				throw StorageReadCapacityException(prefix);
			}
			return;
		}
	}
	idx_t used = 0;
	idx_t selected = 0;
	for (idx_t slot = 0; slot < count; ++slot) {
		idx_t payload = 0;
		if (selected < primary.size() && active.get_index(selected) == slot) {
			const auto entry = values[selected++];
			Require(entry.IsValid(), "Storage primary key cannot be NULL");
			const auto size = PrimaryKeySize(entry.GetValue());
			Require(size <= limit && sizeof(string) <= limit - size, "Primary target exceeds the metadata read budget");
			payload = sizeof(string) + size;
		}
		if (bytes_per_row > limit - used || payload > limit - used - bytes_per_row) {
			Require(slot != 0, "Primary target exceeds the metadata read budget");
			throw StorageReadCapacityException(slot);
		}
		used += bytes_per_row + payload;
	}
}
idx_t PrimaryKeyBytes(const Vector &input, idx_t limit, idx_t key_limit) {
	if (input.GetType() == LogicalType::BIGINT) {
		return PrimaryKeyBytes<int64_t>(input, limit, key_limit);
	}
	Require(input.GetType() == LogicalType::VARCHAR, "Unsupported storage primary key type");
	return PrimaryKeyBytes<string_t>(input, limit, key_limit);
}
template <class T, class CONSUMER>
void EncodeValidatedPrimaryKeys(const Vector &input, CONSUMER &&consume,
                                optional_ptr<StorageWriteMetrics> metrics = nullptr) {
	auto values = input.Values<T>();
	for (auto entry : values) {
		string encoded;
		if constexpr (std::is_same<T, string_t>::value) {
			const auto value = entry.GetValue();
			encoded = EncodePrimaryKey(std::string_view(value.GetData(), value.GetSize()));
		} else {
			encoded = EncodePrimaryKey(entry.GetValue());
		}
		if (metrics) {
			metrics->primary_key_encoded_bytes += encoded.size();
		}
		consume(std::move(encoded));
	}
}
// Call after PrimaryKeyBytes validates the same input and before changing its selection.
vector<string> CollectValidatedPrimaryKeys(const Vector &input, optional_ptr<StorageWriteMetrics> metrics = nullptr) {
	vector<string> result;
	result.reserve(input.size());
	auto append = [&](string &&key) {
		result.push_back(std::move(key));
	};
	if (input.GetType() == LogicalType::BIGINT) {
		EncodeValidatedPrimaryKeys<int64_t>(input, append, metrics);
	} else {
		D_ASSERT(input.GetType() == LogicalType::VARCHAR);
		EncodeValidatedPrimaryKeys<string_t>(input, append, metrics);
	}
	return result;
}

using Order = std::tuple<uint64_t, uint32_t, uint32_t>;

Order BaseOrder(const BaseEntry &entry) {
	return {entry.commit_version ? entry.commit_version : UINT64_MAX - 1, entry.statement_ordinal, entry.piece_ordinal};
}

bool BaseCoversRows(const BaseEntry &entry, idx_t first, idx_t count) {
	return first >= entry.scope.first_row && first - entry.scope.first_row <= entry.scope.row_count &&
	       count <= entry.scope.row_count - (first - entry.scope.first_row);
}

void CheckBaseCoverage(const StorageRowGroupInfo &group, const StorageTableDefinition &schema,
                       std::span<const uint32_t> columns, idx_t first, idx_t count,
                       std::span<const BaseEntry> committed, std::span<const BaseEntry> private_bases = {},
                       optional_ptr<ScanReadMetrics> metrics = nullptr) {
	ScanReadTimer coverage_time(metrics, &ScanReadMetrics::read_coverage_ns);
	if (metrics) {
		++metrics->base_coverage_checks;
	}
	if (!count) {
		return;
	}
	// Validated directory entries are ordered by page set, with aligned column ranges.
	auto cursor = group.pages.begin();
	if (first && group.page_set_count > 1) {
		cursor = std::lower_bound(cursor, group.pages.end(), first, [&](const StoragePageEntry &page, idx_t row) {
			if (metrics) {
				++metrics->base_coverage_pages_examined;
			}
			return uint64_t(page.first_row_ordinal) + page.row_count <= row;
		});
	}
	for (; cursor != group.pages.end(); ++cursor) {
		const auto &page = *cursor;
		if (metrics) {
			++metrics->base_coverage_pages_examined;
		}
		if (page.first_row_ordinal >= first + count) {
			break;
		}
		if (uint64_t(page.first_row_ordinal) + page.row_count <= first) {
			continue;
		}
		const auto column = schema.columns[page.column_id].column_id;
		if (columns.empty() ? page.column_id != 0
		                    : std::find(columns.begin(), columns.end(), column) == columns.end()) {
			continue;
		}
		bool present = false;
		for (const auto entries : {committed, private_bases}) {
			present = present || std::any_of(entries.begin(), entries.end(), [&](const BaseEntry &entry) {
				          if (metrics) {
					          ++metrics->base_coverage_entries_examined;
				          }
				          return BaseCoversRows(entry, page.first_row_ordinal, page.row_count) &&
				                 std::binary_search(entry.columns.begin(), entry.columns.end(), column);
			          });
		}
		Require(present, "Original page directory has no matching Base column");
	}
}

void CheckBasePageDirectory(const StorageBaseReader &reader, const StorageRowGroupInfo &group,
                            const StorageTableDefinition &schema, const BaseEntry &entry, uint32_t column,
                            std::span<const BaseEntry> committed, std::span<const BaseEntry> private_bases = {},
                            optional_ptr<ScanReadMetrics> metrics = nullptr) {
	ScanReadTimer sample(metrics, &ScanReadMetrics::base_directory_validation_ns);
	if (metrics) {
		++metrics->base_directory_validations;
	}
	const auto physical = std::find_if(schema.columns.begin(), schema.columns.end(),
	                                   [&](const StorageColumn &spec) { return spec.column_id == column; });
	Require(physical != schema.columns.end(), "Unknown Base column in original page directory");
	auto cursor =
	    std::lower_bound(group.pages.begin(), group.pages.end(), entry.scope.first_row,
	                     [](const StoragePageEntry &page, idx_t row) { return page.first_row_ordinal < row; });
	const auto end = Add(entry.scope.first_row, entry.scope.row_count, UINT64_MAX - 1);
	idx_t next = entry.scope.first_row;
	for (; cursor != group.pages.end() && cursor->first_row_ordinal < end; ++cursor) {
		if (metrics) {
			++metrics->base_directory_entries_examined;
		}
		if (cursor->column_id != 0) {
			continue;
		}
		Require(cursor->first_row_ordinal == next && cursor->row_count <= end - next,
		        "Base row coverage differs from its original page directory");
		next += cursor->row_count;
		bool superseded = false;
		for (const auto entries : {committed, private_bases}) {
			superseded = superseded || std::any_of(entries.begin(), entries.end(), [&](const BaseEntry &other) {
				             return BaseCoversRows(other, cursor->first_row_ordinal, cursor->row_count) &&
				                    std::binary_search(other.columns.begin(), other.columns.end(), column) &&
				                    BaseOrder(other) > BaseOrder(entry);
			             });
		}
		if (!superseded) {
			const auto page = migration::codec::FindGroupPage(group, uint32_t(physical - schema.columns.begin()),
			                                                  cursor->page_ordinal);
			Require(page && reader.MatchesOriginalPage(column, page->column_id, page->page_ordinal) &&
			            reader.LogicalPageBytes(column, cursor->first_row_ordinal, cursor->row_count) ==
			                page->page_bytes,
			        "Base page encoded length differs from its original directory");
		}
	}
	Require(next == end, "Base row coverage differs from its original page directory");
}

template <class CALLBACK>
void VisitRange(const SnapshotCore &snapshot, const MetadataChanges *overlay, const StorageTableInfo &table,
                TabletId tablet, const StorageRowGroupInfo &row_group, uint32_t column, uint64_t range,
                KeyDomain domain, idx_t page_limit, StorageReadMetrics &metrics, CALLBACK &&callback,
                const std::function<void(idx_t)> &before_decode = {},
                optional_ptr<ReadDataCache::State> cache = nullptr,
                optional_ptr<ScanReadMetrics> scan_metrics = nullptr, bool charge_hit = false) {
	const auto schema_column = std::find_if(table.definition.columns.begin(), table.definition.columns.end(),
	                                        [&](const StorageColumn &value) { return value.column_id == column; });
	Require(schema_column != table.definition.columns.end(), "Unknown Delta column");
	const auto ordinal = uint32_t(schema_column - table.definition.columns.begin());
	const DeltaKey key {{domain, snapshot.domain->catalog, table.table_id, tablet},
	                    row_group.row_group_id,
	                    ordinal,
	                    range,
	                    table.definition.primary_key_column != 0};
	const auto encoded_key = EncodeDeltaKey(key);
	if (cache) {
		const auto found = cache->deltas.find(encoded_key);
		if (found != cache->deltas.end()) {
			if (found->second->record) {
				if (charge_hit) {
					before_decode(found->second->encoded.size());
				}
				callback(*found->second->record, found->second.get());
			}
			return;
		}
	}
	++metrics.delta_ranges;
	auto missing = [&]() {
		if (cache) {
			cache->deltas.emplace(encoded_key, make_uniq<ReadDataCache::State::Delta>());
		}
	};
	if (domain == KeyDomain::DELTA && (!overlay || (overlay->deltas.empty() && overlay->compactions.empty())) &&
	    snapshot.HasEmptyDeltaGroup({table.table_id, tablet, row_group.row_group_id})) {
		missing();
		return;
	}
	auto consume = [&](std::string_view bytes) {
		if (before_decode) {
			before_decode(bytes.size());
		}
		++metrics.delta_records;
		if (cache) {
			auto owned = make_uniq<ReadDataCache::State::Delta>();
			owned->encoded.assign(bytes.data(), bytes.size());
			{
				ScanReadTimer decode_time(scan_metrics, &ScanReadMetrics::delta_record_decode_ns);
				owned->record.emplace(DecodeDeltaRecord(
				    key, owned->encoded, {row_group.delta_rows_per_range, row_group.row_count, ordinal}, page_limit));
			}
			if (cache->index_rows) {
				ScanReadTimer index_time(scan_metrics, &ScanReadMetrics::delta_index_build_ns);
				for (idx_t index = 0; index < owned->record->Count(); ++index) {
					owned->indexes.emplace(owned->record->Position(index).ordinal, index);
				}
			}
			auto &record = *owned;
			cache->deltas.emplace(encoded_key, std::move(owned));
			callback(*record.record, &record);
		} else {
			const auto record = [&]() {
				ScanReadTimer decode_time(scan_metrics, &ScanReadMetrics::delta_record_decode_ns);
				return DecodeDeltaRecord(key, bytes, {row_group.delta_rows_per_range, row_group.row_count, ordinal},
				                         page_limit);
			}();
			callback(record, nullptr);
		}
	};
	if (overlay) {
		const auto maintenance = overlay->compactions.find({table.table_id, tablet, row_group.row_group_id});
		if (maintenance != overlay->compactions.end() && !maintenance->second.base_only) {
			missing();
			return;
		}
		if (scan_metrics) {
			++scan_metrics->delta_gets;
		}
		const auto found = overlay->deltas.find(encoded_key);
		if (found != overlay->deltas.end()) {
			if (scan_metrics) {
				scan_metrics->delta_bytes += found->second->record.View().size();
			}
			consume(found->second->record.View());
			return;
		}
	}
	if (scan_metrics && !overlay) {
		++scan_metrics->delta_gets;
	}
	std::optional<Reservation> encoded;
	rocksdb::PinnableSlice value;
	const auto status = [&]() {
		ScanReadTimer get_time(scan_metrics, &ScanReadMetrics::delta_get_ns);
		return snapshot.domain->db->Get(snapshot.Reads(), snapshot.domain->db->DefaultColumnFamily(), encoded_key,
		                                &value);
	}();
	if (status.IsNotFound()) {
		missing();
		return;
	}
	CheckRead(status);
	if (scan_metrics) {
		scan_metrics->delta_bytes += value.size();
	}
	Require(value.size() <= page_limit, "Original Delta page exceeds page limit");
	encoded.emplace(snapshot.domain->manager, OwnedSliceBytes(value));
	consume(value.ToStringView());
}

} // namespace

namespace {
struct MutationColumns {
	idx_t primary_index;
	bool schema_order;
	vector<uint32_t> update_ordinals;

	uint32_t UpdateOrdinal(idx_t index) const {
		return schema_order ? uint32_t(index) : update_ordinals[index];
	}
};

MutationColumns ValidateMutationColumns(const StorageTableInfo &table, MutationKind kind, const DataChunk &input,
                                        std::span<const uint32_t> columns, std::span<const RowTarget> targets) {
	const auto count = kind == MutationKind::DELETE ? targets.size() : input.size();
	Require(count <= UINT32_MAX && columns.size() == input.ColumnCount(), "Invalid storage mutation batch shape");
	Require(kind != MutationKind::DELETE || (columns.empty() && input.ColumnCount() == 0),
	        "DELETE carries user values");
	Require(kind == MutationKind::INSERT ? targets.empty() : targets.size() == count, "Invalid mutation targets");
	Require(kind != MutationKind::INSERT || columns.size() == table.definition.columns.size(),
	        "INSERT requires all columns");
	const auto &schema = table.definition.columns;
	// A complete match inherits the validated schema's unique column IDs.
	const bool schema_order =
	    columns.size() == schema.size() &&
	    std::equal(columns.begin(), columns.end(), schema.begin(),
	               [](uint32_t id, const StorageColumn &column) { return id == column.column_id; });
	std::set<uint32_t> unique_columns;
	vector<uint32_t> update_ordinals;
	if (kind == MutationKind::UPDATE && !schema_order) {
		update_ordinals.reserve(MinValue<idx_t>(columns.size(), schema.size()));
	}
	idx_t primary_index = columns.size();
	for (idx_t index = 0; index < columns.size(); ++index) {
		const auto &column = schema_order ? schema[index] : Column(table, columns[index]);
		Require((schema_order || unique_columns.insert(column.column_id).second) &&
		            input.data[index].GetType() == column.type,
		        "Duplicate column or storage input type mismatch");
		if (kind == MutationKind::UPDATE && !schema_order) {
			update_ordinals.push_back(uint32_t(&column - schema.data()));
		}
		if (!column.nullable) {
			auto validity = input.data[index].Validity();
			for (idx_t row = 0; row < validity.size(); ++row) {
				Require(validity.IsValid(row), "NULL violates a storage column constraint");
			}
		}
		if (column.column_id == table.definition.primary_key_column) {
			primary_index = index;
		}
	}
	return {primary_index, schema_order, std::move(update_ordinals)};
}

using PrimaryLocation = migration::codec::RowLocation;

idx_t PrimaryLookupBytes(idx_t count, idx_t key_bytes, idx_t limit) {
	const idx_t per_key = 512 + STORAGE_NAMESPACE_BYTES * 2;
	Require(count <= limit / per_key && key_bytes <= limit / 2, "Primary lookup exceeds its byte budget");
	return Add(128, Add(count * per_key, key_bytes * 2, limit), limit);
}

vector<std::optional<PrimaryLocation>> LookupRowLocations(rocksdb::DB &db, rocksdb::ColumnFamilyHandle &pk,
                                                          const rocksdb::ReadOptions &reads, const vector<string> &keys,
                                                          std::span<const idx_t> probes = {}) {
	std::vector<rocksdb::Slice> key_slices;
	const auto count = probes.empty() ? keys.size() : probes.size();
	key_slices.reserve(count);
	for (idx_t i = 0; i < count; ++i) {
		key_slices.emplace_back(keys[probes.empty() ? i : probes[i]]);
	}
	std::vector<rocksdb::PinnableSlice> values(count);
	std::vector<rocksdb::Status> statuses(count);
	db.MultiGet(reads, &pk, count, key_slices.data(), values.data(), statuses.data(), false);
	vector<std::optional<PrimaryLocation>> locations;
	locations.reserve(statuses.size());
	for (idx_t i = 0; i < statuses.size(); ++i) {
		if (statuses[i].IsNotFound()) {
			locations.push_back(std::nullopt);
			continue;
		}
		CheckRead(statuses[i]);
		auto location = migration::codec::DecodeRowLocation(std::string_view(values[i].data(), values[i].size()));
		Require(location.ok(), location.ok() ? "" : location.error().message.c_str());
		locations.push_back(location.value());
	}
	return locations;
}

StorageRowGroupInfo PrimaryGroup(const SnapshotCore &snapshot, const MetadataChanges *finished,
                                 const MetadataChanges *pending, TableId table, TabletId tablet, RowGroupId group) {
	for (const auto changes : {pending, finished}) {
		if (!changes) {
			continue;
		}
		const auto compact = changes->compactions.find({table, tablet, group});
		if (compact != changes->compactions.end()) {
			Require(!compact->second.retired, "Primary index references a retired rowgroup");
			return compact->second.group;
		}
		const auto found = changes->row_groups.find({table, tablet, group});
		if (found != changes->row_groups.end()) {
			return found->second;
		}
	}
	return snapshot.RowGroup(table, tablet, group);
}

static vector<std::optional<PrimaryLocation>> LookupBatchLocations(const SnapshotCore &snapshot, const Vector &primary,
                                                                   const vector<string> &keys);

vector<std::optional<PrimaryLocation>>
ResolveRows(const SnapshotCore &snapshot, const MetadataChanges *finished, const MetadataChanges *pending,
            TableId table, TabletId tablet, std::span<const std::string_view> keys,
            const std::function<void(const StorageRowGroupInfo &)> &on_group = {},
            optional_ptr<vector<string>> index_keys = nullptr, optional_ptr<const Vector> insert_keys = nullptr,
            optional_ptr<unique_ptr<FileHandle>> opened = nullptr) {
	vector<std::optional<PrimaryLocation>> locations;
	if (index_keys) {
		index_keys->resize(keys.size());
	}
	vector<string> native_keys;
	vector<idx_t> native_probes;
	for (idx_t probe = 0; probe < keys.size(); ++probe) {
		auto key =
		    EncodePrimaryIndexKey({KeyDomain::PRIMARY_KEY, snapshot.domain->catalog, table, tablet}, keys[probe]);
		bool private_key = false;
		for (const auto changes : {pending, finished}) {
			if (!changes || changes->primary.empty()) {
				continue;
			}
			// Compare each full key independently, including unordered and cross-tablet inserts.
			if (insert_keys && changes->primary.rbegin()->first < key) {
				continue;
			}
			const auto found = changes->primary.find(key);
			if (found == changes->primary.end()) {
				continue;
			}
			if (locations.empty()) {
				// Only private matches break the one-to-one ordering of MultiGet results.
				locations.resize(keys.size());
				for (idx_t i = 0; i < probe; ++i) {
					native_probes.push_back(i);
				}
			}
			locations[probe] = found->second;
			private_key = true;
			break;
		}
		if (index_keys) {
			(*index_keys)[probe] = std::move(key);
		} else if (!private_key) {
			native_keys.push_back(std::move(key));
		}
		if (!private_key && !locations.empty()) {
			native_probes.push_back(probe);
		}
	}
	if (locations.empty() && !keys.empty()) {
		// Only a complete native batch retains the input vector's key ordering.
		const auto &batch = index_keys ? *index_keys : native_keys;
		locations = insert_keys ? LookupBatchLocations(snapshot, *insert_keys, batch)
		                        : LookupRowLocations(*snapshot.domain->db, *snapshot.domain->db->DefaultColumnFamily(),
		                                             snapshot.Reads(), batch);
	} else if (!native_probes.empty()) {
		// Destination keys include private probes. Only submit unresolved positions to RocksDB.
		std::span<const idx_t> subset;
		if (index_keys) {
			subset = native_probes;
		}
		const auto native = LookupRowLocations(*snapshot.domain->db, *snapshot.domain->db->DefaultColumnFamily(),
		                                       snapshot.Reads(), index_keys ? *index_keys : native_keys, subset);
		for (idx_t i = 0; i < native_probes.size(); ++i) {
			locations[native_probes[i]] = native[i];
		}
	}
	std::unordered_map<RowGroupId, vector<idx_t>> probes_by_group;
	for (idx_t probe = 0; probe < locations.size(); ++probe) {
		if (locations[probe]) {
			BitmapGroup(locations[probe]->group_id);
			probes_by_group[locations[probe]->group_id].push_back(probe);
		}
	}
	if (probes_by_group.empty()) {
		return locations;
	}
	Reservation bitmap_metadata(snapshot.domain->manager, snapshot.domain->options.max_metadata_bytes);
	for (const auto &entry : probes_by_group) {
		const auto group = opened && !finished && !pending && probes_by_group.size() == 1
		                       ? snapshot.RowGroup(table, tablet, entry.first, opened)
		                       : PrimaryGroup(snapshot, finished, pending, table, tablet, entry.first);
		if (on_group) {
			on_group(group);
		}
		{
			auto deleted = ReadDeleted(snapshot, finished, table, tablet, group, bitmap_metadata, true, pending);
			vector<uint32_t> ordinals;
			ordinals.reserve(entry.second.size());
			for (auto probe : entry.second) {
				ordinals.push_back(locations[probe]->row_ordinal);
			}
			const auto visible = deleted.ProbeVisible(ordinals);
			Require(visible.ok(), "Primary index points outside its rowgroup");
			for (idx_t i = 0; i < entry.second.size(); ++i) {
				if (!visible.value()[i]) {
					locations[entry.second[i]].reset();
				}
			}
		}
		bitmap_metadata.used = 0;
	}
	return locations;
}
} // namespace

std::optional<RowTarget> LookupPrimary(const SnapshotCore &snapshot, const MetadataChanges *finished,
                                       const MetadataChanges *pending, TableId table, TabletId tablet,
                                       std::string_view encoded_key) {
	const auto limit = snapshot.domain->options.max_metadata_bytes;
	Require(limit >= ROW_TARGET_FIXED_BYTES && encoded_key.size() <= limit - ROW_TARGET_FIXED_BYTES,
	        "Primary target exceeds the metadata read budget");
	Reservation planning(snapshot.domain->manager, PrimaryLookupBytes(1, encoded_key.size(), limit));
	const std::array<std::string_view, 1> keys {encoded_key};
	const auto locations = ResolveRows(snapshot, finished, pending, table, tablet, keys);
	if (!locations[0]) {
		return std::nullopt;
	}
	return RowTarget {{snapshot.domain->catalog, table, string(encoded_key)},
	                  {tablet, locations[0]->group_id, locations[0]->row_ordinal}};
}

void SynopsisStream::Open(std::unique_ptr<rocksdb::Iterator> source) {
	iterator = std::move(source);
	if (iterator->status().IsBusy()) {
		iterator.reset();
	}
}

std::optional<std::string_view> SynopsisStream::Read(const string &key, optional_ptr<ScanReadMetrics> metrics) {
	if (!iterator) {
		return std::nullopt;
	}
	if (metrics) {
		++metrics->synopsis_iterator_attempts;
	}
	if (iterator->Valid()) {
		iterator->Next();
	} else if (iterator->status().ok()) {
		iterator->Seek(key);
	}
	const auto status = iterator->status();
	if (status.IsMemoryLimit()) {
		// Release the slot and any pinned blocks before the fallback read.
		iterator.reset();
		return std::nullopt;
	}
	CheckRead(status);
	Require(iterator->Valid() && iterator->key() == key, "Required column synopsis is missing");
	return iterator->value().ToStringView();
}

synopsis::ColumnSynopsis ReadSynopsis(const SnapshotCore &snapshot, const MetadataChanges *overlay,
                                      const MetadataChanges *pending, const StorageColumn &column, TableId table,
                                      TabletId tablet, RowGroupId group, uint32_t ordinal, uint32_t page, uint32_t rows,
                                      optional_ptr<ScanReadMetrics> metrics, optional_ptr<uint64_t> input_bytes,
                                      bool fill_cache, optional_ptr<DataChunk> scratch,
                                      std::span<uint8_t> scratch_bytes, optional_ptr<SynopsisStream> pages) {
	const auto key = SynopsisKey(snapshot.domain->catalog, table, tablet, group, ordinal, page);
	return ReadSynopsisByKey(snapshot, overlay, pending, column, key, group, ordinal, page, rows, metrics, input_bytes,
	                         fill_cache, scratch, scratch_bytes, pages);
}

synopsis::ColumnSynopsis ReadSynopsisByKey(const SnapshotCore &snapshot, const MetadataChanges *overlay,
                                           const MetadataChanges *pending, const StorageColumn &column,
                                           const string &key, RowGroupId group, uint32_t ordinal, uint32_t page,
                                           uint32_t rows, optional_ptr<ScanReadMetrics> metrics,
                                           optional_ptr<uint64_t> input_bytes, bool fill_cache,
                                           optional_ptr<DataChunk> scratch, std::span<uint8_t> scratch_bytes,
                                           optional_ptr<SynopsisStream> pages) {
	std::optional<ScanReadTimer> fetch_time;
	if (metrics) {
		fetch_time.emplace(metrics, &ScanReadMetrics::synopsis_fetch_ns);
		++metrics->synopsis_gets;
	}
	rocksdb::PinnableSlice native;
	shared_ptr<const string> owned;
	for (const auto *changes : {pending, overlay}) {
		if (!changes) {
			continue;
		}
		const auto found = changes->synopses.find(key);
		if (found != changes->synopses.end()) {
			owned = found->second;
			break;
		}
	}
	std::string_view bytes;
	if (owned) {
		bytes = *owned;
		if (metrics) {
			++metrics->synopsis_private_hits;
		}
	} else if (auto current = pages ? pages->Read(key, metrics) : std::nullopt) {
		bytes = *current;
		Require(bytes.size() <= snapshot.domain->options.max_metadata_bytes, "Storage metadata record exceeds budget");
	} else {
		if (metrics) {
			++metrics->synopsis_pinned_gets;
		}
		auto reads = snapshot.Reads();
		reads.fill_cache = fill_cache;
		Require(snapshot.domain->GetPinned(reads, key, native, fill_cache), "Required column synopsis is missing");
		bytes = native.ToStringView();
	}
	fetch_time.reset();
	// Decoded endpoints own their values before releasing the pin or advancing the iterator.
	if (input_bytes) {
		*input_bytes = key.size() + bytes.size();
	}
	if (metrics) {
		metrics->synopsis_bytes += bytes.size();
	}
	ScanReadTimer decode_time(metrics, &ScanReadMetrics::synopsis_decode_ns);
	auto result = synopsis::Decode(column, bytes, uint32_t(group), ordinal, page, rows,
	                               snapshot.domain->manager.GetBufferAllocator(), scratch, scratch_bytes,
	                               owned ? nullptr : snapshot.domain->options.base.verified_pages.get());
	if (metrics) {
		++metrics->synopsis_decodes;
	}
	return result;
}
namespace {
RowGroupId SelectAppendGroup(TransactionCore &transaction, TableId table, TabletId tablet, idx_t count, uint64_t bytes,
                             bool force_new = false) {
	auto head = transaction.Head(table, tablet, true);
	Require(count <= UINT64_MAX - head.next_row_id, "Original row position capacity exceeded");
	StorageRowGroupInfo group;
	if (head.active_group_id) {
		group = transaction.RowGroup(table, tablet, head.active_group_id, true);
		Require(!group.sealed, "Original active group is sealed");
		const bool exceeds_rows = count > head.group_max_rows || group.row_count > head.group_max_rows - count;
		const bool exceeds_bytes = bytes > head.group_max_bytes || group.bytes > head.group_max_bytes - bytes;
		if (group.row_count && (force_new || exceeds_rows || exceeds_bytes)) {
			group.sealed = true;
			transaction.pending.row_groups.insert_or_assign({table, tablet, group.row_group_id}, group);
			head.active_group_id = 0;
		}
	}
	if (!head.active_group_id) {
		Require(head.next_group_id != UINT32_MAX, "Original group ID capacity exceeded");
		const auto id = head.next_group_id++;
		transaction.Charge(256);
		group = {id, 0, head.delta_page_rows};
		transaction.pending.row_groups.insert_or_assign({table, tablet, id}, group);
		head.active_group_id = id;
	}
	Require(count <= UINT32_MAX - group.row_count, "Original group row capacity exceeded");
	transaction.pending.tablet_heads.insert_or_assign({table, tablet}, head);
	return head.active_group_id;
}
class MutationStageProfiler {
public:
	explicit MutationStageProfiler(Logger &logger)
	    : logger(logger), enabled(logger.ShouldLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG)) {
		if (enabled) {
			timer.Start();
		}
	}
	void Mark(idx_t index) {
		if (enabled) {
			durations[index] = timer.ElapsedNanos();
			timer.Start();
		}
	}
	void Log(const char *scope, MutationKind kind, idx_t rows, idx_t columns) {
		if (enabled) {
			try {
				logger.WriteLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG,
				                "Rocks mutation %s kind=%u rows=%llu columns=%llu p0_ns=%llu p1_ns=%llu "
				                "p2_ns=%llu p3_ns=%llu p4_ns=%llu",
				                scope, uint32_t(kind), rows, columns, durations[0], durations[1], durations[2],
				                durations[3], durations[4]);
			} catch (...) {
			}
		}
	}

private:
	Logger &logger;
	bool enabled;
	Profiler timer;
	std::array<idx_t, 5> durations {};
};

void StageSynopsis(TransactionCore &transaction, const StorageColumn &column, TableId table, TabletId tablet,
                   const synopsis::ColumnSynopsis &summary) {
	const auto key =
	    SynopsisKey(transaction.snapshot->domain->catalog, table, tablet, summary.group, summary.column, summary.page);
	idx_t bound = Add(768, key.size(), transaction.Budget());
	for (const auto *endpoint :
	     {&summary.minimum, &summary.maximum, &summary.max_page_minimum, &summary.min_page_maximum}) {
		if (*endpoint && (*endpoint)->type().id() == LogicalTypeId::VARCHAR) {
			const auto bytes = StringValue::Get(**endpoint).size();
			Require(bytes <= transaction.Budget() / 2, "Synopsis endpoint exceeds transaction budget");
			bound = Add(bound, bytes * 2, transaction.Budget());
		}
	}
	transaction.Charge(bound);
	auto bytes = synopsis::Encode(column, summary, transaction.snapshot->domain->manager.GetBufferAllocator());
	transaction.pending.synopses.insert_or_assign(key, make_shared_ptr<const string>(std::move(bytes)));
}
void AppendSynopsis(TransactionCore &transaction, const StorageTableInfo &table, TabletId tablet,
                    const StorageRowGroupInfo &group, const DataChunk &values, bool typed) {
	for (idx_t ordinal = 0; ordinal < table.definition.columns.size(); ++ordinal) {
		const auto &column = table.definition.columns[ordinal];
		auto page = synopsis::Build(column, uint32_t(group.row_group_id), uint32_t(ordinal), group.page_set_count,
		                            values.data[ordinal], typed);
		StageSynopsis(transaction, column, table.table_id, tablet, page);
		synopsis::ColumnSynopsis previous {uint32_t(group.row_group_id), uint32_t(ordinal), synopsis::GROUP_PAGE, 0};
		const auto old_rows = group.row_count - values.size();
		if (old_rows) {
			previous =
			    ReadSynopsis(*transaction.snapshot, &transaction.finished, &transaction.pending, column, table.table_id,
			                 tablet, group.row_group_id, uint32_t(ordinal), synopsis::GROUP_PAGE, uint32_t(old_rows));
		}
		StageSynopsis(transaction, column, table.table_id, tablet, synopsis::Union(column, previous, page));
	}
}
void DirtySynopsis(TransactionCore &transaction, const StorageTableInfo &table, TabletId tablet,
                   const StorageRowGroupInfo &group, const MutationColumns &validated, idx_t column_count,
                   std::span<const RowTarget> targets) {
	const bool ordered = group.page_set_count > 1 && !targets.empty() &&
	                     std::is_sorted(targets.begin(), targets.end(), [](const RowTarget &a, const RowTarget &b) {
		                     return a.location.ordinal < b.location.ordinal;
	                     });
	uint32_t first_page = 0;
	auto end_page = group.page_set_count;
	if (ordered) {
		// All columns in a validated group share the primary page boundaries.
		const auto last = targets.back().location.ordinal;
		Require(last < group.row_count, "Update target outside row group");
		const auto first = migration::codec::FindGroupPrimaryPage(group, uint32_t(targets.front().location.ordinal));
		Require(first, "Missing first update page");
		first_page = first->page_ordinal;
		if (last - first->first_row_ordinal < first->row_count) {
			end_page = first_page + 1;
		} else {
			const auto final_page = migration::codec::FindGroupPrimaryPage(group, uint32_t(last));
			Require(final_page, "Missing last update page");
			end_page = final_page->page_ordinal + 1;
		}
	}
	for (idx_t index = 0; index < column_count; ++index) {
		if (index == validated.primary_index) {
			continue;
		}
		const auto ordinal = validated.UpdateOrdinal(index);
		const auto &column = table.definition.columns[ordinal];
		auto summary =
		    ReadSynopsis(*transaction.snapshot, &transaction.finished, &transaction.pending, column, table.table_id,
		                 tablet, group.row_group_id, ordinal, synopsis::GROUP_PAGE, uint32_t(group.row_count));
		synopsis::MarkDirty(summary);
		StageSynopsis(transaction, column, table.table_id, tablet, summary);
		auto next = targets.begin();
		for (uint32_t i = first_page; i < end_page; ++i) {
			const auto page = migration::codec::FindGroupPage(group, ordinal, i);
			Require(page != nullptr, "Invalid update page directory");
			auto contains = [&](const RowTarget &target) {
				return target.location.ordinal >= page->first_row_ordinal &&
				       target.location.ordinal - page->first_row_ordinal < page->row_count;
			};
			if (ordered) {
				// Validated pages are contiguous, so a passed target cannot belong to a later page.
				while (next != targets.end() && next->location.ordinal < page->first_row_ordinal) {
					++next;
				}
				if (next == targets.end() || !contains(*next)) {
					continue;
				}
			} else if (std::none_of(targets.begin(), targets.end(), contains)) {
				continue;
			}
			auto previous =
			    ReadSynopsis(*transaction.snapshot, &transaction.finished, &transaction.pending, column, table.table_id,
			                 tablet, group.row_group_id, ordinal, page->page_ordinal, page->row_count);
			synopsis::MarkDirty(previous);
			StageSynopsis(transaction, column, table.table_id, tablet, previous);
		}
	}
}
} // namespace
using RewriteSlot = decltype(MetadataChanges::primary)::iterator;

// Prove absence only. Any intersection still needs the normal location and delete visibility checks.
static bool DisjointRewriteKeys(const TransactionCore &transaction, TableId table, TabletId tablet,
                                std::span<const std::string_view> keys) {
	const auto &snapshot = *transaction.snapshot;
	if (snapshot.domain->db->DefaultColumnFamily()->GetComparator() != rocksdb::BytewiseComparator()) {
		return false;
	}
	const KeyNamespace space {KeyDomain::PRIMARY_KEY, snapshot.domain->catalog, table, tablet};
	const auto first = EncodePrimaryIndexKey(space, keys.front());
	const auto end = EncodePrimaryIndexKey(space, keys.back()) + char(0);
	for (const auto changes : {&transaction.pending, &transaction.finished}) {
		auto entry = changes->primary.lower_bound(first);
		if (entry != changes->primary.end() && entry->first < end) {
			return false;
		}
	}
	rocksdb::Slice lower(first), upper(end);
	auto reads = snapshot.Reads();
	reads.iterate_lower_bound = &lower;
	reads.iterate_upper_bound = &upper;
	auto it = snapshot.domain->NewIterator(reads);
	if (it->status().IsBusy()) {
		return false;
	}
	CheckRead(it->status());
	const auto prefix_size = first.size() - keys.front().size();
	idx_t probe = 0;
	it->Seek(lower);
	for (idx_t visited = 0; it->Valid(); it->Next(), ++visited) {
		if (visited >= keys.size()) {
			return false;
		}
		const auto candidate = it->key().ToStringView().substr(prefix_size);
		while (probe < keys.size() && keys[probe] < candidate) {
			++probe;
		}
		if (probe == keys.size() || keys[probe] == candidate) {
			return false;
		}
	}
	CheckRead(it->status());
	return true;
}

static void StageGroupData(TransactionCore &transaction, TableId table_id, TabletId tablet, RowGroupId group_id,
                           MutationKind kind, const DataChunk &input, std::span<const uint32_t> columns,
                           std::span<const RowTarget> targets, const TabletMetadata &policy,
                           optional_ptr<const MutationColumns> batch_columns,
                           std::span<const uint32_t> append_page_bytes = {}, uint64_t append_bytes = 0,
                           std::span<string> encoded_targets = {}, std::span<string> delete_keys = {},
                           const std::function<void(RowGroupId, idx_t, const DataChunk &)> &rewrite_output = {},
                           std::span<const RewriteSlot> rewrite_slots = {}) {
	auto &logger = Logger::Get(transaction.snapshot->domain->manager.GetDatabase());
	MutationStageProfiler stage_profile(logger);
	transaction.CheckMutation();
	auto &domain = *transaction.snapshot->domain;
	Require(kind == MutationKind::INSERT || kind == MutationKind::UPDATE || kind == MutationKind::DELETE,
	        "Invalid storage mutation kind");
	const auto table = transaction.Table(table_id, true);
	auto row_group = transaction.RowGroup(table_id, tablet, group_id, true);
	const auto count = kind == MutationKind::DELETE ? targets.size() : input.size();
	// Row slices preserve the validated column order and constraints. Rewrites supply independent batches.
	std::optional<MutationColumns> local_columns;
	if (!batch_columns) {
		local_columns.emplace(ValidateMutationColumns(table, kind, input, columns, targets));
		batch_columns = &*local_columns;
	}
	const auto &validated = *batch_columns;
	const auto primary_index = validated.primary_index;
	const auto input_index = [&](idx_t index) -> idx_t {
		if (validated.schema_order) {
			return index;
		}
		const auto found = std::find(columns.begin(), columns.end(), table.definition.columns[index].column_id);
		Require(found != columns.end(), "Base INSERT omitted a required column");
		return found - columns.begin();
	};
	if (count == 0) {
		return;
	}
	// Repeated update/delete batches replace one statement-local descriptor within its admitted copy envelope.
	if (kind == MutationKind::INSERT ||
	    !transaction.pending.row_groups.count({table_id, tablet, row_group.row_group_id})) {
		transaction.Charge(Add(256, row_group.pages.size() * sizeof(StoragePageEntry) * 6, transaction.Budget()));
	}
	Require(kind != MutationKind::INSERT || row_group.page_set_count < UINT32_MAX,
	        "Original group page-set capacity exceeded");
	const auto limit = transaction.Budget();
	idx_t primary_bytes = 0;
	Require(domain.options.max_metadata_bytes >= ROW_TARGET_FIXED_BYTES, "Invalid primary target budget");
	const auto key_limit = domain.options.max_metadata_bytes - ROW_TARGET_FIXED_BYTES;
	if (primary_index < columns.size()) {
		primary_bytes = PrimaryKeyBytes(input.data[primary_index], limit, key_limit);
	}
	for (const auto &target : targets) {
		Require(target.identity.encoded_primary_key.size() <= key_limit,
		        "Primary target exceeds the metadata read budget");
		primary_bytes =
		    Add(primary_bytes, Add(target.identity.encoded_primary_key.size(), sizeof(string), limit), limit);
	}
	// Cover encoded keys, index/identity scratch, duplicate-target set and private
	// map copies, including string growth. All admission precedes these copies.
	Require(primary_bytes <= limit / 16, "Primary preparation exceeds transaction budget");
	transaction.Charge(Add(Add(512, count * 256, limit), primary_bytes * 16, limit));
	vector<string> keys;
	if (primary_index < columns.size()) {
		keys = CollectValidatedPrimaryKeys(input.data[primary_index], transaction.write_metrics);
	}
	auto &primary = transaction.pending.primary;
	bool append_hint = false;
	if (kind == MutationKind::INSERT && table.definition.primary_key_column) {
		Require(primary_index < columns.size(), "INSERT omitted its primary key");
		Reservation planning(domain.manager, PrimaryLookupBytes(count, primary_bytes, limit));
		std::unordered_set<string> unique;
		vector<std::string_view> probes;
		probes.reserve(count);
		// Keep probe bytes stable while ResolveRows fills destination keys for the local tablet.
		vector<string> ordered_keys;
		const bool ordered = std::adjacent_find(keys.begin(), keys.end(), std::greater_equal<string>()) == keys.end();
		if (ordered) {
			ordered_keys.swap(keys);
			for (const auto &key : ordered_keys) {
				probes.emplace_back(key);
			}
		} else {
			for (auto &key : keys) {
				auto entry = unique.insert(std::move(key));
				Require(entry.second, "Duplicate storage primary key in batch");
				probes.push_back(*entry.first);
			}
			keys.clear();
		}
		Require(rewrite_slots.empty() || (rewrite_output && rewrite_slots.size() == count),
		        "Invalid rewrite key count");
		bool reused = false;
		for (auto key_tablet : table.definition.tablets) {
			if (key_tablet == tablet && !rewrite_slots.empty()) {
				// Each slot was cleared after verifying the source location against this snapshot.
				const auto prefix = EncodeNamespace({KeyDomain::PRIMARY_KEY, domain.catalog, table_id, tablet});
				for (idx_t i = 0; i < count; ++i) {
					const auto &slot = *rewrite_slots[i];
					const std::string_view key(slot.first);
					Require(key.starts_with(prefix) && key.substr(prefix.size()) == probes[i], "Rewrite key mismatch");
					Require(!slot.second, "Duplicate storage primary key");
				}
				reused = true;
				continue;
			}
			if (ordered && !rewrite_slots.empty() && count > 1 &&
			    DisjointRewriteKeys(transaction, table_id, key_tablet, probes)) {
				continue;
			}
			const auto existing =
			    ResolveRows(*transaction.snapshot, &transaction.finished, &transaction.pending, table_id, key_tablet,
			                probes, {}, key_tablet == tablet ? &keys : nullptr, &input.data[primary_index]);
			for (const auto &location : existing) {
				Require(!location, "Duplicate storage primary key");
			}
		}
		Require(rewrite_slots.empty() ? keys.size() == count : reused, "Missing destination tablet for primary keys");
		append_hint = ordered && !keys.empty() && (primary.empty() || primary.rbegin()->first < keys.front());
	} else if (kind != MutationKind::INSERT) {
		Require(encoded_targets.size() == count, "Mutation batch is missing its validated targets");
		Require(!table.definition.primary_key_column || kind != MutationKind::DELETE || delete_keys.size() == count,
		        "Missing resolved delete keys");
		if (!table.definition.primary_key_column) {
			Reservation bitmap_metadata(domain.manager, domain.options.max_metadata_bytes);
			auto deleted = ReadDeleted(*transaction.snapshot, &transaction.finished, table_id, tablet, row_group,
			                           bitmap_metadata, true, &transaction.pending);
			vector<uint32_t> ordinals;
			ordinals.reserve(count);
			for (const auto &target : targets) {
				Require(target.location.ordinal < row_group.row_count && target.location.ordinal < UINT32_MAX,
				        "Position outside row group");
				ordinals.push_back(uint32_t(target.location.ordinal));
			}
			const auto visible = deleted.ProbeVisible(ordinals);
			Require(visible.ok() &&
			            std::all_of(visible.value().begin(), visible.value().end(), [](bool live) { return live; }),
			        "Position is no longer visible");
		}
	}
	struct Group {
		vector<DeltaPosition> positions;
		vector<sel_t> selection;
	};
	std::map<uint64_t, Group> groups;
	vector<uint32_t> delete_positions;
	stage_profile.Mark(0);
	for (idx_t index = 0; index < count; ++index) {
		RowLocation location;
		if (kind == MutationKind::INSERT) {
			location = {tablet, group_id, row_group.row_count};
			row_group.row_count = NextVersion(row_group.row_count);
		} else {
			const auto &target = targets[index];
			location = target.location;
			Require(location.row_group_id == group_id, "Storage target identity or layout is stale");
			Require(transaction.pending.statement_targets.insert(std::move(encoded_targets[index])).second,
			        "A storage statement targeted the same row more than once");
			if (primary_index < columns.size()) {
				Require(keys[index] == target.identity.encoded_primary_key,
				        "Primary key changes require delete and insert");
			}
		}
		if (kind != MutationKind::UPDATE && table.definition.primary_key_column) {
			Require(location.row_group_id > 0 && location.row_group_id < UINT32_MAX && location.ordinal < UINT32_MAX,
			        "Original primary location capacity exceeded");
			using Location = migration::codec::RowLocation;
			if (!rewrite_slots.empty()) {
				rewrite_slots[index]->second = Location {uint32_t(location.row_group_id), uint32_t(location.ordinal)};
			} else if (append_hint) {
				primary.insert_or_assign(primary.end(), std::move(keys[index]),
				                         Location {uint32_t(location.row_group_id), uint32_t(location.ordinal)});
			} else {
				auto &key = kind == MutationKind::INSERT ? keys[index] : delete_keys[index];
				primary.insert_or_assign(std::move(key),
				                         kind == MutationKind::DELETE
				                             ? std::nullopt
				                             : std::optional<Location>(Location {uint32_t(location.row_group_id),
				                                                                 uint32_t(location.ordinal)}));
			}
		}
		if (kind == MutationKind::DELETE) {
			Require(location.ordinal < UINT32_MAX, "Delete ordinal exceeds original uint32 domain");
			delete_positions.push_back(uint32_t(location.ordinal));
			continue;
		}
		if (kind == MutationKind::UPDATE) {
			auto &group = groups[location.ordinal / row_group.delta_rows_per_range];
			group.positions.push_back({uint32_t(location.ordinal)});
			group.selection.push_back(sel_t(index));
		}
	}
	const auto piece = transaction.next_piece;
	transaction.next_piece = NextOrdinal(transaction.next_piece);
	if (kind == MutationKind::DELETE) {
		Require(row_group.row_count <= UINT32_MAX, "Delete row bound exceeds original uint32 domain");
		transaction.Charge(Add(1024, count * 16, limit));
		migration::DeleteBitmap operand(BitmapGroup(group_id), uint32_t(row_group.row_count));
		Require(operand.AddDeleted(delete_positions).ok(), "Invalid private delete bitmap positions");
		auto encoded = migration::codec::EncodeDeleteBitmap(operand);
		transaction.Charge(Add(256, encoded.size(), limit));
		transaction.pending.deleted[{table_id, tablet, group_id}].push_back(
		    make_shared_ptr<const string>(std::move(encoded)));
	}
	if (kind == MutationKind::INSERT) {
		vector<BaseColumnSpec> specs;
		vector<LogicalType> types;
		for (const auto &column : table.definition.columns) {
			specs.push_back({column.column_id, column.type});
			types.push_back(column.type);
		}
		DataChunk base;
		base.InitializeEmpty(types);

		for (idx_t index = 0; index < table.definition.columns.size(); ++index) {
			base.data[index].Reference(input.data[input_index(index)]);
		}
		AppendSynopsis(transaction, table, tablet, row_group, base, !transaction.compaction_options);
		const auto first = row_group.row_count - count;
		if (rewrite_output) {
			Require(bool(transaction.compaction_options), "Streaming output requires maintenance");
			rewrite_output(group_id, first, base);
		} else {
			Require(!transaction.compaction_options, "Rewrite output requires a complete RG writer");
			BaseEntry entry {{}, {group_id, count, first}, 0, transaction.statement_ordinal, piece};
			transaction.Charge(table.definition.columns.size() * sizeof(uint32_t) * 2);
			for (const auto &column : table.definition.columns) {
				entry.columns.push_back(column.column_id);
			}
			std::sort(entry.columns.begin(), entry.columns.end());
			if (append_bytes < DIRECT_INSERT_BASE_BYTES) {
				const auto used = transaction.PrivateBaseBytes();
				Require(used <= domain.options.max_private_base_bytes &&
				            append_bytes <= domain.options.max_private_base_bytes - used,
				        "Private Base payload budget exhausted");
				PendingBaseRef source {domain.catalog, table_id, domain.Allocate(false), table.schema_version};
				Reservation scratch(domain.manager, Add(Add(append_bytes, append_bytes, UINT64_MAX),
				                                        1024 + columns.size() * 256, UINT64_MAX));
				vector<string> pages;
				vector<std::string_view> views;
				pages.reserve(columns.size());
				for (auto id : entry.columns) {
					const auto column = std::find_if(table.definition.columns.begin(), table.definition.columns.end(),
					                                 [&](const StorageColumn &spec) { return spec.column_id == id; });
					const auto ordinal = uint32_t(column - table.definition.columns.begin());
					auto encoded = EncodeColumnPage(base.data[ordinal], 0, count, domain.manager.GetBufferAllocator(),
					                                policy.page_max_bytes - 64, false);
					pages.emplace_back(64 + encoded.decoded_length, '\0');
					WriteOriginalColumnPage({pages.back().data(), pages.back().size()}, uint32_t(group_id), ordinal,
					                        row_group.page_set_count, encoded);
					source.pages.push_back({id, ordinal, row_group.page_set_count, pages.back().size()});
				}
				for (const auto &page : pages) {
					views.push_back(page);
				}
				entry.pending_data = make_shared_ptr<const PendingBaseData>(
				    domain.manager, views, domain.options.max_private_base_bytes - used);
				Require(entry.pending_data->DataBytes() == append_bytes,
				        "Private Base bytes differ from original page sizes");
				entry.pending = std::move(source);
			} else {
				auto options = domain.BaseOptions(policy.page_max_bytes);
				const auto files =
				    ResolveBaseStoragePolicy(domain.BaseStorageDefaults(), table.definition.base_storage);
				Require(first == 0, "Direct Base INSERT requires a complete new RG");
				options.max_file_bytes = MinValue<idx_t>(options.max_file_bytes, files.l0_max_bytes);
				Require(transaction.PrivateBaseBytes() < domain.options.max_private_base_bytes,
				        "Private Base file budget exhausted");
				options.max_file_bytes = MinValue(options.max_file_bytes, domain.options.max_private_base_bytes -
				                                                              transaction.PrivateBaseBytes());

				transaction.TrackBaseCreation(options, tablet, BaseFileLevel::L0);
				BaseSegmentWriter writer(
				    domain.fs, domain.manager, domain.root,
				    {domain.catalog, table_id, domain.Allocate(false), table.schema_version, group_id, first},
				    std::move(specs), options);
				writer.Append(base);
				auto prepared = writer.Finish();
				transaction.private_base_bytes = Add(transaction.private_base_bytes, prepared.Reference().file_size,
				                                     domain.options.max_private_base_bytes);
				entry.reference = prepared.Reference();
				entry.prepared = make_shared_ptr<PreparedBaseFile>(std::move(prepared));
				row_group.sealed = true;
			}
			transaction.Charge(Add(EncodeBaseSource(entry).size(), 512, transaction.Budget()));
			transaction.pending.bases[{table_id, tablet, group_id}].push_back(std::move(entry));
		}
	}
	stage_profile.Mark(1);
	if (kind == MutationKind::UPDATE) {
		DirtySynopsis(transaction, table, tablet, row_group, validated, columns.size(), targets);
	}
	stage_profile.Mark(2);
	for (auto &entry : groups) {
		auto &group = entry.second;
		auto &positions = group.positions;
		const bool ordered =
		    std::is_sorted(positions.begin(), positions.end(),
		                   [](const auto &left, const auto &right) { return left.ordinal < right.ordinal; });
		// Each input row belongs to one range and is collected in input order.
		const bool identity = ordered && positions.size() == count;
		SelectionVector selection;
		if (!ordered) {
			vector<idx_t> order;
			order.reserve(positions.size());
			for (idx_t index = 0; index < positions.size(); ++index) {
				order.push_back(index);
			}
			std::sort(order.begin(), order.end(),
			          [&](idx_t left, idx_t right) { return positions[left].ordinal < positions[right].ordinal; });
			vector<DeltaPosition> sorted;
			sorted.reserve(order.size());
			selection.Initialize(order.size());
			for (idx_t index = 0; index < order.size(); ++index) {
				sorted.push_back(positions[order[index]]);
				selection.set_index(index, group.selection[order[index]]);
			}
			positions = std::move(sorted);
		} else if (!identity) {
			selection.Initialize(group.selection.data(), group.selection.size());
		}
		const bool trace = logger.ShouldLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG);
		for (idx_t column = 0; column < columns.size(); ++column) {
			if (columns[column] == table.definition.primary_key_column) {
				continue;
			}
			const auto column_ordinal = validated.UpdateOrdinal(column);
			DeltaKey key {{KeyDomain::DELTA, domain.catalog, table_id, tablet},
			              row_group.row_group_id,
			              column_ordinal,
			              entry.first,
			              table.definition.primary_key_column != 0};
			auto private_key = EncodeDeltaKey(key);
			auto selected = Vector::Ref(input.data[column]);
			if (!identity) {
				selected.Slice(selection, positions.size());
			}
			const DeltaRangeContext range {row_group.delta_rows_per_range, row_group.row_count, column_ordinal};
			shared_ptr<const MetadataChanges::Delta> previous;
			for (const auto *changes : {&transaction.finished, &transaction.pending}) {
				auto found = changes->deltas.find(private_key);
				if (found != changes->deltas.end()) {
					previous = found->second;
				}
			}
			std::optional<Reservation> encoded;
			rocksdb::PinnableSlice committed;
			std::string_view previous_bytes;
			bool has_previous = bool(previous);
			if (previous) {
				previous_bytes = previous->record.View();
			} else {
				const auto status = domain.db->Get(transaction.snapshot->Reads(), domain.db->DefaultColumnFamily(),
				                                   private_key, &committed);
				if (!status.IsNotFound()) {
					CheckRead(status);
					Require(committed.size() <= policy.page_max_bytes, "Original Delta page exceeds page limit");
					previous_bytes = committed.ToStringView();
					has_previous = true;
				}
			}
			EncodedDeltaRecord record;
			Profiler phase;
			if (trace) {
				phase.Start();
			}
			auto mark = [&]() -> idx_t {
				if (!trace) {
					return 0;
				}
				const auto elapsed = phase.ElapsedNanos();
				phase.Start();
				return elapsed;
			};
			idx_t record_ns = 0, union_ns = 0, old_scatter_ns = 0, decode_ns = 0, input_scatter_ns = 0;
			idx_t previous_rows = 0, output_rows = positions.size();
			if (has_previous) {
				encoded.emplace(domain.manager, previous ? 0 : OwnedSliceBytes(committed));
				auto old = DecodeDeltaRecord(key, previous_bytes, range, policy.page_max_bytes);
				previous_rows = old.Count();
				record_ns = mark();
				const auto presence = old.MergePositions(positions);
				const auto count = presence.cardinality();
				output_rows = count;
				union_ns = mark();
				Reservation scratch(
				    domain.manager,
				    Add(512, Add(previous_bytes.size() * 3, count * 256, transaction.Budget()), transaction.Budget()));
				Vector merged(selected.GetType(), count);
				FlatVector::SetSize(merged, count);
				vector<idx_t> old_targets;
				old_targets.reserve(old.Count());
				if (count == old.Count()) {
					for (idx_t index = 0; index < count; ++index) {
						old_targets.push_back(index);
					}
				} else if (old.Count() >= positions.size()) {
					// The union contains every old ordinal and has at most twice as many entries here.
					auto next = old.Positions().begin();
					idx_t index = 0;
					for (auto ordinal : presence) {
						if (ordinal == *next) {
							old_targets.push_back(index);
							if (old_targets.size() == old.Count()) {
								break;
							}
							++next;
						}
						++index;
					}
				} else {
					for (auto ordinal : old.Positions()) {
						old_targets.push_back(presence.rank(ordinal) - 1);
					}
				}
				// The old scatter phase prepares destinations. Decoding writes directly into them.
				old_scatter_ns = mark();
				// previous_bytes stays alive until encoding has copied the merged strings.
				InitializeDeltaMergeColumn(old.Values(), domain.manager.GetBufferAllocator(), merged, old_targets,
				                           policy.page_max_bytes);
				decode_ns = mark();
				transaction.write_metrics.delta_previous_values_scattered += old.Count();
				vector<ColumnScatterPosition> scatter;
				scatter.reserve(positions.size());
				for (idx_t index = 0; index < positions.size(); ++index) {
					scatter.push_back({index, presence.rank(positions[index].ordinal) - 1});
				}
				ScatterDeltaMergeColumn(selected, scatter, merged);
				transaction.write_metrics.delta_input_values_scattered += positions.size();
				input_scatter_ns = mark();
				record = EncodeMergedDeltaRecord(key, presence, merged, range, domain.manager.GetBufferAllocator(),
				                                 policy.page_max_bytes);
			} else {
				record = EncodeDeltaRecord(key, positions, selected, range, domain.manager.GetBufferAllocator(),
				                           policy.page_max_bytes);
			}
			const auto encode_ns = mark();
			const bool identical = has_previous && record.View() == previous_bytes;
			const auto compare_ns = mark();
			if (trace) {
				try {
					logger.WriteLog(
					    DefaultLogType::NAME, LogLevel::LOG_DEBUG,
					    "Rocks Delta merge column=%u previous_rows=%llu input_rows=%llu output_rows=%llu "
					    "previous_bytes=%llu output_bytes=%llu record_ns=%llu union_ns=%llu decode_ns=%llu "
					    "old_scatter_ns=%llu input_scatter_ns=%llu encode_ns=%llu compare_ns=%llu identical=%u",
					    key.column_id, previous_rows, positions.size(), output_rows, previous_bytes.size(),
					    record.byte_count, record_ns, union_ns, decode_ns, old_scatter_ns, input_scatter_ns, encode_ns,
					    compare_ns, uint32_t(identical));
				} catch (...) {
				}
			}
			if (identical) {
				// Keep the existing record; statement metadata and write fences still advance below.
				continue;
			}
			transaction.Charge(256);
			transaction.ChargeData(record.byte_count);
			auto value = make_uniq<MetadataChanges::Delta>();
			// Every overlap could replace a committed cell, even when some old cells are private.
			const auto inherited = previous ? previous->retained_committed_min : previous_rows;
			const auto overlap = previous_rows + positions.size() - output_rows;
			value->retained_committed_min = inherited > overlap ? uint32_t(inherited - overlap) : 0;
			// A partial overwrite can exhaust the lower bound while leaving committed cells intact.
			value->may_retain_committed =
			    output_rows > positions.size() && (!previous || previous->may_retain_committed);
			value->record = std::move(record);
			transaction.pending.deltas.insert_or_assign(std::move(private_key), std::move(value));
		}
	}
	stage_profile.Mark(3);
	if (kind == MutationKind::INSERT) {
		Require(append_page_bytes.size() == input.ColumnCount(), "Missing original append page sizes");
		transaction.Charge(table.definition.columns.size() * sizeof(StoragePageEntry) * 6);
		for (idx_t column = 0; column < table.definition.columns.size(); ++column) {
			row_group.pages.push_back({uint32_t(column), row_group.page_set_count,
			                           uint32_t(row_group.row_count - count), uint32_t(count),
			                           append_page_bytes[input_index(column)]});
		}
		++row_group.page_set_count;
		row_group.bytes = Add(row_group.bytes, append_bytes, UINT64_MAX);
		const auto valid = migration::codec::ValidateGroup(table.definition.columns.size(), row_group);
		Require(valid.ok(), valid.ok() ? "" : valid.error().message.c_str());
		if (row_group.row_count >= policy.group_max_rows || row_group.bytes >= policy.group_max_bytes) {
			row_group.sealed = true;
		}
	}
	if (kind == MutationKind::INSERT) {
		auto head = transaction.Head(table_id, tablet, true);
		Require(count <= UINT64_MAX - head.next_row_id, "Original row position capacity exceeded");
		head.next_row_id += count;
		head.active_group_id = row_group.sealed ? 0 : uint32_t(row_group.row_group_id);
		transaction.pending.tablet_heads.insert_or_assign({table_id, tablet}, head);
	}
	transaction.pending.row_groups.insert_or_assign({table_id, tablet, row_group.row_group_id}, row_group);
	transaction.pending.tables.insert_or_assign(table_id, table);
	stage_profile.Mark(4);
	stage_profile.Log("group", kind, count, columns.size());
}

void StageData(TransactionCore &transaction, TableId table, TabletId tablet, MutationKind kind, const DataChunk &input,
               std::span<const uint32_t> columns, std::span<const RowTarget> targets) {
	MutationStageProfiler stage_profile(Logger::Get(transaction.snapshot->domain->manager.GetDatabase()));
	transaction.CheckMutation();
	auto &domain = *transaction.snapshot->domain;
	Require(kind == MutationKind::INSERT || kind == MutationKind::UPDATE || kind == MutationKind::DELETE,
	        "Invalid storage mutation kind");
	Require(columns.size() == input.ColumnCount(), "Invalid storage mutation batch shape");
	Require(kind != MutationKind::DELETE || columns.empty(), "DELETE carries user values");
	const auto table_info = transaction.Table(table, true);
	const auto &definition = table_info.definition;
	std::optional<Reservation> ordinal_workspace;
	if (kind == MutationKind::UPDATE && !columns.empty()) {
		ordinal_workspace.emplace(domain.manager,
		                          MinValue<idx_t>(columns.size(), definition.columns.size()) * sizeof(uint32_t));
	}
	const auto validated = ValidateMutationColumns(table_info, kind, input, columns, targets);
	for (const auto &column : input.data) {
		if (column.GetType() != LogicalType::VARCHAR) {
			continue;
		}
		auto values = column.ValidValues<string_t>();
		for (auto entry : values) {
			const auto text = entry.GetValue();
			Require(Value::StringIsValid(text.GetData(), text.GetSize()), "Invalid unicode in storage VARCHAR input");
		}
	}
	Require(std::find(definition.tablets.begin(), definition.tablets.end(), tablet) != definition.tablets.end(),
	        "Unknown storage tablet");
	const auto count = kind == MutationKind::DELETE ? targets.size() : input.size();
	Require(kind == MutationKind::INSERT ? targets.empty() : targets.size() == count, "Invalid mutation targets");
	const auto policy = transaction.Head(table, tablet, true);
	uint64_t page_bytes = 0;
	vector<uint32_t> page_sizes;
	if (kind == MutationKind::INSERT && count) {
		// Original page admission precedes compression and any range/group partitioning.
		transaction.Charge(input.ColumnCount() * sizeof(uint32_t) * 4);
		page_bytes = OriginalPageBytes(input, policy, page_sizes);
		if (!transaction.compaction_options) {
			const auto coordinate = std::make_pair(table, tablet);
			if (!transaction.statement_base_bytes.count(coordinate)) {
				transaction.Charge(256);
			}
			auto &bytes = transaction.statement_base_bytes[coordinate];
			bytes = Add(bytes, page_bytes, UINT64_MAX);
			if (page_bytes > domain.options.max_private_base_bytes - transaction.PrivateBaseBytes()) {
				FinishInsertSources(transaction);
			}
		}
	}
	if (!count) {
		return;
	}
	transaction.TouchTablet(table, tablet);
	stage_profile.Mark(0);
	unique_ptr<Reservation> lookup_metadata;
	vector<string> encoded_targets;
	vector<string> delete_keys;
	if (kind != MutationKind::INSERT && !definition.primary_key_column) {
		const auto width = sizeof(string) + POSITION_TARGET_BYTES;
		Require(count <= transaction.Budget() / width, "Position targets exceed transaction budget");
		lookup_metadata = make_uniq<Reservation>(domain.manager, count * width);
		encoded_targets.reserve(count);
		for (const auto &target : targets) {
			Require(target.identity.catalog_id == domain.catalog && target.identity.table_id == table &&
			            target.location.tablet_id == tablet && target.identity.encoded_primary_key.empty() &&
			            target.position_proof == transaction.snapshot->PositionProof(table, target.location),
			        "Position does not belong to the transaction snapshot");
			encoded_targets.push_back(EncodeRowTarget(target));
		}
	} else if (kind != MutationKind::INSERT) {
		const auto limit = transaction.Budget();
		const auto key_limit = domain.options.max_metadata_bytes - ROW_TARGET_FIXED_BYTES;
		idx_t key_bytes = 0, primary_bytes = 0;
		if (validated.primary_index < columns.size()) {
			primary_bytes = PrimaryKeyBytes(input.data[validated.primary_index], limit, key_limit);
		}
		for (const auto &target : targets) {
			Require(target.position_proof.empty(), "Primary mutations require primary targets");
			Require(target.identity.encoded_primary_key.size() <= key_limit,
			        "Primary target exceeds the metadata read budget");
			key_bytes = Add(key_bytes, target.identity.encoded_primary_key.size(), limit);
			primary_bytes =
			    Add(primary_bytes, Add(target.identity.encoded_primary_key.size(), sizeof(string), limit), limit);
		}
		Require(primary_bytes <= limit / 16, "Primary preparation exceeds transaction budget");
		lookup_metadata = make_uniq<Reservation>(domain.manager, PrimaryLookupBytes(count, key_bytes, limit));
		vector<std::string_view> probes;
		probes.reserve(count);
		encoded_targets.reserve(count);
		std::unordered_set<std::string_view> unique;
		for (const auto &target : targets) {
			Require(unique.insert(target.identity.encoded_primary_key).second,
			        "A storage statement targeted the same row more than once");
			encoded_targets.push_back(EncodeRowTarget(target));
			transaction.write_metrics.primary_target_encoded_bytes += encoded_targets.back().size();
			Require(!transaction.pending.statement_targets.count(encoded_targets.back()),
			        "A storage statement targeted the same row more than once");
			probes.push_back(target.identity.encoded_primary_key);
		}
		const auto resolved = ResolveRows(*transaction.snapshot, &transaction.finished, &transaction.pending, table,
		                                  tablet, probes, {}, kind == MutationKind::DELETE ? &delete_keys : nullptr);
		for (idx_t i = 0; i < count; ++i) {
			const auto &target = targets[i];
			const auto &location = resolved[i];
			Require(location && target.identity.catalog_id == domain.catalog && target.identity.table_id == table &&
			            target.location.tablet_id == tablet && location->group_id == target.location.row_group_id &&
			            location->row_ordinal == target.location.ordinal,
			        "Storage target identity or layout is stale");
		}
	}
	stage_profile.Mark(1);
	idx_t offset = 0;
	while (offset < count) {
		RowGroupId id = kind == MutationKind::INSERT ? 0 : targets[offset].location.row_group_id;
		idx_t length = count - offset;
		if (kind == MutationKind::INSERT) {
			id = SelectAppendGroup(transaction, table, tablet, count, page_bytes,
			                       page_bytes >= DIRECT_INSERT_BASE_BYTES);
		} else {
			length = 1;
			while (length < count - offset && targets[offset + length].location.row_group_id == id) {
				++length;
			}
		}
		const bool slice = kind != MutationKind::DELETE && length != count;
		DataChunk selected;
		if (slice) {
			selected.InitializeEmpty(input.GetTypes());
			selected.Slice(input, offset, offset + length);
		}
		StageGroupData(transaction, table, tablet, id, kind, slice ? selected : input, columns,
		               kind == MutationKind::INSERT ? std::span<const RowTarget>() : targets.subspan(offset, length),
		               policy, &validated, page_sizes, page_bytes,
		               kind == MutationKind::INSERT ? std::span<string>()
		                                            : std::span<string>(encoded_targets).subspan(offset, length),
		               !delete_keys.empty() ? std::span<string>(delete_keys).subspan(offset, length)
		                                    : std::span<string>());
		offset += length;
	}
	stage_profile.Mark(2);
	stage_profile.Log("batch", kind, count, columns.size());
}

static void BindReadDataCache(ReadDataCache::State &bound, const SnapshotCore &snapshot, const MetadataChanges *overlay,
                              const StorageTableInfo &table, TabletId tablet, const StorageRowGroupInfo &row_group,
                              idx_t first, idx_t count, std::span<const uint32_t> columns, bool include_targets) {
	auto &cache = bound;
	if (!cache.snapshot) {
		cache.snapshot = &snapshot;
		cache.overlay = overlay;
		cache.table = table.table_id;
		cache.tablet = tablet;
		cache.group = row_group.row_group_id;
		cache.first = first;
		cache.count = count;
		cache.columns.assign(columns.begin(), columns.end());
		cache.targets = include_targets;
	} else {
		Require(cache.snapshot.get() == &snapshot && cache.overlay.get() == overlay && cache.table == table.table_id &&
		            cache.tablet == tablet && cache.group == row_group.row_group_id && cache.first == first &&
		            cache.count == count && cache.targets == include_targets &&
		            cache.columns.size() == columns.size() &&
		            std::equal(columns.begin(), columns.end(), cache.columns.begin()),
		        "Prepared read page identity changed");
	}
	if (!cache.policy) {
		cache.policy = ReadTabletHead(snapshot, overlay, table.table_id, tablet);
	}
}
void PrepareReadData(const SnapshotCore &snapshot, const MetadataChanges *overlay, const StorageTableInfo &table,
                     TabletId tablet, const StorageRowGroupInfo &row_group, idx_t first, idx_t count,
                     std::span<const uint32_t> columns, bool include_targets, ReadDataCache &prepared,
                     const std::function<void(idx_t, idx_t)> &charge_delta, optional_ptr<ScanReadMetrics> scan_metrics,
                     const std::function<void()> &check) {
	check();
	auto &cache = *prepared.state;
	BindReadDataCache(cache, snapshot, overlay, table, tablet, row_group, first, count, columns, include_targets);
	for (auto column : columns) {
		if (column == table.definition.primary_key_column) {
			continue;
		}
		for (idx_t range = first / row_group.delta_rows_per_range;
		     count && range <= (first + count - 1) / row_group.delta_rows_per_range; ++range) {
			check();
			VisitRange(
			    snapshot, overlay, table, tablet, row_group, column, range, KeyDomain::DELTA,
			    cache.policy->page_max_bytes, cache.preflight_metrics,
			    [](const DeltaRecordView &, optional_ptr<ReadDataCache::State::Delta>) {},
			    [&](idx_t bytes) {
				    charge_delta(bytes, MinValue<idx_t>(row_group.delta_rows_per_range,
				                                        row_group.row_count - range * row_group.delta_rows_per_range));
			    },
			    &cache, scan_metrics);
		}
	}
}

static void ReadDataImpl(optional_ptr<ReadDataCache::State> lookup_delta, const SnapshotCore &snapshot,
                         const MetadataChanges *overlay, const StorageTableInfo &table, TabletId tablet,
                         const StorageRowGroupInfo &row_group, idx_t first, idx_t count,
                         std::span<const uint32_t> columns, bool include_targets, StorageReadBatch &output,
                         Reservation &metadata, bool physical, std::optional<std::span<const uint32_t>> selection,
                         const std::function<void(idx_t, idx_t)> &charge_delta, bool selection_visible,
                         bool page_admitted, optional_ptr<ReadDataCache> prepared,
                         optional_ptr<ScanReadMetrics> scan_metrics, bool base_only, bool defer_targets,
                         bool require_base_transfer, unique_ptr<FileHandle> opened = nullptr,
                         optional_ptr<uint64_t> cursor_page_limit = nullptr,
                         optional_ptr<const migration::DeleteBitmap> empty_bitmap = nullptr) {
	ScanReadTimer read_time(scan_metrics, &ScanReadMetrics::read_data_ns);
	std::optional<ScanReadTimer> phase;
	auto start_phase = [&](uint64_t ScanReadMetrics::*counter) {
		phase.reset();
		if (scan_metrics) {
			phase.emplace(scan_metrics, counter);
		}
	};
	start_phase(&ScanReadMetrics::read_prepare_ns);
	if (empty_bitmap) {
		Require(!selection && !selection_visible && !physical && !include_targets && !prepared && page_admitted &&
		            empty_bitmap->group_id() == row_group.row_group_id &&
		            empty_bitmap->row_count() == row_group.row_count && !empty_bitmap->cardinality(),
		        "Invalid contiguous page visibility");
		selection_visible = true;
	}
	Require(!base_only || (physical && !include_targets && !selection && !prepared),
	        "Raw Base reads require physical unselected maintenance");
	optional_ptr<ReadDataCache::State> cache = prepared ? prepared->state.get() : nullptr;
	if (cache) {
		Require(selection_visible && selection && page_admitted, "Prepared read requires resolved page selections");
		BindReadDataCache(*cache, snapshot, overlay, table, tablet, row_group, first, count, columns, include_targets);
	}
	const auto &options = snapshot.domain->options;
	const auto page_limit = [&] {
		if (cursor_page_limit && *cursor_page_limit) {
			return *cursor_page_limit;
		}
		ScanReadTimer policy_time(scan_metrics, &ScanReadMetrics::read_policy_ns);
		const auto limit = cache ? cache->policy->page_max_bytes
		                         : ReadTabletHead(snapshot, overlay, table.table_id, tablet).page_max_bytes;
		if (cursor_page_limit) {
			*cursor_page_limit = limit;
		}
		return limit;
	}();
	Require(!physical || !include_targets, "Physical maintenance reads cannot request SQL targets");
	Require(!defer_targets || (include_targets && !physical), "Deferred targets require a logical target read");
	Require(first <= row_group.row_count && count <= row_group.row_count - first &&
	            (selection || page_admitted || count <= options.base.max_read_rows),
	        "Storage read range exceeds its row_group or batch budget");
	Require(!selection_visible || ((selection || empty_bitmap) && !physical),
	        "Only resolved probes may share visibility");
	const auto slots = selection ? selection->size() : count;
	Require(slots <= UINT32_MAX, "Selected read exceeds original row domain");
	auto ordinal_at = [&](idx_t slot) {
		return selection ? idx_t((*selection)[slot]) : first + slot;
	};
	vector<std::pair<uint32_t, idx_t>> selected_order;
	vector<uint32_t> ids(columns.begin(), columns.end());
	std::set<uint32_t> unique(ids.begin(), ids.end());
	Require(unique.size() == ids.size(), "Storage projection must contain distinct columns");
	if (include_targets && table.definition.primary_key_column &&
	    unique.insert(table.definition.primary_key_column).second) {
		ids.push_back(table.definition.primary_key_column);
	}
	vector<LogicalType> types;
	for (auto column : ids) {
		types.push_back(Column(table, column).type);
	}
	auto bytes_per_row = ReadMetadataBytesPerRow(options, table.definition, columns, include_targets);
	RequireStorageCapacity(slots <= metadata.bytes / bytes_per_row, "Storage read metadata exceeds budget");
	metadata.Take(slots * bytes_per_row);
	bool direct_slots = !selection;
	if (selection) {
		ScanReadTimer selection_time(scan_metrics, &ScanReadMetrics::read_selection_order_ns);
		// A complete ordered selection maps each original ordinal directly to its output slot.
		direct_slots = slots == count && !(cache && cache->index_rows);
		if (direct_slots && slots) {
			const auto rows = *selection;
			direct_slots = rows.front() == first && rows.back() == first + slots - 1;
			if (direct_slots) {
				// Accumulate all differences without a branch per ordinal.
				uint32_t difference = 0;
				const auto start = rows.front();
				for (idx_t slot = 0; slot < slots; ++slot) {
					difference |= rows[slot] ^ (start + uint32_t(slot));
				}
				direct_slots = difference == 0;
			}
		}
		if (!direct_slots) {
			selected_order.reserve(slots);
			bool ordered = true;
			for (idx_t slot = 0; slot < slots; ++slot) {
				const auto row = ordinal_at(slot);
				Require(row >= first && row - first < count, "Selected row is outside its original page");
				if (slot && selected_order.back().first > row) {
					ordered = false;
				}
				selected_order.emplace_back(uint32_t(row), slot);
			}
			if (!ordered) {
				std::sort(selected_order.begin(), selected_order.end());
			}
		}
	}
	DataChunk staging;
	// A complete Base chunk supplies its own writable vectors.
	auto ensure_staging = [&] {
		if (staging.ColumnCount() || types.empty()) {
			return;
		}
		ScanReadTimer staging_time(scan_metrics, &ScanReadMetrics::read_staging_init_ns);
		staging.Initialize(snapshot.domain->manager.GetBufferAllocator(), types, MaxValue<idx_t>(slots, 1));
		for (auto &column : staging.data) {
			FlatVector::SetSize(column, slots);
			FlatVector::ValidityMutable(column).SetAllInvalid(slots);
		}
	};
	auto value_orders = [&] {
		ScanReadTimer order_time(scan_metrics, &ScanReadMetrics::read_order_init_ns);
		return vector<vector<Order>>(ids.size());
	}();
	Order common_order {};
	auto materialize_orders = [&](idx_t column) -> vector<Order> & {
		auto &orders = value_orders[column];
		if (orders.empty()) {
			orders.assign(slots, common_order);
		}
		return orders;
	};
	StorageReadMetrics metrics =
	    cache ? std::exchange(cache->preflight_metrics, StorageReadMetrics {}) : StorageReadMetrics {};
	const RowGroupCoordinate coordinate {table.table_id, tablet, row_group.row_group_id};
	std::span<const BaseEntry> private_bases;
	if (overlay) {
		const auto found = overlay->bases.find(coordinate);
		if (found != overlay->bases.end()) {
			private_bases = found->second;
		}
	}
	const auto committed_bases = [&] {
		ScanReadTimer manifest_time(scan_metrics, &ScanReadMetrics::read_manifest_ns);
		ScanReadTimer fetch_time(scan_metrics, &ScanReadMetrics::read_manifest_fetch_ns);
		if (scan_metrics) {
			++scan_metrics->base_manifest_fetches;
		}
		auto entries =
		    snapshot.Bases(coordinate, nullptr, BaseReadScope {row_group.row_group_id, count, first}, private_bases);
		if (scan_metrics) {
			scan_metrics->base_manifest_entries_copied += entries.size();
		}
		return entries;
	}();
	if (!cache || cache->bases.empty()) {
		ScanReadTimer coverage_time(scan_metrics, &ScanReadMetrics::read_manifest_ns);
		CheckBaseCoverage(row_group, table.definition, ids, first, count, committed_bases, private_bases, scan_metrics);
	}
	bool has_base_values = false;
	auto read_bases = [&](const vector<BaseEntry> &entries) {
		for (const auto &entry : entries) {
			const auto begin = MaxValue(first, entry.scope.first_row);
			const auto end = MinValue(first + count, entry.scope.first_row + entry.scope.row_count);
			if (begin >= end) {
				continue;
			}
			std::optional<ScanReadTimer> bind_time;
			if (scan_metrics) {
				bind_time.emplace(scan_metrics, &ScanReadMetrics::read_base_bind_ns);
			}
			vector<BaseColumnSpec> projection;
			vector<idx_t> projected_columns;
			for (idx_t column = 0; column < ids.size(); ++column) {
				if (std::binary_search(entry.columns.begin(), entry.columns.end(), ids[column])) {
					projection.push_back({ids[column], types[column]});
					projected_columns.push_back(column);
				}
			}
			const auto &anchor = table.definition.columns.front();
			const bool anchor_only =
			    ids.empty() && std::binary_search(entry.columns.begin(), entry.columns.end(), anchor.column_id);
			if (anchor_only) {
				projection.push_back({anchor.column_id, anchor.type});
			}
			auto base_options = snapshot.domain->BaseOptions(page_limit);
			if (selection || page_admitted) {
				base_options.max_read_rows = MaxValue<idx_t>(base_options.max_read_rows, cache ? count : slots);
			}
			unique_ptr<StorageBaseReader> transient;
			optional_ptr<StorageBaseReader> source;
			bool validate = true;
			if (cache) {
				auto &cached = cache->bases[entry.Object()];
				validate = !cached;
				if (!cached) {
					cached = make_uniq<StorageBaseReader>(snapshot, tablet, entry, std::move(projection), base_options,
					                                      std::move(opened));
					// Full-page preflight is consumed once; selected-row readers reuse immutable decoded pages.
					if (cache->index_rows) {
						cached->RetainDecodedPages(cache->owner);
					}
				}
				source = cached.get();
			} else {
				transient = make_uniq<StorageBaseReader>(snapshot, tablet, entry, std::move(projection), base_options,
				                                         std::move(opened));
				source = transient.get();
			}
			auto &reader = *source;
			const auto before = reader.Metrics();
			if (validate && !overlay && reader.HasOriginalDirectoryProof(table, row_group, scan_metrics)) {
				validate = false;
			}
			if (validate) {
				for (auto column : projected_columns) {
					CheckBasePageDirectory(reader, row_group, table.definition, entry, ids[column], committed_bases,
					                       private_bases, scan_metrics);
				}
				if (anchor_only) {
					CheckBasePageDirectory(reader, row_group, table.definition, entry, anchor.column_id,
					                       committed_bases, private_bases, scan_metrics);
				}
				if (!overlay && (!projected_columns.empty() || anchor_only)) {
					reader.RememberOriginalDirectoryProof(table, row_group, scan_metrics);
				}
			}
			bind_time.reset();
			DataChunk chunk;
			vector<uint32_t> base_rows;
			vector<idx_t> base_slots;
			// A verified identity selection remains contiguous within each Base intersection.
			if (!direct_slots) {
				for (idx_t slot = 0; slot < slots; ++slot) {
					const auto row = ordinal_at(slot);
					if (row >= begin && row < end) {
						base_rows.push_back(uint32_t(row));
						base_slots.push_back(slot);
					}
				}
			}
			if (!projected_columns.empty()) {
				ScanReadTimer fetch_time(scan_metrics, &ScanReadMetrics::read_base_fetch_ns);
				if (!direct_slots) {
					reader.ReadSelected(base_rows, chunk, scan_metrics);
				} else {
					reader.ReadRange(begin, end - begin, chunk, scan_metrics);
				}
			}
			++metrics.base_ranges;
			metrics.base_decoded_pages += reader.Metrics().pages_decoded - before.pages_decoded;
			metrics.base_payload_bytes += reader.Metrics().payload_bytes - before.payload_bytes;
			ScanReadTimer scatter_time(scan_metrics, &ScanReadMetrics::base_scatter_ns);
			const auto order = BaseOrder(entry);
			const bool complete =
			    !has_base_values && slots > 0 && (selection || (begin == first && end - first == count)) &&
			    !projected_columns.empty() && projected_columns.size() == ids.size() && chunk.size() == slots &&
			    std::all_of(chunk.data.begin(), chunk.data.end(),
			                [](const Vector &column) { return column.GetVectorType() == VectorType::FLAT_VECTOR; });
			Require(!require_base_transfer || complete, "Admitted Base chunk cannot transfer its complete output");
			if (complete) {
				staging.Move(chunk);
				common_order = order;
				if (scan_metrics) {
					++scan_metrics->base_chunks_reused;
					scan_metrics->base_cells_reused += slots * projected_columns.size();
				}
				has_base_values = true;
				continue;
			}
			if (!projected_columns.empty()) {
				ensure_staging();
			}
			vector<vector<ColumnScatterPosition>> positions(projected_columns.size());
			if (chunk.size()) {
				for (auto column : projected_columns) {
					materialize_orders(column);
				}
			}
			for (idx_t index = 0; index < chunk.size(); ++index) {
				const auto slot = direct_slots ? begin + index - first : base_slots[index];
				for (idx_t projected = 0; projected < projected_columns.size(); ++projected) {
					const auto column = projected_columns[projected];
					if (order > value_orders[column][slot]) {
						positions[projected].push_back({index, slot});
						value_orders[column][slot] = order;
					}
				}
			}
			for (idx_t projected = 0; projected < projected_columns.size(); ++projected) {
				ScatterStorageColumn(chunk.data[projected], positions[projected],
				                     staging.data[projected_columns[projected]]);
				if (scan_metrics) {
					scan_metrics->base_cells_scattered += positions[projected].size();
				}
			}
			has_base_values = has_base_values || (!projected_columns.empty() && chunk.size() != 0);
		}
	};
	std::optional<migration::DeleteBitmap> deleted;
	start_phase(&ScanReadMetrics::read_visibility_ns);
	if (!selection_visible && !base_only) {
		deleted.emplace(ReadDeleted(snapshot, overlay, table.table_id, tablet, row_group, metadata));
	}
	start_phase(&ScanReadMetrics::read_base_ns);
	read_bases(committed_bases);
	if (overlay) {
		auto bases = overlay->bases.find(coordinate);
		if (bases != overlay->bases.end()) {
			read_bases(bases->second);
		}
	}
	ensure_staging();
	start_phase(&ScanReadMetrics::read_delta_ns);
	for (idx_t range = first / row_group.delta_rows_per_range;
	     !base_only && count && range <= (first + count - 1) / row_group.delta_rows_per_range; ++range) {
		for (idx_t column = 0; column < ids.size(); ++column) {
			if (ids[column] == table.definition.primary_key_column) {
				continue;
			}
			auto &orders = value_orders[column];
			const bool all_values_present = orders.empty() && common_order != Order {};
			auto mark_value = [&](idx_t slot) {
				// Delta is applied after all Base versions; only missing-value detection remains.
				if (!all_values_present) {
					materialize_orders(column)[slot] = Order {UINT64_MAX - 1, 0, 0};
				}
			};
			auto scatter = [&](const ColumnPageView &page, std::span<const ColumnScatterPosition> positions,
			                   optional_ptr<unique_ptr<Vector>> retained) {
				unique_ptr<Vector> transient;
				auto &decoded = retained ? *retained : transient;
				if (!decoded) {
					ScanReadTimer decode_time(scan_metrics, &ScanReadMetrics::delta_value_decode_ns);
					decoded = make_uniq<Vector>(types[column], nullptr);
					DecodeColumnPage(page, snapshot.domain->manager.GetBufferAllocator(), *decoded, page_limit);
					if (scan_metrics) {
						++scan_metrics->delta_pages_decoded;
						scan_metrics->delta_rows_decoded += page.row_count;
					}
					Require(decoded->GetType() == types[column], "Delta column type does not match schema");
					++metrics.delta_decoded_pages;
					metrics.delta_decoded_bytes += page.decoded_length;
				}
				{
					ScanReadTimer scatter_time(scan_metrics, &ScanReadMetrics::delta_scatter_ns);
					ScatterStorageColumn(*decoded, positions, staging.data[column]);
				}
				metrics.delta_scattered_values += positions.size();
			};
			auto delta_cache = lookup_delta ? lookup_delta : cache;
			VisitRange(
			    snapshot, overlay, table, tablet, row_group, ids[column], range, KeyDomain::DELTA, page_limit, metrics,
			    [&](const DeltaRecordView &record, optional_ptr<ReadDataCache::State::Delta> retained) {
				    const bool direct = direct_slots && !retained;
				    std::array<uint32_t, 256> batch;
				    idx_t first_source = 0;
				    vector<idx_t> targets;
				    vector<ColumnScatterPosition> positions;
				    {
					    ScanReadTimer positions_time(scan_metrics, &ScanReadMetrics::delta_positions_ns);
					    if (retained && delta_cache->index_rows) {
						    for (const auto &probe : selected_order) {
							    const auto found = retained->indexes.find(probe.first);
							    if (found != retained->indexes.end()) {
								    positions.push_back({found->second, probe.second});
								    mark_value(probe.second);
							    }
						    }
					    } else {
						    const auto &ordinals = record.Positions();
						    auto position = ordinals.begin();
						    auto next_selected = selected_order.begin();
						    auto selection_less = [&](const std::pair<uint32_t, idx_t> &probe, uint32_t value) {
							    if (scan_metrics) {
								    ++scan_metrics->delta_selection_comparisons;
							    }
							    return probe.first < value;
						    };
						    auto find_selected = [&](uint32_t value) {
							    auto begin = next_selected;
							    const auto end = selected_order.end();
							    if (begin == end || !selection_less(*begin, value)) {
								    return begin;
							    }
							    idx_t step = 1;
							    for (;;) {
								    const auto remaining = idx_t(end - begin);
								    const auto probe = begin + MinValue(step, remaining);
								    if (probe == end || !selection_less(*probe, value)) {
									    return std::lower_bound(begin + 1, probe, value, selection_less);
								    }
								    begin = probe;
								    step = MinValue<idx_t>(step * 2, idx_t(end - begin));
							    }
						    };
						    if (count && position.move_equalorlarger(uint32_t(first))) {
							    idx_t index = ordinals.rank(*position) - 1;
							    const auto end = ordinals.rank(uint32_t(first + count - 1));
							    if (direct && index < end) {
								    first_source = index;
								    targets.resize(end - index);
								    if (targets.size() == count) {
									    // Every ordinal in this window is present, in rank order.
									    std::iota(targets.begin(), targets.end(), idx_t(0));
									    index = end;
								    } else if (scan_metrics) {
									    scan_metrics->delta_position_ordinals_examined += targets.size();
								    }
								    while (index < end) {
									    const auto size = uint32_t(MinValue<idx_t>(batch.size(), end - index));
									    const auto read =
									        roaring::api::roaring_uint32_iterator_read(&position.i, batch.data(), size);
									    Require(read == size, "Incomplete Delta position range");
									    for (idx_t i = 0; i < size; ++i) {
										    targets[index - first_source + i] = batch[i] - first;
									    }
									    index += size;
								    }
								    if (!all_values_present) {
									    for (auto slot : targets) {
										    mark_value(slot);
									    }
								    }
							    } else if (!direct_slots && end - index == count) {
								    // Distinct Delta ordinals fill the interval, so every selected row has a known
								    // rank.
								    positions.reserve(selected_order.size());
								    for (const auto &probe : selected_order) {
									    positions.push_back({index + (probe.first - first), probe.second});
									    mark_value(probe.second);
								    }
								    index = end;
							    } else if (!direct_slots && !selected_order.empty() &&
							               selected_order.size() <= (end - index) / 64) {
								    // Probe sparse selections instead of walking many unrelated Delta ordinals.
								    for (const auto &probe : selected_order) {
									    const auto source = ordinals.getIndex(probe.first);
									    if (source >= 0) {
										    positions.push_back({idx_t(source), probe.second});
										    mark_value(probe.second);
									    }
								    }
								    index = end;
							    } else if (direct_slots && index < end) {
								    positions.reserve(end - index);
							    }
							    for (; index < end; ++position, ++index) {
								    const auto ordinal = *position;
								    if (scan_metrics) {
									    ++scan_metrics->delta_position_ordinals_examined;
								    }
								    if (!direct_slots) {
									    auto found = find_selected(ordinal);
									    for (; found != selected_order.end() && found->first == ordinal; ++found) {
										    positions.push_back({index, found->second});
										    mark_value(found->second);
									    }
									    next_selected = found;
								    } else {
									    const auto slot = ordinal - first;
									    positions.push_back({index, slot});
									    mark_value(slot);
								    }
							    }
						    }
					    }
				    }
				    const bool indexed =
				        !direct && !retained && !positions.empty() &&
				        (types[column] == LogicalType::BIGINT || types[column] == LogicalType::DOUBLE ||
				         types[column] == LogicalType::VARCHAR);
				    if (indexed || (direct && (!targets.empty() || (selection_visible && slots)))) {
					    const auto &page = record.Values();
					    auto &allocator = snapshot.domain->manager.GetBufferAllocator();
					    // Ordinals have been copied out, so the bitmap can reuse their scratch space.
					    std::span<uint8_t> scratch(reinterpret_cast<uint8_t *>(batch.data()),
					                               batch.size() * sizeof(uint32_t));
					    if (indexed) {
						    ScatterSelectedPageInto(page, allocator, staging.data[column], positions, page_limit,
						                            scan_metrics, scratch);
					    } else {
						    ScatterColumnRangeInto(page, allocator, staging.data[column], first_source, targets,
						                           page_limit, scan_metrics, scratch);
					    }
					    if (scan_metrics) {
						    ++scan_metrics->delta_pages_decoded;
						    scan_metrics->delta_rows_decoded += page.row_count;
					    }
					    ++metrics.delta_decoded_pages;
					    metrics.delta_decoded_bytes += page.decoded_length;
					    metrics.delta_scattered_values += indexed ? positions.size() : targets.size();
				    } else if (!direct && (!positions.empty() || (selection_visible && slots))) {
					    scatter(record.Values(), positions, retained ? &retained->decoded : nullptr);
				    }
			    },
			    [&](idx_t bytes) {
				    if (charge_delta) {
					    charge_delta(bytes,
					                 MinValue<idx_t>(row_group.delta_rows_per_range,
					                                 row_group.row_count - range * row_group.delta_rows_per_range));
				    }
			    },
			    delta_cache, scan_metrics, bool(lookup_delta));
		}
	}
	start_phase(&ScanReadMetrics::read_visibility_ns);
	// A default SelectionVector maps each output slot to itself, including repeated probes.
	SelectionVector active;
	idx_t selected = slots;
	const bool all_visible = base_only || selection_visible || deleted->cardinality() == 0;
	const bool complete =
	    ids.empty() || (common_order != Order {} && std::all_of(value_orders.begin(), value_orders.end(),
	                                                            [](const auto &orders) { return orders.empty(); }));
	if (!all_visible || !complete) {
		vector<uint32_t> visible_rows;
		vector<uint8_t> visible_probes;
		if (!all_visible && selection) {
			auto visible = deleted->ProbeVisible(*selection);
			Require(visible.ok(), "Invalid selected bitmap probes");
			visible_probes = std::move(visible.value());
		} else if (!all_visible) {
			auto visible = deleted->SelectVisible(uint32_t(first), uint32_t(count));
			Require(visible.ok(), "Invalid bitmap visibility range");
			visible_rows = std::move(visible.value());
		}
		active.Initialize(slots);
		selected = 0;
		idx_t next_visible = 0;
		for (idx_t index = 0; index < slots; ++index) {
			const bool alive =
			    all_visible || (selection ? visible_probes[index] != 0
			                              : next_visible < visible_rows.size() && visible_rows[next_visible] == index);
			next_visible += alive;
			if (alive && !complete) {
				for (idx_t column = 0; column < ids.size(); ++column) {
					const auto &orders = value_orders[column];
					Require((orders.empty() ? common_order : orders[index]) != Order {},
					        "A visible storage row has no value for a projected column");
				}
			}
			if (physical || alive) {
				active.set_index(selected++, index);
			}
		}
	}
	if (include_targets && !table.definition.primary_key_column) {
		metadata.Take(selected * (sizeof(string) + POSITION_PROOF_BYTES));
		output.targets.reserve(output.targets.size() + selected);
		for (idx_t index = 0; index < selected; ++index) {
			const RowLocation location {tablet, row_group.row_group_id, ordinal_at(active.get_index(index))};
			output.targets.push_back({{snapshot.domain->catalog, table.table_id, {}},
			                          location,
			                          snapshot.PositionProof(table.table_id, location)});
		}
	} else if (include_targets) {
		ScanReadTimer target_time(scan_metrics, &ScanReadMetrics::read_targets_ns);
		const auto pk_index = std::find(ids.begin(), ids.end(), table.definition.primary_key_column) - ids.begin();
		auto primary = Vector::Ref(staging.data[pk_index]);
		if (selected != slots) {
			primary.Slice(active, selected);
		}
		// Determine a safe physical prefix before allocating any encoded keys.
		// The caller may retry that prefix against the same immutable snapshot.
		{
			ScanReadTimer capacity_time(scan_metrics, &ScanReadMetrics::read_target_capacity_ns);
			if (primary.GetType() == LogicalType::BIGINT) {
				CheckTargetCapacity<int64_t>(primary, active, slots, bytes_per_row, metadata.bytes);
			} else {
				CheckTargetCapacity<string_t>(primary, active, slots, bytes_per_row, metadata.bytes);
			}
		}
		idx_t key_bytes;
		{
			ScanReadTimer preflight_time(scan_metrics, &ScanReadMetrics::read_target_preflight_ns);
			key_bytes = PrimaryKeyBytes(primary, metadata.bytes - metadata.used, metadata.bytes - metadata.used);
		}
		if (defer_targets) {
			metadata.Take(key_bytes);
			// Compact hidden PK data so its retained owner cannot keep an uncharged decoded page alive.
			DataChunk compact;
			compact.Initialize(snapshot.domain->manager.GetBufferAllocator(), {primary.GetType()},
			                   MaxValue<idx_t>(selected, 1));
			VectorOperations::Copy(primary, compact.data[0], selected, 0, 0);
			FlatVector::SetSize(compact.data[0], selected);
			vector<uint32_t> ordinals;
			ordinals.reserve(selected);
			for (idx_t index = 0; index < selected; ++index) {
				ordinals.push_back(uint32_t(ordinal_at(active.get_index(index))));
			}
			output.SetValidatedTargets({snapshot.domain->catalog, table.table_id, {}},
			                           {tablet, row_group.row_group_id, 0}, Vector::Ref(compact.data[0]),
			                           std::move(ordinals), key_bytes - selected * sizeof(string));
		} else {
			ScanReadTimer build_time(scan_metrics, &ScanReadMetrics::read_target_encode_build_ns);
			output.targets.reserve(output.targets.size() + selected);
			idx_t index = 0;
			auto append = [&](string &&key) {
				metadata.Take(Add(key.size(), sizeof(string), metadata.bytes));
				if (scan_metrics) {
					scan_metrics->target_keys_encoded++;
				}
				const auto slot = active.get_index(index++);
				output.targets.push_back({{snapshot.domain->catalog, table.table_id, std::move(key)},
				                          {tablet, row_group.row_group_id, ordinal_at(slot)}});
				if (scan_metrics) {
					scan_metrics->targets_constructed++;
				}
			};
			if (primary.GetType() == LogicalType::BIGINT) {
				EncodeValidatedPrimaryKeys<int64_t>(primary, append);
			} else {
				EncodeValidatedPrimaryKeys<string_t>(primary, append);
			}
		}
	}
	start_phase(&ScanReadMetrics::read_output_ns);
	if (columns.empty()) {
		output.data.InitializeEmpty({});
	} else if (selected == slots) {
		if (ids.size() != columns.size()) {
			DataChunk hidden;
			staging.Split(hidden, columns.size());
		}
		output.data.Move(staging);
	} else {
		types.resize(columns.size());
		output.data.Initialize(snapshot.domain->manager.GetBufferAllocator(), types, MaxValue<idx_t>(selected, 1));
		for (idx_t column = 0; column < columns.size(); ++column) {
			auto &destination = output.data.data[column];
			VectorOperations::Copy(staging.data[column], destination, active, selected, 0, 0);
			FlatVector::SetSize(destination, selected);
		}
		if (scan_metrics) {
			scan_metrics->output_cells_copied += selected * columns.size();
		}
	}
	output.data.SetChildCardinality(selected);
	start_phase(&ScanReadMetrics::read_cleanup_ns);
	output.metrics = metrics;
}

void ReadData(const SnapshotCore &snapshot, const MetadataChanges *overlay, const StorageTableInfo &table,
              TabletId tablet, const StorageRowGroupInfo &row_group, idx_t first, idx_t count,
              std::span<const uint32_t> columns, bool include_targets, StorageReadBatch &output, Reservation &metadata,
              bool physical, std::optional<std::span<const uint32_t>> selection,
              const std::function<void(idx_t, idx_t)> &charge_delta, bool selection_visible, bool page_admitted,
              optional_ptr<ReadDataCache> prepared, optional_ptr<ScanReadMetrics> scan_metrics, bool base_only,
              bool defer_targets, bool require_base_transfer, unique_ptr<FileHandle> opened,
              optional_ptr<uint64_t> cursor_page_limit, optional_ptr<const migration::DeleteBitmap> empty_bitmap) {
	ReadDataImpl(nullptr, snapshot, overlay, table, tablet, row_group, first, count, columns, include_targets, output,
	             metadata, physical, selection, charge_delta, selection_visible, page_admitted, prepared, scan_metrics,
	             base_only, defer_targets, require_base_transfer, std::move(opened), cursor_page_limit, empty_bitmap);
}

idx_t ReadPageWorkspaceBound(const StorageTableInfo &table, const StorageRowGroupInfo &group, idx_t first,
                             std::span<const uint32_t> columns, bool include_targets, idx_t selected,
                             idx_t multiplicity, idx_t limit, bool sequential_base_pages,
                             optional_ptr<idx_t> transient_bytes) {
	Require(first <= UINT32_MAX, "Read has no original primary page");
	const auto page = migration::codec::FindGroupPrimaryPage(group, uint32_t(first));
	Require(page, "Read has no original primary page");
	vector<uint32_t> ids(columns.begin(), columns.end());
	if (include_targets && table.definition.primary_key_column &&
	    std::find(ids.begin(), ids.end(), table.definition.primary_key_column) == ids.end()) {
		ids.push_back(table.definition.primary_key_column);
	}
	idx_t work = 0;
	auto bound = [&](idx_t count, idx_t width) {
		if (!width || count > (limit - work) / width) {
			throw StorageWorkspaceCapacityException(
			    "Read page exceeds workspace: used=%llu count=%llu width=%llu limit=%llu "
			    "first=%llu selected=%llu columns=%llu sequential=%u",
			    work, count, width, limit, first, selected, ids.size(), uint32_t(sequential_base_pages));
		}
		work += count * width;
	};
	const auto column_count = ids.size();
	bound(1, 65536);
	if (include_targets && !table.definition.primary_key_column) {
		// Match the retained target allowance even when DELETE projects no user columns.
		bound(selected, ROW_TARGET_FIXED_BYTES + POSITION_PROOF_BYTES * 4);
	}
	if (column_count) {
		bound(page->row_count + selected, column_count * 256);
	} else {
		bound(selected + 1, 256);
	}
	const auto chunks = (uint64_t(page->first_row_ordinal) + page->row_count - 1) / group.delta_rows_per_range -
	                    page->first_row_ordinal / group.delta_rows_per_range + 1;
	if (column_count) {
		bound(column_count, chunks * 512);
	}
	idx_t next_physical = 0;
	idx_t scratch_bytes = 0;
	for (auto id : ids) {
		if (next_physical >= table.definition.columns.size() ||
		    table.definition.columns[next_physical].column_id != id) {
			const auto physical = std::find_if(table.definition.columns.begin(), table.definition.columns.end(),
			                                   [&](const StorageColumn &spec) { return spec.column_id == id; });
			Require(physical != table.definition.columns.end(), "Unknown page column");
			next_physical = physical - table.definition.columns.begin();
		}
		const auto source = migration::codec::FindGroupPage(group, uint32_t(next_physical), page->page_ordinal);
		++next_physical;
		Require(source, "Selected column has no original page");
		if (sequential_base_pages) {
			// Source and output vectors remain live; encoded/decode scratch is local to one column page.
			bound(source->page_bytes, 4 + multiplicity * 4);
			scratch_bytes = MaxValue(scratch_bytes, idx_t(source->page_bytes));
		} else {
			bound(source->page_bytes, 16 + multiplicity * 4);
		}
	}
	bound(scratch_bytes, 12);
	if (transient_bytes) {
		*transient_bytes = scratch_bytes * 12;
	}
	return work;
}

void LookupColumnsData(const SnapshotCore &snapshot, const MetadataChanges *overlay, const StorageTableInfo &table,
                       TabletId tablet, const Vector &input_keys, std::span<const uint32_t> projection,
                       const ReadRequestOptions &options, ColumnLookupResult &result, Reservation &retained) {
	Require(options.max_workspace_bytes > 0 && options.max_workspace_bytes <= uint64_t(INT64_MAX),
	        "Invalid lookup workspace limit");
	const auto limit = idx_t(options.max_workspace_bytes);
	auto stop = [&]() {
		if (options.stop_token.stop_requested()) {
			throw InterruptException("Storage lookup cancelled");
		}
	};
	stop();
	Require(table.definition.primary_key_column, "Primary lookup requires a primary key");
	Require(input_keys.size() <= UINT32_MAX && input_keys.GetType() == table.definition.columns.front().type,
	        "Lookup keys do not match the primary schema");
	Require(std::find(table.definition.tablets.begin(), table.definition.tablets.end(), tablet) !=
	            table.definition.tablets.end(),
	        "Unknown storage tablet");
	const auto key_bytes = PrimaryKeyBytes(input_keys, limit, 1024);
	auto planning = Add(65536, table.definition.columns.size() * 256, limit);
	RequireStorageCapacity(input_keys.size() <= limit / 1024, "Lookup probe count exceeds workspace");
	planning = Add(planning, input_keys.size() * 1024, limit);
	if (input_keys.GetType() == LogicalType::VARCHAR) {
		planning = Add(planning, (key_bytes - input_keys.size() * sizeof(string)) * 4, limit);
	}
	retained.Resize(planning);
	std::set<uint32_t> seen;
	if (projection.empty() && options.lookup_all_values_when_projection_empty) {
		for (idx_t column = 1; column < table.definition.columns.size(); ++column) {
			result.projection.push_back(table.definition.columns[column].column_id);
		}
	} else {
		for (auto column : projection) {
			Column(table, column);
			Require(column != table.definition.primary_key_column && seen.insert(column).second,
			        "Invalid lookup projection");
			result.projection.push_back(column);
		}
	}
	vector<uint32_t> columns {table.definition.primary_key_column};
	columns.insert(columns.end(), result.projection.begin(), result.projection.end());
	vector<LogicalType> types;
	for (auto id : columns) {
		types.push_back(Column(table, id).type);
	}
	auto keys = CollectValidatedPrimaryKeys(input_keys);
	vector<std::string_view> views;
	views.reserve(keys.size());
	for (const auto &key : keys) {
		views.push_back(key);
	}
	idx_t resident = planning;
	std::unordered_map<RowGroupId, StorageRowGroupInfo> groups;
	auto retain_group = [&](const StorageRowGroupInfo &group) {
		const auto valid = migration::codec::ValidateGroup(table.definition.columns.size(), group);
		Require(valid.ok(), valid.ok() ? "" : valid.error().message.c_str());
		const auto descriptor_bytes = Add(40, group.pages.size() * 20, limit);
		RequireStorageCapacity(descriptor_bytes <= limit / 16 && group.row_count <= limit / 64,
		                       "Lookup group exceeds workspace");
		const auto charge = Add(65536, Add(descriptor_bytes * 16, group.row_count * 64, limit), limit);
		resident = Add(resident, charge, limit);
		retained.Resize(Add(retained.bytes, charge, limit));
		groups.emplace(group.row_group_id, group);
	};
	unique_ptr<FileHandle> opened;
	const auto locations =
	    ResolveRows(snapshot, overlay, nullptr, table.table_id, tablet, views, retain_group, nullptr, nullptr, &opened);
	stop();
	using PageId = std::pair<RowGroupId, uint32_t>;
	std::map<PageId, vector<std::pair<uint32_t, idx_t>>> pages;
	for (idx_t probe = 0; probe < locations.size(); ++probe) {
		if (!locations[probe]) {
			continue;
		}
		const auto &group = groups.at(locations[probe]->group_id);
		const auto ordinal = locations[probe]->row_ordinal;
		const auto first = migration::codec::FindGroupPrimaryPage(group, ordinal);
		Require(first, "Lookup row has no original primary page");
		pages[{group.row_group_id, first->page_ordinal}].push_back({ordinal, result.positions.size()});
		result.positions.push_back(probe);
	}
	constexpr idx_t fixed_header = 65536;
	if (pages.size() > 1) {
		stop();
		// Each retained page and the gathered output need a header even with no payload.
		RequireStorageCapacity(pages.size() < (limit - resident) / fixed_header,
		                       "Lookup page headers exceed workspace");
	}
	vector<unique_ptr<DataChunk>> batches;
	vector<vector<ColumnScatterPosition>> output_positions;
	idx_t output_payload = 0;
	// One scratch reservation can hold one value column in one Delta range across primary pages.
	std::shared_ptr<Reservation> scratch_owner;
	std::optional<ReadDataCache> lookup;
	for (auto it = pages.begin(); it != pages.end(); ++it) {
		const auto &entry = *it;
		stop();
		const auto &group = groups.at(entry.first.first);
		const auto page = migration::codec::FindGroupPage(group, 0, entry.first.second);
		Require(page, "Lookup primary page disappeared");
		bool share_next = false;
		const auto next = std::next(it);
		if (columns.size() == 2 && next != pages.end() && next->first.first == entry.first.first &&
		    group.delta_rows_per_range) {
			const auto following = migration::codec::FindGroupPage(group, 0, next->first.second);
			Require(following, "Lookup primary page disappeared");
			share_next = page->first_row_ordinal / group.delta_rows_per_range ==
			             (idx_t(following->first_row_ordinal) + following->row_count - 1) / group.delta_rows_per_range;
		}
		vector<uint32_t> selected;
		vector<ColumnScatterPosition> output;
		selected.reserve(entry.second.size());
		output.reserve(entry.second.size());
		bool increasing = true;
		for (idx_t i = 0; i < entry.second.size(); ++i) {
			const auto ordinal = entry.second[i].first;
			if (i && ordinal <= selected.back()) {
				increasing = false;
			}
			selected.push_back(ordinal);
			output.push_back({i, entry.second[i].second});
		}
		idx_t multiplicity = 1;
		if (!increasing) {
			auto sorted = selected;
			std::sort(sorted.begin(), sorted.end());
			idx_t run = 0;
			uint32_t previous = 0;
			for (auto row : sorted) {
				run = run && row == previous ? run + 1 : 1;
				previous = row;
				multiplicity = MaxValue(multiplicity, run);
			}
		}
		idx_t work = 0;
		auto bound = [&](idx_t count, idx_t width) {
			RequireStorageCapacity(width > 0 && count <= (limit - resident - work) / width,
			                       "Lookup page exceeds workspace");
			work += count * width;
		};
		work = ReadPageWorkspaceBound(table, group, page->first_row_ordinal, columns, false, selected.size(),
		                              multiplicity, limit - resident, true);
		StorageReadBatch batch;
		{
			if (lookup && scratch_owner->bytes > limit - resident - work) {
				lookup.reset();
				scratch_owner.reset();
			}
			if (share_next && !lookup) {
				scratch_owner = std::make_shared<Reservation>(snapshot.domain->manager, 0);
				lookup.emplace(scratch_owner, false);
			}
			Reservation page_charge(snapshot.domain->manager, work);
			idx_t delta_scratch = 0;
			auto delta_charge = [&](idx_t bytes, idx_t rows) {
				stop();
				const auto scratch = Add(rows * 512, bytes * 16, limit);
				bound(bytes, multiplicity * 4);
				if (scratch > delta_scratch) {
					bound(scratch - delta_scratch, 1);
				}
				delta_scratch = MaxValue(delta_scratch, scratch);
				if (lookup) {
					scratch_owner->Resize(delta_scratch);
				}
				page_charge.Resize(work - (lookup ? delta_scratch : 0));
			};
			ReadDataImpl(lookup ? lookup->state.get() : nullptr, snapshot, overlay, table, tablet, group,
			             page->first_row_ordinal, page->row_count, columns, false, batch, page_charge, false,
			             std::span<const uint32_t>(selected), delta_charge, true, false, nullptr, nullptr, false, false,
			             false, std::move(opened));
			Require(batch.data.size() == selected.size(), "Lookup visibility changed inside the captured view");
		}
		const auto header = Add(fixed_header, (selected.size() + 1) * columns.size() * 256, limit);
		idx_t payload = 0;
		for (auto &column : batch.data.data) {
			payload = Add(payload, ColumnPageDecodedSize(column, 0, batch.data.size(), idx_t(INT32_MAX)), limit);
		}
		RequireStorageCapacity(payload <= limit / 4, "Lookup retained output exceeds workspace");
		resident = Add(resident, Add(header, payload * 4, limit), limit);
		if (lookup && (!share_next || scratch_owner->bytes > limit - resident)) {
			lookup.reset();
			scratch_owner.reset();
		}
		output_payload = Add(output_payload, payload, limit);
		retained.Resize(Add(retained.bytes, header, limit));
		result.metrics.base_ranges += batch.metrics.base_ranges;
		result.metrics.base_decoded_pages += batch.metrics.base_decoded_pages;
		result.metrics.base_payload_bytes += batch.metrics.base_payload_bytes;
		result.metrics.delta_ranges += batch.metrics.delta_ranges;
		result.metrics.delta_records += batch.metrics.delta_records;
		result.metrics.delta_decoded_pages += batch.metrics.delta_decoded_pages;
		result.metrics.delta_decoded_bytes += batch.metrics.delta_decoded_bytes;
		result.metrics.delta_scattered_values += batch.metrics.delta_scattered_values;
		batches.push_back(make_uniq<DataChunk>());
		batches.back()->Move(batch.data);
		output_positions.push_back(std::move(output));
	}
	stop();
	const auto output_header = Add(fixed_header, (result.positions.size() + 1) * columns.size() * 256, limit);
	RequireStorageCapacity(output_payload <= limit / 4, "Lookup gathered output exceeds workspace");
	Add(resident, Add(output_header, output_payload * 4, limit), limit);
	retained.Resize(Add(retained.bytes, output_header, limit));
	bool transfer = batches.size() == 1 && batches[0]->size() == result.positions.size() &&
	                batches[0]->ColumnCount() == types.size() && output_positions[0].size() == result.positions.size();
	if (transfer) {
		for (idx_t i = 0; i < output_positions[0].size(); ++i) {
			transfer = transfer && output_positions[0][i].source == i && output_positions[0][i].target == i;
		}
		const auto output_bound = Add(output_header, output_payload * 4, limit);
		idx_t transferred_bytes = 0;
		for (idx_t column = 0; column < types.size(); ++column) {
			const auto &values = batches[0]->data[column];
			if (!transfer || values.GetType() != types[column] || values.GetVectorType() != VectorType::FLAT_VECTOR) {
				transfer = false;
				break;
			}
			const auto &buffer = values.Buffer();
			if (buffer.GetBufferType() != VectorBufferType::STANDARD_BUFFER &&
			    buffer.GetBufferType() != VectorBufferType::STRING_BUFFER) {
				transfer = false;
				break;
			}
			const auto &auxiliary = buffer.GetAuxiliaryData();
			if (auxiliary) {
				for (const auto &owner : auxiliary->data) {
					// Opaque reference holders do not report their retained allocation.
					transfer = transfer && owner->GetAllocationSize() != 0;
				}
			}
			const auto allocation = values.GetAllocationSize();
			if (allocation > output_bound - transferred_bytes) {
				transfer = false;
				break;
			}
			transferred_bytes += allocation;
		}
	}
	if (transfer) {
		stop();
		result.batch.Move(*batches[0]);
	} else {
		result.batch.Initialize(snapshot.domain->manager.GetBufferAllocator(), types,
		                        MaxValue<idx_t>(result.positions.size(), 1));
		for (auto &column : result.batch.data) {
			FlatVector::SetSize(column, result.positions.size());
		}
		for (idx_t batch = 0; batch < batches.size(); ++batch) {
			stop();
			for (idx_t column = 0; column < columns.size(); ++column) {
				ScatterStorageColumn(batches[batch]->data[column], output_positions[batch], result.batch.data[column]);
				result.metrics.lookup_values_copied += output_positions[batch].size();
			}
		}
	}
	result.batch.SetChildCardinality(result.positions.size());
	groups.clear();
	batches.clear();
	output_positions.clear();
	pages.clear();
	retained.Resize(Add(planning, output_header, limit));
}

namespace {
void CheckBaseFlushWorkspace(const BaseFileOptions &options, const CompactionOptions &limits) {
	Require(options.max_metadata_bytes <=
	            (limits.max_workspace_bytes - MinValue<uint64_t>(65536, limits.max_workspace_bytes)) / 2,
	        "Base flush workspace cannot fit reader and writer metadata");
}
template <class STOP, class INPUT>
void InspectBaseFlushSources(const SnapshotCore &snapshot, const StorageTableInfo &table, TabletId tablet,
                             const TabletMetadata &policy, const StorageRowGroupInfo &group,
                             const vector<BaseEntry> &bases, const vector<uint32_t> &columns, STOP &&stop,
                             INPUT &&input) {
	CheckBaseCoverage(group, table.definition, columns, 0, group.row_count, bases);
	for (const auto &base : bases) {
		stop();
		vector<BaseColumnSpec> projection;
		for (auto id : base.columns) {
			projection.push_back({id, Column(table, id).type});
		}
		StorageBaseReader reader(snapshot, tablet, base, std::move(projection),
		                         snapshot.domain->BaseOptions(policy.page_max_bytes));
		input(reader.EncodedScopeBytes(), bool(base.pending_data));
		for (auto id : base.columns) {
			CheckBasePageDirectory(reader, group, table.definition, base, id, bases);
		}
	}
}
enum class BaseWriteMode { Flush, Insert, Relocate };
BaseFlushStats WriteBaseGroups(TransactionCore &transaction, TableId table_id, TabletId tablet,
                               std::span<const RowGroupId> sources, const CompactionOptions &limits,
                               BaseWriteMode mode) {
	const bool inserts = mode == BaseWriteMode::Insert;
	const bool relocation = mode == BaseWriteMode::Relocate;
	const auto output_limit = inserts ? limits.max_write_batch_bytes : limits.max_output_bytes;
	Require(limits.mode == CompactionMode::kAutomatic && !sources.empty() && sources.size() <= limits.max_groups &&
	            limits.rewrite_batch_rows && limits.max_input_bytes && limits.max_write_batch_bytes &&
	            limits.max_output_bytes && limits.max_workspace_bytes <= uint64_t(INT64_MAX) &&
	            limits.max_write_batch_bytes <= uint64_t(INT64_MAX) && limits.max_output_bytes <= uint64_t(INT64_MAX),
	        "Invalid Base flush limits");
	auto stop = [&] {
		if (limits.stop_token.stop_requested()) {
			throw InterruptException("Storage Base flush cancelled");
		}
	};
	stop();
	auto &snapshot = *transaction.snapshot;
	auto &domain = *snapshot.domain;
	const auto table = inserts ? transaction.Table(table_id, true) : snapshot.Table(table_id);
	const auto policy = inserts ? transaction.Head(table_id, tablet, true) : snapshot.Head(table_id, tablet);
	MetadataChanges private_sources;
	if (inserts) {
		private_sources.tablet_heads.emplace(std::make_pair(table_id, tablet), policy);
	}
	auto options = domain.BaseOptions(policy.page_max_bytes);
	CheckBaseFlushWorkspace(options, limits);
	Require(sources.size() <= limits.max_workspace_bytes / 1024, "Base flush selection exceeds workspace");
	Reservation selection(domain.manager, sources.size() * 128);
	const auto batch_rows =
	    MinValue<idx_t>(limits.rewrite_batch_rows, MinValue(options.page_rows, options.max_read_rows));
	Require(batch_rows > 0, "Invalid Base flush batch size");
	struct Plan {
		StorageRowGroupInfo group;
		idx_t upper_bytes;
		idx_t pages;
	};
	vector<Plan> plans;
	std::set<RowGroupId> seen;
	vector<uint32_t> columns;
	vector<BaseColumnSpec> specs;
	for (const auto &column : table.definition.columns) {
		columns.push_back(column.column_id);
		specs.push_back({column.column_id, column.type});
	}
	BaseFlushStats stats;
	uint64_t cold_input = 0;
	auto input = [&](idx_t bytes, bool owned) {
		stats.input_bytes = Add(stats.input_bytes, bytes, UINT64_MAX);
		if (!inserts || !owned) {
			cold_input = Add(cold_input, bytes, limits.max_input_bytes);
		}
	};
	for (auto source : sources) {
		stop();
		Require(seen.insert(source).second, "Duplicate Base flush RG");
		auto original = inserts ? transaction.RowGroup(table_id, tablet, source, true)
		                        : snapshot.RowGroup(table_id, tablet, source);
		input(EncodeRowGroup(original).size(), inserts);
		Reservation scratch(domain.manager, 0);
		auto bases = snapshot.Bases({table_id, tablet, source}, scratch);
		if (inserts) {
			const RowGroupCoordinate coordinate {table_id, tablet, source};
			for (const auto *changes : {&transaction.finished, &transaction.pending}) {
				const auto found = changes->bases.find(coordinate);
				if (found != changes->bases.end()) {
					transaction.Charge(BaseScratchBytes(found->second, transaction.Budget()));
					for (const auto &base : found->second) {
						private_sources.bases[coordinate].push_back(base);
						bases.push_back(base);
					}
				}
			}
		}
		idx_t pending = 0;
		for (const auto &base : bases) {
			pending += base.pending.has_value();
		}
		if (relocation) {
			Require(original.sealed && !pending, "Base relocation requires sealed external RGs");
		} else if (!pending) {
			continue;
		}
		InspectBaseFlushSources(snapshot, table, tablet, policy, original, bases, columns, stop, input);
		if (!inserts) {
			transaction.compaction_options = limits;
		}
		transaction.Charge(Add(1024, EncodeRowGroup(original).size() * 16, limits.max_workspace_bytes));
		idx_t pages = 0, payload = 0;
		for (const auto &page : original.pages) {
			Require(page.row_count && page.page_bytes >= 64, "Invalid Base flush original page dimensions");
			const auto full = page.row_count / batch_rows, remainder = page.row_count % batch_rows;
			const auto parts = full + (remainder != 0);
			const auto validity = full * ((batch_rows + 7) / 8) + (remainder + 7) / 8;
			const auto extra = validity - (uint64_t(page.row_count) + 7) / 8;
			const bool strings = table.definition.columns[page.column_id].type == LogicalType::VARCHAR;
			payload = Add(payload, page.page_bytes - 64 + extra + (strings ? (parts - 1) * 4 : 0), UINT64_MAX);
			pages = Add(pages, parts, UINT64_MAX);
		}
		stats.pending_sources += pending;
		plans.push_back({std::move(original),
		                 Add(payload, BaseSegmentWriter::RowGroupMetadataBytes(columns.size(), pages), UINT64_MAX),
		                 pages});
	}
	if (plans.empty()) {
		return stats;
	}
	if (inserts) {
		// Input owners remain in this bounded operation until their replacement is complete.
		for (const auto &plan : plans) {
			const RowGroupCoordinate coordinate {table_id, tablet, plan.group.row_group_id};
			transaction.pending.bases.erase(coordinate);
			transaction.pending.base_replacements.insert(coordinate);
		}
	}
	transaction.Charge(65536);
	auto visit = [&](const StorageRowGroupInfo &group, auto consume) {
		idx_t next = 0;
		for (const auto &page : group.pages) {
			if (page.column_id != 0) {
				continue;
			}
			Require(page.first_row_ordinal == next, "Base flush original pages are not contiguous");
			for (idx_t offset = 0; offset < page.row_count;) {
				stop();
				const auto length = MinValue<idx_t>(page.row_count - offset, batch_rows);
				const auto fixed = Add(Add(transaction.logical_bytes, selection.bytes, limits.max_workspace_bytes),
				                       options.max_metadata_bytes * 2, limits.max_workspace_bytes);
				const auto work = ReadPageWorkspaceBound(table, group, page.first_row_ordinal, columns, false, length,
				                                         1, limits.max_workspace_bytes - fixed);
				Reservation workspace(domain.manager, work);
				StorageReadBatch batch;
				ReadData(snapshot, inserts ? &private_sources : nullptr, table, tablet, group,
				         page.first_row_ordinal + offset, length, columns, false, batch, workspace, true, std::nullopt,
				         {}, false, false, nullptr, nullptr, true);
				Require(batch.data.size() == length, "Base flush lost original row positions");
				consume(batch.data);
				offset += length;
			}
			next += page.row_count;
		}
		Require(next == group.row_count, "Base flush original pages do not cover the RG");
	};
	auto exact_increment = [&](const StorageRowGroupInfo &group) {
		idx_t payload = 0, pages = 0;
		visit(group, [&](const DataChunk &batch) {
			stats.preview_rows += batch.size();
			for (const auto &column : batch.data) {
				auto encoded = EncodeColumnPage(column, 0, batch.size(), domain.manager.GetBufferAllocator(),
				                                options.max_page_bytes, options.compress_pages);
				payload = Add(payload, encoded.byte_count, UINT64_MAX);
				++pages;
			}
		});
		return Add(payload, BaseSegmentWriter::RowGroupMetadataBytes(columns.size(), pages), UINT64_MAX);
	};
	unique_ptr<BaseSegmentWriter> writer;
	vector<const Plan *> active;
	idx_t cap = 0;
	uint64_t target_bytes = 0;
	auto finish = [&] {
		stop();
		auto prepared = writer->Finish();
		const auto bytes = prepared.Reference().file_size;
		transaction.private_base_bytes = Add(transaction.private_base_bytes, bytes, transaction.PrivateBaseLimit());
		stats.output_bytes = Add(stats.output_bytes, bytes, output_limit);
		auto owner = make_shared_ptr<PreparedBaseFile>(std::move(prepared));
		for (const auto plan : active) {
			const auto source = plan->group.row_group_id;
			transaction.Charge(Add(1024, columns.size() * 64, limits.max_workspace_bytes));
			BaseEntry output {
			    owner->Reference(), {source, plan->group.row_count, 0}, 0, transaction.statement_ordinal, 0};
			output.prepared = owner;
			output.columns = columns;
			std::sort(output.columns.begin(), output.columns.end());
			const RowGroupCoordinate coordinate {table_id, tablet, source};
			transaction.pending.bases[coordinate].push_back(std::move(output));
			auto group = plan->group;
			group.sealed = true;
			if (inserts) {
				transaction.pending.row_groups.insert_or_assign(coordinate, std::move(group));
				transaction.pending.base_replacements.insert(coordinate);
			} else {
				transaction.pending.compactions.emplace(coordinate,
				                                        MetadataChanges::Compaction {std::move(group), false, true});
			}
			stats.rows = Add(stats.rows, plan->group.row_count, UINT64_MAX);
			++stats.row_groups;
		}
		++stats.files;
		writer.reset();
		active.clear();
	};
	for (const auto &plan : plans) {
		stop();
		if (writer && !writer->CanStartRowGroup(columns.size(), plan.pages)) {
			finish();
		}
		auto increment = plan.upper_bytes;
		bool exact = false;
		Require(!writer || writer->SizeIfFinished() <= cap, "Base flush output metadata exceeds file capacity");
		if (writer && increment > cap - writer->SizeIfFinished()) {
			increment = exact_increment(plan.group);
			exact = true;
			if (increment > cap - writer->SizeIfFinished()) {
				finish();
			}
		}
		if (!writer) {
			const auto files = ResolveBaseStoragePolicy(domain.BaseStorageDefaults(), table.definition.base_storage);
			target_bytes = relocation ? files.l1_target_bytes : files.l0_target_bytes;
			cap = MinValue<idx_t>(options.max_file_bytes, relocation ? files.l1_max_bytes : files.l0_max_bytes);
			cap = MinValue(cap, transaction.PrivateBaseLimit() - transaction.PrivateBaseBytes());
			cap = MinValue<idx_t>(cap, output_limit - stats.output_bytes);
			if (cap < 112 || increment > cap - 112) {
				if (!exact) {
					increment = exact_increment(plan.group);
				}
				Require(cap >= 112 && increment <= cap - 112,
				        "Complete Base flush RG exceeds remaining output capacity");
			}
			transaction.CheckBaseDiskSpace(cap, transaction.BatchLimit());
			auto file_options = options;
			file_options.max_file_bytes = cap;
			transaction.TrackBaseCreation(file_options, tablet, relocation ? BaseFileLevel::L1 : BaseFileLevel::L0);
			writer =
			    make_uniq<BaseSegmentWriter>(domain.fs, domain.manager, domain.root,
			                                 BaseFileLayout {domain.catalog, table_id, domain.Allocate(false),
			                                                 table.schema_version, plan.group.row_group_id},
			                                 specs, file_options, relocation ? BaseFileLevel::L1 : BaseFileLevel::L0);
		} else {
			writer->StartRowGroup(plan.group.row_group_id, specs);
		}
		visit(plan.group, [&](const DataChunk &batch) { writer->Append(batch); });
		active.push_back(&plan);
		if (writer->SizeIfFinished() >= target_bytes) {
			finish();
		}
	}
	if (writer) {
		finish();
	}
	transaction.pending.tables.emplace(table_id, table);
	if (!relocation) {
		transaction.TouchTablet(table_id, tablet);
		auto &head = transaction.pending.tablet_heads.at({table_id, tablet});
		for (const auto &plan : plans) {
			if (head.active_group_id == plan.group.row_group_id) {
				head.active_group_id = 0;
			}
		}
	}
	return stats;
}

} // namespace

BaseFlushStats StageBaseFlushData(TransactionCore &transaction, TableId table_id, TabletId tablet,
                                  std::span<const RowGroupId> sources, const CompactionOptions &limits) {
	transaction.CheckMutation();
	Require(transaction.finished.Empty() && transaction.pending.Empty(), "Base flush cannot mix with other writes");
	return WriteBaseGroups(transaction, table_id, tablet, sources, limits, BaseWriteMode::Flush);
}

BaseFlushStats StageBaseRelocationData(TransactionCore &transaction, TableId table_id, TabletId tablet,
                                       std::span<const RowGroupId> sources, const CompactionOptions &limits) {
	transaction.CheckMutation();
	Require(transaction.finished.Empty() && transaction.pending.Empty(),
	        "Base relocation cannot mix with other writes");
	return WriteBaseGroups(transaction, table_id, tablet, sources, limits, BaseWriteMode::Relocate);
}

BaseFlushStats StageSelectedBaseFlushData(TransactionCore &transaction, TableId table_id, TabletId tablet,
                                          unique_ptr<PendingBaseCursor> cursor, const CompactionOptions &limits,
                                          bool include_active, bool only_due) {
	Require(limits.mode == CompactionMode::kAutomatic && limits.max_groups && limits.max_groups_examined &&
	            limits.rewrite_batch_rows && limits.max_input_bytes && limits.max_write_batch_bytes &&
	            limits.max_output_bytes && limits.max_workspace_bytes &&
	            limits.max_workspace_bytes <= uint64_t(INT64_MAX) &&
	            limits.max_write_batch_bytes <= uint64_t(INT64_MAX) && limits.max_output_bytes <= uint64_t(INT64_MAX),
	        "Invalid bounded Base flush limits");
	auto stop = [&] {
		if (limits.stop_token.stop_requested()) {
			throw InterruptException("Storage Base flush cancelled");
		}
	};
	stop();
	auto &snapshot = *transaction.snapshot;
	auto &domain = *snapshot.domain;
	const auto table = snapshot.Table(table_id);
	const auto policy = snapshot.Head(table_id, tablet);
	const auto now_ms = only_due ? domain.env->NowMicros() / 1000 : 0;
	Require(!only_due || (now_ms > 0 && now_ms <= uint64_t(INT64_MAX)), "Invalid Base flush clock");
	const auto wait_ms =
	    only_due ? ResolveBaseStoragePolicy(domain.BaseStorageDefaults(), table.definition.base_storage).flush_wait_ms
	             : 0;
	BaseFlushStats stats;
	stats.next_group_id = limits.after_group_id;
	stats.through_group_id = MinValue(limits.through_group_id, policy.next_group_id - 1);
	if (stats.next_group_id >= stats.through_group_id) {
		return stats;
	}
	CheckBaseFlushWorkspace(domain.BaseOptions(policy.page_max_bytes), limits);
	transaction.compaction_options = limits;
	transaction.Charge(
	    Add(1024,
	        MinValue(limits.max_groups, limits.max_groups_examined) * 128ULL + table.definition.columns.size() * 32ULL,
	        transaction.Budget()));
	vector<RowGroupId> groups;
	vector<uint32_t> columns;
	for (const auto &column : table.definition.columns) {
		columns.push_back(column.column_id);
	}
	uint64_t selected_input = 0;
	bool exhausted = false;
	while (stats.groups_examined < limits.max_groups_examined && groups.size() < limits.max_groups) {
		stop();
		const auto candidate = cursor->Next();
		Require(!candidate || (candidate->table_id == table_id && candidate->tablet_id == tablet),
		        "Scoped Base flush candidate belongs to another tablet");
		if (!candidate || candidate->row_group_id > stats.through_group_id) {
			exhausted = true;
			break;
		}
		++stats.groups_examined;
		const auto group = snapshot.RowGroup(table_id, tablet, candidate->row_group_id);
		if (!group.sealed && !include_active && !only_due) {
			stats.next_group_id = uint32_t(candidate->row_group_id);
			continue;
		}
		Reservation scratch(domain.manager, 0);
		const auto bases = snapshot.Bases({table_id, tablet, candidate->row_group_id}, scratch);
		Require(std::any_of(bases.begin(), bases.end(), [](const BaseEntry &base) { return bool(base.pending); }),
		        "Pending Base candidate has no published source");
		if (!group.sealed && only_due) {
			uint64_t oldest = UINT64_MAX;
			for (const auto &base : bases) {
				if (base.pending) {
					Require(base.pending->commit_ms > 0, "Pending Base source is missing its commit time");
					oldest = MinValue(oldest, base.pending->commit_ms);
				}
			}
			if (now_ms < oldest || now_ms - oldest < wait_ms) {
				stats.next_group_id = uint32_t(candidate->row_group_id);
				continue;
			}
		}
		uint64_t input_bytes = EncodeRowGroup(group).size();
		InspectBaseFlushSources(snapshot, table, tablet, policy, group, bases, columns, stop,
		                        [&](idx_t bytes, bool) { input_bytes = Add(input_bytes, bytes, UINT64_MAX); });
		if (input_bytes > limits.max_input_bytes - selected_input) {
			Require(!groups.empty(), "Complete Base flush RG exceeds input budget");
			stats.has_more = true;
			break;
		}
		selected_input += input_bytes;
		groups.push_back(candidate->row_group_id);
		stats.next_group_id = uint32_t(candidate->row_group_id);
	}
	if (!exhausted && !stats.has_more) {
		stop();
		const auto next = cursor->Next();
		stats.has_more = next && next->row_group_id <= stats.through_group_id;
	}
	cursor.reset();
	if (groups.empty()) {
		return stats;
	}
	auto output = StageBaseFlushData(transaction, table_id, tablet, groups, limits);
	Require(output.input_bytes == selected_input, "Base flush input changed after selection");
	output.groups_examined = stats.groups_examined;
	output.next_group_id = stats.next_group_id;
	output.through_group_id = stats.through_group_id;
	output.has_more = stats.has_more;
	return output;
}

void FinishInsertSources(TransactionCore &transaction) {
	for (const auto &entry : transaction.statement_base_bytes) {
		if (entry.second < DIRECT_INSERT_BASE_BYTES) {
			continue;
		}
		const auto table = entry.first.first, tablet = entry.first.second;
		const auto dropped = transaction.pending.tables.find(table);
		if (dropped != transaction.pending.tables.end() && !dropped->second) {
			continue;
		}
		vector<RowGroupId> groups;
		for (const auto &base : transaction.pending.bases) {
			if (std::get<0>(base.first) == table && std::get<1>(base.first) == tablet &&
			    std::any_of(base.second.begin(), base.second.end(),
			                [](const BaseEntry &entry) { return bool(entry.pending_data); })) {
				groups.push_back(std::get<2>(base.first));
			}
		}
		Require(groups.size() <= UINT32_MAX, "Direct Base RG selection exceeds original capacity");
		CompactionOptions limits;
		limits.max_groups = uint32_t(groups.size());
		limits.max_write_batch_bytes = transaction.snapshot->domain->options.max_private_base_bytes;
		if (!groups.empty()) {
			WriteBaseGroups(transaction, table, tablet, groups, limits, BaseWriteMode::Insert);
		}
	}
}

namespace {
struct CompactionWorkspaceLease {
	CompactionWorkspaceLease(TransactionCore &transaction, idx_t bytes) : transaction(transaction), bytes(bytes) {
		auto &reservation = *transaction.reservation;
		reservation.Resize(Add(reservation.used, bytes, transaction.Budget()));
		reservation.Take(bytes);
	}
	CompactionWorkspaceLease(const CompactionWorkspaceLease &) = delete;
	CompactionWorkspaceLease &operator=(const CompactionWorkspaceLease &) = delete;
	~CompactionWorkspaceLease() {
		auto &reservation = *transaction.reservation;
		reservation.used -= bytes;
		reservation.Resize(reservation.used);
	}
	TransactionCore &transaction;
	idx_t bytes;
};

struct CompactionInput {
	CompactionInput(const SnapshotCore &snapshot, const StorageTableInfo &table, TabletId tablet,
	                const TabletMetadata &policy, RowGroupId source, const CompactionOptions &compact)
	    : snapshot(snapshot), table(table), tablet(tablet), policy(policy), source(source), limits(compact) {
		auto &domain = *snapshot.domain;
		const auto table_id = table.table_id;
		const auto bounds = DeltaGroupRange(domain.catalog, table_id, tablet, source);
		rocksdb::PinnableSlice descriptor;
		CheckRead(domain.db->Get(snapshot.Reads(), domain.db->DefaultColumnFamily(),
		                         RowGroupKey(domain.catalog, table_id, tablet, source), &descriptor));
		using namespace migration::codec;
		Require(descriptor.size() >= 40 && GetLE32(descriptor.data()) == kGroupMagic &&
		            GetLE32(descriptor.data() + 4) == kFormatVersion && GetLE32(descriptor.data() + 8) == source &&
		            descriptor.size() == 40ULL + 20ULL * GetLE32(descriptor.data() + 32),
		        "Invalid original compaction source header");
		const auto base_options = domain.BaseOptions(policy.page_max_bytes);
		const auto preflight_bytes =
		    Add(65536, Add(descriptor.size() * 16, table.definition.columns.size() * 32, compact.max_workspace_bytes),
		        compact.max_workspace_bytes);
		const auto fixed_workspace =
		    Add(Add(snapshot.metadata.bytes, domain.options.max_metadata_bytes, compact.max_workspace_bytes),
		        Add(preflight_bytes, base_options.max_metadata_bytes * 2, compact.max_workspace_bytes),
		        compact.max_workspace_bytes);
		input_bytes = descriptor.size();
		if (input_bytes > compact.max_input_bytes) {
			throw CompactionInputCapacityException();
		}
		auto input = [&](uint64_t bytes) {
			if (bytes > compact.max_input_bytes - input_bytes) {
				throw CompactionInputCapacityException();
			}
			input_bytes += bytes;
		};
		memory = make_uniq<Reservation>(domain.manager, preflight_bytes);
		rocksdb::PinnableSlice bitmap_bytes;
		const auto bitmap_status = domain.db->Get(snapshot.Reads(), domain.db->DefaultColumnFamily(),
		                                          BitmapKey(domain.catalog, table_id, tablet, source), &bitmap_bytes);
		if (!bitmap_status.IsNotFound()) {
			CheckRead(bitmap_status);
		}
		input(bitmap_bytes.size());
		original = snapshot.RowGroup(table_id, tablet, source);
		const RowGroupCoordinate coordinate {table_id, tablet, source};
		const auto bases = snapshot.Bases(coordinate);
		vector<uint32_t> columns;
		for (const auto &column : table.definition.columns) {
			columns.push_back(column.column_id);
		}
		CheckBaseCoverage(original, table.definition, columns, 0, original.row_count, bases);
		for (const auto &base : bases) {
			if (!base.pending) {
				input(base.reference.relative_locator.size());
			}
			vector<BaseColumnSpec> projection;
			for (auto id : base.columns) {
				projection.push_back({id, Column(table, id).type});
			}
			StorageBaseReader reader(snapshot, tablet, base, std::move(projection),
			                         domain.BaseOptions(policy.page_max_bytes));
			input(reader.EncodedScopeBytes());
			for (auto id : base.columns) {
				CheckBasePageDirectory(reader, original, table.definition, base, id, bases);
			}
		}
		touched.assign(table.definition.columns.size(), false);
		{
			rocksdb::Slice lower(bounds.lower), upper(bounds.upper);
			auto reads = snapshot.Reads();
			reads.fill_cache = false;
			reads.iterate_lower_bound = &lower;
			reads.iterate_upper_bound = &upper;
			std::unique_ptr<rocksdb::Iterator> iterator(domain.NewIterator(reads));
			for (iterator->SeekToFirst(); iterator->Valid(); iterator->Next()) {
				CheckStop();
				input(iterator->key().size());
				input(iterator->value().size());
				const auto validation_bytes =
				    Add(65536, Add(iterator->key().size() * 32, iterator->value().size(), compact.max_workspace_bytes),
				        compact.max_workspace_bytes);
				Add(fixed_workspace, validation_bytes, compact.max_workspace_bytes);
				Reservation delta_metadata(domain.manager, validation_bytes);
				const auto key =
				    DecodeTableDeltaKey(iterator->key().ToStringView(), table.definition.primary_key_column != 0);
				Require(key.column_id < touched.size(), "Unknown compaction Delta column");
				DecodeDeltaRecord(key, iterator->value().ToStringView(),
				                  {policy.delta_page_rows, original.row_count, key.column_id}, policy.page_max_bytes);
				touched[key.column_id] = true;
			}
			CheckRead(iterator->status());
		}
		bitmap = make_uniq<Reservation>(domain.manager, domain.options.max_metadata_bytes);
		deleted = ReadDeleted(snapshot, nullptr, table_id, tablet, original, *bitmap);
		bitmap->Resize(bitmap->used);
	}
	void CheckStop() const {
		if (limits.stop_token.stop_requested()) {
			throw InterruptException("Storage compaction cancelled");
		}
	}
	idx_t WorkspaceBytes() const {
		return Add(memory->bytes, bitmap->bytes, limits.max_workspace_bytes);
	}
	std::optional<idx_t> PageWorkspace(TransactionCore &transaction, idx_t first, idx_t count,
	                                   const vector<uint32_t> &projection) const {
		auto &domain = *snapshot.domain;
		const auto table_id = table.table_id;

		CheckStop();
		auto bytes = ReadPageWorkspaceBound(table, original, first, projection, false, count, 2, UINT64_MAX);
		for (const auto logical : projection) {
			if (logical == table.definition.primary_key_column) {
				continue;
			}
			const auto column = std::find_if(table.definition.columns.begin(), table.definition.columns.end(),
			                                 [&](const StorageColumn &spec) { return spec.column_id == logical; });
			Require(column != table.definition.columns.end(), "Unknown maintenance projection column");
			const auto physical = uint32_t(column - table.definition.columns.begin());
			if (!touched[physical]) {
				continue;
			}
			for (idx_t range = first / original.delta_rows_per_range;
			     count && range <= (first + count - 1) / original.delta_rows_per_range; ++range) {
				CheckStop();
				const DeltaKey key {{KeyDomain::DELTA, domain.catalog, table_id, tablet},
				                    source,
				                    physical,
				                    range,
				                    table.definition.primary_key_column != 0};
				std::optional<Reservation> delta_metadata;
				rocksdb::PinnableSlice value;
				const auto status =
				    domain.db->Get(snapshot.Reads(), domain.db->DefaultColumnFamily(), EncodeDeltaKey(key), &value);
				if (status.IsNotFound()) {
					continue;
				}
				CheckRead(status);
				const auto validation =
				    Add(65536, MaxValue<idx_t>(value.size(), OwnedSliceBytes(value)), transaction.Budget());
				Add(transaction.reservation->used, validation, transaction.Budget());
				delta_metadata.emplace(domain.manager, validation);
				const auto record = DecodeDeltaRecord(key, value.ToStringView(),
				                                      {policy.delta_page_rows, original.row_count, key.column_id},
				                                      policy.page_max_bytes);
				bytes = Add(bytes, Add(value.size() * 4, record.Values().decoded_length * 16, UINT64_MAX), UINT64_MAX);
			}
		}
		return bytes <= transaction.Budget() - transaction.reservation->used ? std::optional<idx_t>(bytes)
		                                                                     : std::nullopt;
	}
	void ReadPage(idx_t first, idx_t count, const vector<uint32_t> &columns, DataChunk &result) const {
		auto &domain = *snapshot.domain;

		vector<LogicalType> types;
		for (auto id : columns)
			types.push_back(Column(table, id).type);
		result.Initialize(domain.manager.GetBufferAllocator(), types, MaxValue<idx_t>(count, 1));
		const auto capacity = StorageReadRowCapacity(domain.options, table.definition, columns, false);
		Require(capacity > 0, "Maintenance read has no metadata capacity");
		for (idx_t offset = 0; offset < count;) {
			CheckStop();
			const auto length = MinValue(capacity, count - offset);
			StorageReadBatch part;
			Reservation metadata(domain.manager, domain.options.max_metadata_bytes);
			ReadData(snapshot, nullptr, table, tablet, original, first + offset, length, columns, false, part, metadata,
			         true);
			Require(part.data.size() == length, "Maintenance lost physical slots");
			for (idx_t column = 0; column < columns.size(); ++column) {
				VectorOperations::Copy(part.data.data[column], result.data[column], length, 0, offset);
			}
			offset += length;
		}
		result.SetChildCardinality(count);
	}
	const SnapshotCore &snapshot;
	const StorageTableInfo &table;
	TabletId tablet;
	const TabletMetadata &policy;
	RowGroupId source;
	CompactionOptions limits;
	unique_ptr<Reservation> memory, bitmap;
	StorageRowGroupInfo original;
	vector<bool> touched;
	migration::DeleteBitmap deleted;
	uint64_t input_bytes = 0;
};

static bool RegularPrimaryKeys(const Vector &primary) {
	if (primary.GetType() != LogicalType::BIGINT || primary.size() < 2) {
		return false;
	}
	// Tablet partitioning can leave regularly spaced keys. Subtract unsigned to allow crossing zero.
	auto values = primary.Values<int64_t>();
	auto previous = values[0].GetValue();
	const auto stride = uint64_t(values[1].GetValue()) - uint64_t(previous);
	if (stride != 1 && primary.size() == 2) {
		return false;
	}
	for (idx_t i = 1; i < primary.size(); ++i) {
		const auto current = values[i].GetValue();
		if (current <= previous || uint64_t(current) - uint64_t(previous) != stride) {
			return false;
		}
		previous = current;
	}
	return true;
}

static std::optional<vector<std::optional<PrimaryLocation>>> TrySequentialLocations(const SnapshotCore &snapshot,
                                                                                    const vector<string> &keys) {
	// The encoded signed integers share a namespace and sort in numerical order.
	const auto end = keys.back() + char(0);
	rocksdb::Slice lower(keys.front()), upper(end);
	auto reads = snapshot.Reads();
	reads.iterate_lower_bound = &lower;
	reads.iterate_upper_bound = &upper;
	auto it = snapshot.domain->NewIterator(reads);
	if (it->status().IsBusy()) {
		return std::nullopt;
	}
	CheckRead(it->status());
	vector<std::optional<PrimaryLocation>> locations(keys.size());
	it->Seek(lower);
	for (idx_t i = 0; i < keys.size() && it->Valid(); ++i) {
		const auto cmp = it->key().compare(keys[i]);
		if (cmp > 0) {
			continue;
		}
		if (cmp < 0) {
			return std::nullopt;
		}
		auto location = migration::codec::DecodeRowLocation(it->value().ToStringView());
		Require(location.ok(), location.ok() ? "" : location.error().message.c_str());
		locations[i] = location.value();
		if (i + 1 < keys.size()) {
			it->Next();
		}
	}
	CheckRead(it->status());
	return locations;
}

static vector<std::optional<PrimaryLocation>> LookupBatchLocations(const SnapshotCore &snapshot, const Vector &primary,
                                                                   const vector<string> &keys) {
	D_ASSERT(keys.size() == primary.size());
	if (RegularPrimaryKeys(primary)) {
		auto locations = TrySequentialLocations(snapshot, keys);
		if (locations) {
			return std::move(*locations);
		}
	}
	auto &db = *snapshot.domain->db;
	return LookupRowLocations(db, *db.DefaultColumnFamily(), snapshot.Reads(), keys);
}

CompactionStats CompactInputs(TransactionCore &transaction, TableId table_id, TabletId tablet,
                              std::span<const RowGroupId> sources, const CompactionOptions &compact,
                              optional_ptr<SparseDeleteWaits> waits) {
	using namespace migration::codec;
	transaction.CheckMutation();
	Require(transaction.finished.Empty() && transaction.pending.Empty(), "Maintenance cannot mix with user writes");
	Require(compact.max_groups && compact.rewrite_batch_rows && compact.max_write_batch_bytes &&
	            compact.max_workspace_bytes && compact.max_input_bytes && compact.max_output_bytes,
	        "Invalid original compaction limits");
	Require(compact.max_workspace_bytes <= uint64_t(INT64_MAX) &&
	            compact.max_write_batch_bytes <= uint64_t(INT64_MAX) && compact.max_output_bytes <= uint64_t(INT64_MAX),
	        "Compaction limit exceeds addressable capacity");
	Require(compact.mode == CompactionMode::kAutomatic || compact.mode == CompactionMode::kRewriteRows,
	        "Invalid original compaction mode");
	auto check_stop = [&]() {
		if (compact.stop_token.stop_requested()) {
			throw InterruptException("Storage compaction cancelled");
		}
	};
	check_stop();
	Require(!sources.empty() && sources.size() <= compact.max_groups &&
	            (sources.size() == 1 || compact.mode == CompactionMode::kRewriteRows),
	        "Explicit RG inputs require a bounded row rewrite selection");
	auto &snapshot = *transaction.snapshot;
	auto &domain = *snapshot.domain;
	const auto table = snapshot.Table(table_id);
	Require(std::find(table.definition.tablets.begin(), table.definition.tablets.end(), tablet) !=
	            table.definition.tablets.end(),
	        "Unknown storage tablet");
	const auto policy = snapshot.Head(table_id, tablet);
	const auto base_options = domain.BaseOptions(policy.page_max_bytes);
	Reservation selection(domain.manager, Add(1024, sources.size() * 128, compact.max_workspace_bytes));
	std::set<RowGroupId> unique;
	for (const auto source : sources) {
		ValidateRowLocation({tablet, source, 0});
		Require(unique.insert(source).second, "Duplicate compaction input RG");
	}
	vector<unique_ptr<CompactionInput>> inputs;
	inputs.reserve(sources.size());
	auto remaining_workspace = compact.max_workspace_bytes - selection.bytes;
	auto remaining_input = compact.max_input_bytes;
	for (const auto source : sources) {
		check_stop();
		auto limits = compact;
		limits.max_workspace_bytes = remaining_workspace;
		limits.max_input_bytes = remaining_input;
		auto input = make_uniq<CompactionInput>(snapshot, table, tablet, policy, source, limits);
		remaining_workspace -= input->WorkspaceBytes();
		remaining_input -= input->input_bytes;
		inputs.push_back(std::move(input));
	}
	CompactionStats stats;
	stats.input_bytes = compact.max_input_bytes - remaining_input;
	const auto &original = inputs.front()->original;
	const auto &deleted = inputs.front()->deleted;
	if (waits && inputs.size() == 1 && compact.mode == CompactionMode::kAutomatic &&
	    waits->Defer({table_id, tablet, original.row_group_id}, original.row_count, deleted.cardinality(),
	                 SparseDeleteWaits::Clock::now())) {
		return stats;
	}
	const auto &touched = inputs.front()->touched;
	const auto source = original.row_group_id;
	const RowGroupCoordinate coordinate {table_id, tablet, source};
	if (inputs.size() == 1 && !deleted.cardinality() &&
	    std::find(touched.begin(), touched.end(), true) == touched.end() &&
	    compact.mode == CompactionMode::kAutomatic) {
		return stats;
	}
	auto execution = compact;
	execution.max_workspace_bytes = remaining_workspace;
	transaction.compaction_options = execution;
	transaction.TouchTablet(table_id, tablet);
	const auto fixed_workspace =
	    Add(snapshot.metadata.bytes,
	        Add(domain.options.max_metadata_bytes, base_options.max_metadata_bytes * 2, transaction.Budget()),
	        transaction.Budget());
	using WorkspaceLease = CompactionWorkspaceLease;
	WorkspaceLease fixed(transaction, fixed_workspace);
	idx_t current_input = 0;
	auto page_workspace = [&](idx_t first, idx_t count, const vector<uint32_t> &projection) {
		return inputs[current_input]->PageWorkspace(transaction, first, count, projection);
	};
	auto read_page = [&](idx_t first, idx_t count, const vector<uint32_t> &projection, DataChunk &result) {
		inputs[current_input]->ReadPage(first, count, projection, result);
	};
	vector<uint32_t> columns;
	for (const auto &column : table.definition.columns) {
		columns.push_back(column.column_id);
	}
	std::map<uint32_t, synopsis::ColumnSynopsis> rebuilt_synopses;
	auto stage_fold_synopsis = [&](const StoragePageEntry &page, DataChunk &values) {
		const auto &column = table.definition.columns[page.column_id];
		auto summary = synopsis::Build(column, uint32_t(source), page.column_id, page.page_ordinal, values.data[0]);
		StageSynopsis(transaction, column, table_id, tablet, summary);
		auto group_summary = rebuilt_synopses.try_emplace(
		    page.column_id, synopsis::ColumnSynopsis {uint32_t(source), page.column_id, synopsis::GROUP_PAGE, 0});
		group_summary.first->second = synopsis::Union(column, group_summary.first->second, summary);
	};
	bool rewrite = inputs.size() > 1 || deleted.cardinality() || compact.mode == CompactionMode::kRewriteRows;
	auto group = original;
	const auto fold_logical = transaction.logical_bytes;
	const auto fold_reserved = transaction.reservation->used;
	if (!rewrite) {
		for (auto &page : group.pages) {
			if (!touched[page.column_id])
				continue;
			check_stop();
			const vector<uint32_t> projection {table.definition.columns[page.column_id].column_id};
			const auto bytes_needed = page_workspace(page.first_row_ordinal, page.row_count, projection);
			Require(bool(bytes_needed), "Maintenance column page exceeds workspace");
			WorkspaceLease workspace(transaction, *bytes_needed);
			DataChunk values;
			read_page(page.first_row_ordinal, page.row_count, projection, values);
			const auto bytes =
			    64 + ColumnPageDecodedSize(values.data[0], 0, page.row_count, compact.max_workspace_bytes);
			if (bytes > policy.page_max_bytes) {
				rewrite = true;
				break;
			}
			page.page_bytes = uint32_t(bytes);
			stage_fold_synopsis(page, values);
		}
		if (!rewrite) {
			for (const auto &entry : rebuilt_synopses) {
				StageSynopsis(transaction, table.definition.columns[entry.first], table_id, tablet, entry.second);
			}
			group.bytes = 0;
			for (const auto &page : group.pages)
				group.bytes = Add(group.bytes, page.page_bytes, UINT64_MAX);
			const auto valid = ValidateGroup(table.definition.columns.size(), group);
			Require(valid.ok(), valid.ok() ? "" : valid.error().message.c_str());
			auto options = domain.BaseOptions(policy.page_max_bytes);
			const auto files = ResolveBaseStoragePolicy(domain.BaseStorageDefaults(), table.definition.base_storage);
			Require(transaction.private_base_bytes < transaction.PrivateBaseLimit(),
			        "Compaction Base output budget exhausted");
			options.max_file_bytes = MinValue<idx_t>(MinValue<idx_t>(options.max_file_bytes, files.l1_max_bytes),
			                                         transaction.PrivateBaseLimit() - transaction.private_base_bytes);
			transaction.CheckBaseDiskSpace(options.max_file_bytes, transaction.BatchLimit());
			transaction.TrackBaseCreation(options, tablet, BaseFileLevel::L1);
			for (const auto &page : original.pages) {
				if (page.column_id != 0) {
					continue;
				}
				for (idx_t first = page.first_row_ordinal, end = first + page.row_count; first < end;) {
					check_stop();
					Require(bool(page_workspace(first, 1, columns)), "Complete fold RG page exceeds workspace");
					first += MinValue<idx_t>(end - first,
					                         original.delta_rows_per_range - first % original.delta_rows_per_range);
				}
			}
			vector<BaseColumnSpec> specs;
			for (const auto &column : table.definition.columns) {
				specs.push_back({column.column_id, column.type});
			}
			BaseSegmentWriter writer(domain.fs, domain.manager, domain.root,
			                         {domain.catalog, table_id, domain.Allocate(false), table.schema_version, source},
			                         specs, options, BaseFileLevel::L1);
			for (const auto &page : original.pages) {
				if (page.column_id != 0) {
					continue;
				}
				for (idx_t offset = 0; offset < page.row_count;) {
					check_stop();
					const auto first = page.first_row_ordinal + offset;
					auto count = MinValue<idx_t>(compact.rewrite_batch_rows, page.row_count - offset);
					auto needed = page_workspace(first, count, columns);
					while (!needed && count > 1) {
						count = (count + 1) / 2;
						needed = page_workspace(first, count, columns);
					}
					Require(bool(needed), "Complete fold RG page exceeds workspace");
					WorkspaceLease workspace(transaction, *needed);
					DataChunk values;
					read_page(first, count, columns, values);
					writer.Append(values);
					offset += count;
				}
			}
			auto prepared = writer.Finish();
			transaction.private_base_bytes =
			    Add(transaction.private_base_bytes, prepared.Reference().file_size, transaction.PrivateBaseLimit());
			transaction.Charge(Add(1024, columns.size() * 64, transaction.Budget()));
			BaseEntry output {prepared.Reference(),
			                  {source, original.row_count, 0},
			                  0,
			                  transaction.statement_ordinal,
			                  transaction.next_piece};
			transaction.next_piece = NextOrdinal(transaction.next_piece);
			output.columns = columns;
			std::sort(output.columns.begin(), output.columns.end());
			output.prepared = make_shared_ptr<PreparedBaseFile>(std::move(prepared));
			transaction.pending.bases[coordinate].push_back(std::move(output));
			transaction.pending.tables.emplace(table_id, table);
			transaction.pending.compactions.emplace(coordinate, MetadataChanges::Compaction {std::move(group), false});
			stats.groups_compacted = 1;
			stats.column_folds = 1;
			stats.input_rows = original.row_count;
			stats.output_rows = original.row_count;
			return stats;
		}
		transaction.pending.bases.erase(coordinate);
		const auto summary_range = SynopsisGroupRange(domain.catalog, table_id, tablet, source);
		transaction.pending.synopses.erase(transaction.pending.synopses.lower_bound(summary_range.lower),
		                                   transaction.pending.synopses.lower_bound(summary_range.upper));
		rebuilt_synopses.clear();
		transaction.private_base_bytes = 0;
		transaction.logical_bytes = fold_logical;
		transaction.reservation->used = fold_reserved;
		transaction.reservation->Resize(fold_reserved);
	}
	if (waits && waits->YieldRewrite()) {
		return stats;
	}
	auto rewrite_head = transaction.Head(table_id, tablet, true);
	const auto saved_active = std::find(sources.begin(), sources.end(), rewrite_head.active_group_id) != sources.end()
	                              ? 0
	                              : rewrite_head.active_group_id;
	rewrite_head.active_group_id = 0;
	transaction.pending.tablet_heads.insert_or_assign(std::make_pair(table_id, tablet), rewrite_head);
	uint64_t output_rows = 0;
	struct RewritePart {
		idx_t input, first, read_count, count;
	};
	struct RewriteGroup {
		RowGroupId id;
		idx_t rows = 0, payload = 0, pages = 0;
		vector<RewritePart> parts;
	};
	vector<RewriteGroup> outputs;
	const auto select_visible = [](DataChunk &physical, const auto &visible, DataChunk &batch) {
		// SelectVisible returns a sorted subset, so full cardinality preserves every ordinal.
		if (visible.size() == physical.size()) {
			batch.Move(physical);
			return;
		}
		SelectionVector selection(visible.size());
		for (idx_t row = 0; row < visible.size(); ++row) {
			selection.set_index(row, visible[row]);
		}
		batch.InitializeEmpty(physical.GetTypes());
		batch.Slice(physical, selection, visible.size());
	};
	RewritePart part {};
	const std::function<void(RowGroupId, idx_t, const DataChunk &)> append_rewrite = [&](RowGroupId id, idx_t first,
	                                                                                     const DataChunk &batch) {
		if (outputs.empty() || outputs.back().id != id) {
			Require(first == 0, "Rewrite output must start at the new RG beginning");
			transaction.Charge(1024);
			outputs.push_back({id});
		}
		auto &output = outputs.back();
		Require(first == output.rows && batch.size() == part.count, "Invalid rewrite output batch plan");
		transaction.Charge(sizeof(RewritePart) * 4);
		output.parts.push_back(part);
		for (const auto &column : batch.data) {
			for (idx_t offset = 0; offset < batch.size();) {
				check_stop();
				const auto count = MinValue<idx_t>(base_options.page_rows, batch.size() - offset);
				auto encoded = EncodeColumnPage(column, offset, count, domain.manager.GetBufferAllocator(),
				                                base_options.max_page_bytes, base_options.compress_pages);
				output.payload = Add(output.payload, encoded.byte_count, transaction.PrivateBaseLimit());
				output.pages = Add(output.pages, 1, UINT64_MAX);
				offset += count;
			}
		}
		output.rows = Add(output.rows, batch.size(), UINT64_MAX - 1);
	};
	for (current_input = 0; current_input < inputs.size(); ++current_input) {
		const auto &original = inputs[current_input]->original;
		const auto &deleted = inputs[current_input]->deleted;
		const auto source = original.row_group_id;
		const auto before_rows = output_rows;
		for (uint32_t ordinal = 0; ordinal < original.page_set_count; ++ordinal) {
			check_stop();
			const auto &page = original.pages[idx_t(ordinal) * table.definition.columns.size()];
			for (idx_t page_offset = 0; page_offset < page.row_count;) {
				const auto first = page.first_row_ordinal + page_offset;
				idx_t count = MinValue<idx_t>(compact.rewrite_batch_rows, page.row_count - page_offset);
				auto bytes_needed = page_workspace(first, count, columns);
				while (!bytes_needed && count > 1) {
					count = (count + 1) / 2;
					bytes_needed = page_workspace(first, count, columns);
				}
				Require(bool(bytes_needed), "Maintenance read page exceeds workspace");
				WorkspaceLease workspace(transaction, *bytes_needed);
				DataChunk physical;
				read_page(first, count, columns, physical);
				auto visible = deleted.SelectVisible(first, count);
				Require(visible.ok(), "Invalid rewrite bitmap selection");
				const auto slot_count = table.definition.primary_key_column ? visible.value().size() : 0;
				WorkspaceLease slot_memory(transaction, slot_count * sizeof(RewriteSlot));
				vector<RewriteSlot> slots;
				if (table.definition.primary_key_column) {
					transaction.Charge(Add(1024, count * 512ULL, transaction.Budget()));
					PrimaryKeyBytes(physical.data[0], transaction.Budget(), transaction.Budget());
					auto index_keys = CollectValidatedPrimaryKeys(physical.data[0]);
					// Each validated primary key belongs to the same source tablet.
					const auto prefix = EncodeNamespace({KeyDomain::PRIMARY_KEY, domain.catalog, table_id, tablet});
					for (auto &key : index_keys) {
						key = prefix + key;
					}
					const auto locations = LookupBatchLocations(snapshot, physical.data[0], index_keys);
					slots.reserve(visible.value().size());
					auto &primary = transaction.pending.primary;
					// Only suggest appending for batches starting beyond the current maximum.
					const bool append_hint = primary.empty() || primary.rbegin()->first < index_keys.front();
					idx_t next_visible = 0;
					for (idx_t row = 0; row < index_keys.size(); ++row) {
						bool points_here = false;
						if (locations[row]) {
							points_here =
							    locations[row]->group_id == source && locations[row]->row_ordinal == first + row;
						}
						const bool alive =
						    next_visible < visible.value().size() && visible.value()[next_visible] == row;
						next_visible += alive;
						if (alive) {
							Require(points_here, "Visible row and PK index disagree during rewrite");
						}
						if (points_here) {
							auto slot =
							    append_hint
							        ? primary.insert_or_assign(primary.end(), std::move(index_keys[row]), std::nullopt)
							        : primary.insert_or_assign(std::move(index_keys[row]), std::nullopt).first;
							if (alive) {
								slots.push_back(slot);
							}
						}
					}
				}
				if (visible.value().empty()) {
					page_offset += count;
					continue;
				}
				DataChunk visible_rows;
				select_visible(physical, visible.value(), visible_rows);
				for (idx_t offset = 0; offset < visible_rows.size();) {
					idx_t length = MinValue<idx_t>(compact.rewrite_batch_rows, visible_rows.size() - offset);
					DataChunk batch;
					vector<uint32_t> sizes;
					uint64_t bytes = 0;
					for (;;) {
						check_stop();
						batch.Destroy();
						batch.InitializeEmpty(visible_rows.GetTypes());
						batch.Slice(visible_rows, offset, offset + length);
						bool fits = true;
						sizes.clear();
						bytes = 0;
						for (idx_t column = 0; column < batch.ColumnCount(); ++column) {
							const auto page_bytes =
							    64 + ColumnPageDecodedSize(batch.data[column], 0, length, compact.max_workspace_bytes);
							if (page_bytes > policy.page_max_bytes) {
								fits = false;
								break;
							}
							sizes.push_back(uint32_t(page_bytes));
							bytes = Add(bytes, page_bytes, UINT64_MAX);
						}
						if (fits) {
							break;
						}
						Require(length > 1, "Single rewrite row exceeds original page limit");
						length = (length + 1) / 2;
					}
					const auto replay_first = visible.value()[offset];
					const auto replay_last = visible.value()[offset + length - 1];
					part = {current_input, first + replay_first, replay_last - replay_first + 1, length};
					const auto active = SelectAppendGroup(transaction, table_id, tablet, length, bytes);
					StageGroupData(transaction, table_id, tablet, active, MutationKind::INSERT, batch, columns, {},
					               policy, nullptr, sizes, bytes, {}, {}, append_rewrite,
					               table.definition.primary_key_column
					                   ? std::span<const RewriteSlot>(slots).subspan(offset, length)
					                   : std::span<const RewriteSlot>());
					output_rows += length;
					offset += length;
				}
				page_offset += count;
			}
		}
		stats.input_rows = Add(stats.input_rows, original.row_count, UINT64_MAX);
		stats.groups_retired += output_rows == before_rows;
	}
	unique_ptr<BaseSegmentWriter> rewrite_writer;
	vector<const RewriteGroup *> active_outputs;
	idx_t cap = 0;
	const auto files = ResolveBaseStoragePolicy(domain.BaseStorageDefaults(), table.definition.base_storage);
	vector<BaseColumnSpec> specs;
	for (const auto &column : table.definition.columns) {
		specs.push_back({column.column_id, column.type});
	}
	auto finish_rewrite_file = [&] {
		if (!rewrite_writer) {
			return;
		}
		check_stop();
		auto prepared = rewrite_writer->Finish();
		transaction.private_base_bytes =
		    Add(transaction.private_base_bytes, prepared.Reference().file_size, transaction.PrivateBaseLimit());
		auto owner = make_shared_ptr<PreparedBaseFile>(std::move(prepared));
		for (const auto output : active_outputs) {
			BaseEntry entry {owner->Reference(),
			                 {output->id, output->rows, 0},
			                 0,
			                 transaction.statement_ordinal,
			                 transaction.next_piece};
			transaction.next_piece = NextOrdinal(transaction.next_piece);
			entry.columns = columns;
			std::sort(entry.columns.begin(), entry.columns.end());
			entry.prepared = owner;
			transaction.Charge(Add(EncodeBaseSource(entry).size(), 512, transaction.Budget()));
			transaction.pending.bases[{table_id, tablet, output->id}].push_back(std::move(entry));
		}
		rewrite_writer.reset();
		active_outputs.clear();
	};
	for (const auto &output : outputs) {
		check_stop();
		const auto increment =
		    Add(output.payload, BaseSegmentWriter::RowGroupMetadataBytes(columns.size(), output.pages),
		        transaction.PrivateBaseLimit());
		if (rewrite_writer && (increment > cap - rewrite_writer->SizeIfFinished() ||
		                       !rewrite_writer->CanStartRowGroup(columns.size(), output.pages))) {
			finish_rewrite_file();
		}
		if (!rewrite_writer) {
			Require(transaction.private_base_bytes < transaction.PrivateBaseLimit(),
			        "Compaction Base output budget exhausted");
			cap = MinValue<idx_t>(base_options.max_file_bytes, files.l1_max_bytes);
			cap = MinValue(cap, transaction.PrivateBaseLimit() - transaction.private_base_bytes);
			Require(cap >= 112 && increment <= cap - 112, "Complete rewrite RG exceeds remaining file capacity");
			transaction.CheckBaseDiskSpace(cap, transaction.BatchLimit());
			auto options = base_options;
			options.max_file_bytes = cap;
			transaction.TrackBaseCreation(options, tablet, BaseFileLevel::L1);
			rewrite_writer = make_uniq<BaseSegmentWriter>(
			    domain.fs, domain.manager, domain.root,
			    BaseFileLayout {domain.catalog, table_id, domain.Allocate(false), table.schema_version, output.id},
			    specs, options, BaseFileLevel::L1);
		} else {
			rewrite_writer->StartRowGroup(output.id, specs);
		}
		const auto before = rewrite_writer->SizeIfFinished();
		idx_t rows = 0;
		for (const auto &piece : output.parts) {
			Require(piece.input < inputs.size(), "Invalid rewrite input plan");
			current_input = piece.input;
			const auto &deleted = inputs[current_input]->deleted;
			const auto bytes_needed = page_workspace(piece.first, piece.read_count, columns);
			Require(bool(bytes_needed), "Rewrite replay exceeds cumulative workspace");
			WorkspaceLease workspace(transaction, *bytes_needed);
			DataChunk physical;
			read_page(piece.first, piece.read_count, columns, physical);
			auto visible = deleted.SelectVisible(piece.first, piece.read_count);
			Require(visible.ok() && visible.value().size() == piece.count, "Invalid rewrite replay selection");
			DataChunk batch;
			select_visible(physical, visible.value(), batch);
			rewrite_writer->Append(batch);
			rows = Add(rows, piece.count, output.rows);
		}
		Require(rows == output.rows && rewrite_writer->SizeIfFinished() == Add(before, increment, cap),
		        "Rewrite output differs from its complete RG plan");
		active_outputs.push_back(&output);
		if (rewrite_writer->SizeIfFinished() >= files.l1_target_bytes) {
			finish_rewrite_file();
		}
	}
	finish_rewrite_file();
	auto restored_head = transaction.Head(table_id, tablet, true);
	if (restored_head.active_group_id) {
		auto last = transaction.RowGroup(table_id, tablet, restored_head.active_group_id, true);
		last.sealed = true;
		transaction.pending.row_groups.insert_or_assign({table_id, tablet, last.row_group_id}, last);
	}
	restored_head.active_group_id = saved_active;
	transaction.pending.tablet_heads.insert_or_assign(std::make_pair(table_id, tablet), restored_head);
	transaction.pending.tables.insert_or_assign(table_id, table);
	for (const auto &input : inputs) {
		transaction.pending.compactions.emplace(RowGroupCoordinate {table_id, tablet, input->original.row_group_id},
		                                        MetadataChanges::Compaction {input->original, true});
	}
	stats.groups_compacted = inputs.size();
	stats.row_rewrites = inputs.size();
	stats.output_rows = output_rows;
	return stats;
}

} // namespace

CompactionStats StageCompactionData(TransactionCore &transaction, TableId table, TabletId tablet,
                                    std::span<const RowGroupId> groups, const CompactionOptions &options,
                                    optional_ptr<SparseDeleteWaits> waits) {
	auto result = CompactInputs(transaction, table, tablet, groups, options, waits);
	if (transaction.compaction_options) {
		transaction.compaction_options->max_workspace_bytes = options.max_workspace_bytes;
	}
	return result;
}
CompactionStats StageCompactionData(TransactionCore &transaction, TableId table, TabletId tablet, RowGroupId group,
                                    const CompactionOptions &options) {
	return StageCompactionData(transaction, table, tablet, std::span<const RowGroupId>(&group, 1), options);
}

} // namespace domain_detail

idx_t StorageReadRowCapacity(const StorageOptions &options, const StorageTableDefinition &table,
                             std::span<const uint32_t> columns, bool include_targets) {
	auto bytes_per_row = domain_detail::ReadMetadataBytesPerRow(options, table, columns, include_targets);
	if (include_targets && !table.primary_key_column) {
		bytes_per_row =
		    domain_detail::Add(bytes_per_row, sizeof(string) + POSITION_PROOF_BYTES, options.max_metadata_bytes);
	} else if (include_targets) {
		const auto primary = std::find_if(table.columns.begin(), table.columns.end(), [&](const StorageColumn &column) {
			return column.column_id == table.primary_key_column;
		});
		domain_detail::Require(primary != table.columns.end(), "Storage primary key column is missing");
		const auto minimum_key_bytes = primary->type == LogicalType::BIGINT ? EncodedPrimaryKeySize(int64_t(0))
		                                                                    : EncodedPrimaryKeySize(std::string_view());
		bytes_per_row =
		    domain_detail::Add(bytes_per_row, sizeof(string) + minimum_key_bytes, options.max_metadata_bytes);
	}
	return MinValue<idx_t>(options.base.max_read_rows, options.max_metadata_bytes / bytes_per_row);
}

} // namespace rocks_storage
} // namespace duckdb
