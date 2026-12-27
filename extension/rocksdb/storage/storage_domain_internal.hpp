#pragma once

#include "../io/native_environment.hpp"
#include "storage_reservation.hpp"
#include "host_native_resources.hpp"
#include "bitmap_namespace.hpp"
#include "native_access.hpp"
#include "group_descriptor.hpp"
#include "primary_location.hpp"
#include "base_policy_options.hpp"

#include "duckdb/rocksdb/storage_domain.hpp"
#include "duckdb/rocksdb/column_page_synopsis.hpp"
#include "duckdb/rocksdb/native_delta_options.hpp"
#include "duckdb/rocksdb/storage_encoding.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/exception/transaction_exception.hpp"
#include "duckdb/storage/buffer/buffer_pool.hpp"
#include "rocksdb/cache.h"
#include "rocksdb/db.h"
#include "rocksdb/table.h"
#include "rocksdb/write_batch.h"
#include "rocksdb/write_buffer_manager.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <condition_variable>
#include <set>
#include <tuple>
#include <type_traits>

namespace duckdb {
namespace rocks_storage {
namespace domain_detail {

class PreparedWriteBatch;

inline void ValidateOperationId(std::string_view id) {
	if (id.empty() || id.size() > MAX_OPERATION_ID_BYTES) {
		throw InvalidInputException("Operation ID must contain 1 to 256 bytes");
	}
}

class CompactionInputCapacityException : public InvalidInputException {
public:
	CompactionInputCapacityException() : InvalidInputException("Compaction input exceeds budget") {
	}
};

inline void Require(bool condition, const char *message) {
	if (!condition) {
		throw InvalidInputException(message);
	}
}
inline void Check(const rocksdb::Status &status) {
	if (!status.ok()) {
		throw IOException("Rocks storage: %s", status.ToString());
	}
}
inline void CheckRead(const rocksdb::Status &status) {
	if (status.IsBusy() || status.IsMemoryLimit()) {
		throw TransactionException("Rocks native resource backpressure: %s", status.ToString());
	}
	Check(status);
}
inline idx_t Add(idx_t left, idx_t right, idx_t limit) {
	RequireStorageCapacity(left <= limit && right <= limit - left, "Storage resource budget exceeded");
	return left + right;
}
inline void UInt(string &output, uint64_t value, idx_t width = 8) {
	detail::AppendStorageUInt<detail::StorageByteOrder::BIG>(output, value, width);
}
using Reader = detail::StorageRecordReader<detail::StorageByteOrder::BIG>;

using Reservation = StorageReservation;
inline constexpr uint64_t DIRECT_INSERT_BASE_BYTES = 128ULL << 20;

inline string Key(KeyDomain domain, CatalogId catalog, TableId table = 0, TabletId tablet = 0) {
	return EncodeNamespace({domain, catalog, table, tablet});
}
inline void AppendSynopsisSuffix(string &key, uint32_t column, uint32_t page) {
	UInt(key, column, 4);
	UInt(key, page, 4);
}
inline string SynopsisKey(CatalogId catalog, TableId table, TabletId tablet, RowGroupId group, uint32_t column,
                          uint32_t page) {
	Require(group > 0 && group < UINT32_MAX, "Invalid synopsis group identity");
	auto result = Key(KeyDomain::TABLET_METADATA, catalog, table, tablet);
	result.push_back('Z');
	UInt(result, group, 4);
	AppendSynopsisSuffix(result, column, page);
	return result;
}
inline KeyRange SynopsisGroupRange(CatalogId catalog, TableId table, TabletId tablet, RowGroupId group) {
	auto prefix = Key(KeyDomain::TABLET_METADATA, catalog, table, tablet);
	prefix.push_back('Z');
	auto lower = prefix, upper = prefix;
	UInt(lower, group, 4);
	UInt(upper, group + 1, 4);
	return {std::move(lower), std::move(upper)};
}
inline string RowGroupKey(CatalogId catalog, TableId table, TabletId tablet, RowGroupId row_group) {
	auto result = Key(KeyDomain::ROW_GROUP_INDEX, catalog, table, tablet);
	UInt(result, row_group);
	return result;
}
inline KeyRange DeltaGroupRange(CatalogId catalog, TableId table, TabletId tablet, RowGroupId group) {
	Require(group > 0 && group < UINT32_MAX, "Invalid original Delta group range");
	auto lower = Key(KeyDomain::DELTA, catalog, table, tablet);
	auto upper = lower;
	UInt(lower, group, 4);
	UInt(upper, group + 1, 4);
	lower.append(8, '\0');
	upper.append(8, '\0');
	return {std::move(lower), std::move(upper)};
}
inline string TaggedKey(KeyDomain domain, CatalogId catalog, char tag, uint64_t id = 0) {
	auto result = Key(domain, catalog);
	result.push_back(tag);
	UInt(result, id);
	return result;
}
inline string Number(uint64_t value) {
	string result;
	UInt(result, value);
	return result;
}
inline uint64_t ReadNumber(std::string_view value) {
	Reader reader(value);
	const auto result = reader.Get(8);
	reader.End();
	Require(result != UINT64_MAX, "Reserved storage counter");
	return result;
}

template <class T>
inline auto BasePolicyFields(T &policy) {
	std::array<decltype(&policy.l0_target_bytes), BASE_POLICY_OPTIONS.size()> fields;
	for (idx_t index = 0; index < fields.size(); ++index) {
		if constexpr (std::is_same_v<std::remove_const_t<T>, BaseStoragePolicy>) {
			fields[index] = &(policy.*BASE_POLICY_OPTIONS[index].value);
		} else {
			fields[index] = &(policy.*BASE_POLICY_OPTIONS[index].override);
		}
	}
	return fields;
}
inline void ValidateBaseStorageOverrides(const BaseStorageOverrides &overrides) {
	const auto fields = BasePolicyFields(overrides);
	for (idx_t index = 0; index < fields.size(); ++index) {
		if (*fields[index]) {
			Require(**fields[index] <= uint64_t(INT64_MAX) && (index == 9 || **fields[index] > 0),
			        "Invalid Base storage policy value");
		}
	}
	Require(!overrides.fragmentation_percent || *overrides.fragmentation_percent <= 100,
	        "Invalid Base fragmentation percentage");
	Require((!overrides.l0_max_bytes || *overrides.l0_max_bytes >= 112) &&
	            (!overrides.l1_max_bytes || *overrides.l1_max_bytes >= 112),
	        "Base file limit cannot fit its envelope");
	auto ordered = [](const std::optional<uint64_t> &target, const std::optional<uint64_t> &maximum) {
		return !target || !maximum || *target <= *maximum;
	};
	Require(ordered(overrides.l0_target_bytes, overrides.l0_max_bytes) &&
	            ordered(overrides.l1_target_bytes, overrides.l1_max_bytes) &&
	            ordered(overrides.l0_target_bytes, overrides.l1_target_bytes) &&
	            ordered(overrides.l0_max_bytes, overrides.l1_max_bytes),
	        "Inconsistent Base file size policy");
}
inline idx_t BaseOverrideBytes(const BaseStorageOverrides &overrides) {
	idx_t bytes = 2;
	for (auto field : BasePolicyFields(overrides)) {
		bytes += field->has_value() ? 8 : 0;
	}
	return bytes;
}
inline void EncodeBaseOverrides(string &output, const BaseStorageOverrides &overrides) {
	ValidateBaseStorageOverrides(overrides);
	const auto fields = BasePolicyFields(overrides);
	uint16_t mask = 0;
	for (idx_t index = 0; index < fields.size(); ++index) {
		mask |= fields[index]->has_value() ? uint16_t(1U << index) : 0;
	}
	UInt(output, mask, 2);
	for (auto field : fields) {
		if (*field) {
			UInt(output, **field);
		}
	}
}
inline BaseStorageOverrides DecodeBaseOverrides(Reader &reader) {
	BaseStorageOverrides overrides;
	const auto fields = BasePolicyFields(overrides);
	const auto mask = reader.Get(2);
	Require((mask >> fields.size()) == 0, "Unknown Base storage override field");
	for (idx_t index = 0; index < fields.size(); ++index) {
		if (mask & (1U << index)) {
			*fields[index] = reader.Get(8);
		}
	}
	ValidateBaseStorageOverrides(overrides);
	return overrides;
}
inline void ValidateDefinition(const StorageTableDefinition &definition) {
	ValidateBaseStorageOverrides(definition.base_storage);
	Require(!definition.columns.empty() && !definition.tablets.empty(), "Storage table requires columns and tablets");
	Require(!definition.primary_key_column || definition.columns.front().column_id == definition.primary_key_column,
	        "Original physical schema requires the primary key in column zero");
	std::set<uint32_t> columns;
	for (const auto &column : definition.columns) {
		StoragePhysicalType(column.type);
		Require(column.column_id > 0 && column.column_id != UINT32_MAX && columns.insert(column.column_id).second,
		        "Invalid or duplicate storage column ID");
		if (column.column_id == definition.primary_key_column) {
			Require(!column.nullable && (column.type == LogicalType::BIGINT || column.type == LogicalType::VARCHAR),
			        "Storage primary key must be non-NULL BIGINT or VARCHAR");
		}
	}
	std::set<TabletId> tablets;
	for (auto tablet : definition.tablets) {
		Require(tablet > 0 && tablet != UINT64_MAX && tablets.insert(tablet).second, "Invalid or duplicate tablet ID");
	}
}
inline bool SameTableDefinition(const StorageTableDefinition &left, const StorageTableDefinition &right) {
	if (left.primary_key_column != right.primary_key_column || left.tablets != right.tablets ||
	    left.columns.size() != right.columns.size()) {
		return false;
	}
	for (idx_t index = 0; index < left.columns.size(); ++index) {
		const auto &a = left.columns[index];
		const auto &b = right.columns[index];
		if (a.column_id != b.column_id || a.type != b.type || a.nullable != b.nullable) {
			return false;
		}
	}
	const auto a = BasePolicyFields(left.base_storage);
	const auto b = BasePolicyFields(right.base_storage);
	for (idx_t index = 0; index < a.size(); ++index) {
		if (*a[index] != *b[index]) {
			return false;
		}
	}
	return true;
}
inline string EncodeTable(const StorageTableInfo &table) {
	ValidateDefinition(table.definition);
	string output(table.definition.primary_key_column ? "YHT1\0\2" : "YHT1\0\3", 6);
	UInt(output, table.table_id);
	UInt(output, table.schema_version);
	UInt(output, table.write_version);
	UInt(output, table.definition.primary_key_column, 4);
	UInt(output, table.definition.columns.size(), 4);
	UInt(output, table.definition.tablets.size(), 4);
	for (const auto &column : table.definition.columns) {
		UInt(output, column.column_id, 4);
		UInt(output, StoragePhysicalType(column.type), 1);
		UInt(output, column.nullable, 1);
	}
	for (auto tablet : table.definition.tablets) {
		UInt(output, tablet);
	}
	EncodeBaseOverrides(output, table.definition.base_storage);
	return output;
}
inline idx_t TableMetadataCost(idx_t record_bytes, idx_t columns, idx_t tablets, idx_t limit) {
	const idx_t column_cost = sizeof(StorageColumn) * 3 + 64;
	Require(columns <= limit / column_cost && tablets <= limit / 32, "Storage table metadata exceeds budget");
	return Add(Add(record_bytes, record_bytes, limit),
	           Add(512 + sizeof(BaseStorageOverrides) * 3, Add(columns * column_cost, tablets * 32, limit), limit),
	           limit);
}
inline bool ReadTableHeader(Reader &reader, std::string_view bytes) {
	const bool positional = bytes.starts_with(std::string_view("YHT1\0\3", 6));
	reader.ReadHeader("YHT1", positional ? 3 : 2);
	return positional;
}
inline idx_t TableMetadataCost(std::string_view bytes, idx_t limit) {
	Reader header(bytes);
	ReadTableHeader(header, bytes);
	header.Get(8);
	header.Get(8);
	header.Get(8);
	header.Get(4);
	const auto columns = header.Get(4);
	const auto tablets = header.Get(4);
	// Cover growing decode vectors, returned copies and validation tree nodes.
	return TableMetadataCost(bytes.size(), columns, tablets, limit);
}
inline StorageTableInfo DecodeTable(std::string_view bytes) {
	Reader reader(bytes);
	const bool positional = ReadTableHeader(reader, bytes);
	StorageTableInfo result;
	result.table_id = reader.Get(8);
	result.schema_version = reader.Get(8);
	result.write_version = reader.Get(8);
	result.definition.primary_key_column = uint32_t(reader.Get(4));
	Require(positional == (result.definition.primary_key_column == 0), "Table format and primary key disagree");
	const auto columns = reader.Get(4);
	const auto tablets = reader.Get(4);
	Require(columns <= bytes.size() / 6 && tablets <= bytes.size() / 8, "Invalid storage schema counts");
	for (idx_t index = 0; index < columns; ++index) {
		const auto id = uint32_t(reader.Get(4));
		const auto type = StorageLogicalType(uint8_t(reader.Get(1)));
		const auto nullable = reader.Get(1);
		Require(nullable <= 1, "Invalid nullable flag");
		result.definition.columns.push_back({id, type, nullable != 0});
	}
	result.definition.tablets.clear();
	for (idx_t index = 0; index < tablets; ++index) {
		result.definition.tablets.push_back(reader.Get(8));
	}
	result.definition.base_storage = DecodeBaseOverrides(reader);
	reader.End();
	Require(result.table_id > 0 && result.table_id != UINT64_MAX && result.schema_version > 0 &&
	            result.schema_version != UINT64_MAX && result.write_version != UINT64_MAX,
	        "Invalid storage table version");
	ValidateDefinition(result.definition);
	return result;
}
inline string EncodeRowGroup(const StorageRowGroupInfo &row_group) {
	Require(row_group.row_group_id > 0 && row_group.row_group_id < UINT32_MAX && row_group.row_count <= UINT32_MAX &&
	            row_group.delta_rows_per_range > 0,
	        "Invalid storage row_group coordinates");
	Require(row_group.pages.size() <= UINT32_MAX, "Original group page directory capacity exceeded");
	return migration::codec::EncodeGroupDescriptor(row_group);
}
inline StorageRowGroupInfo DecodeRowGroup(std::string_view bytes, RowGroupId expected, uint32_t delta_rows) {
	Require(expected > 0 && expected < UINT32_MAX, "Original group ID capacity exceeded");
	auto decoded = migration::codec::DecodeGroup(rocksdb::Slice(bytes.data(), bytes.size()), uint32_t(expected));
	Require(decoded.ok(), decoded.ok() ? "" : decoded.error().message.c_str());
	auto result = std::move(decoded.value());
	result.delta_rows_per_range = delta_rows;
	return result;
}

struct PendingBaseRef {
	CatalogId catalog_id;
	TableId table_id;
	ObjectId object_id;
	SchemaVersion schema_version;
	struct Page {
		uint32_t column_id;
		uint32_t column_ordinal;
		uint32_t page_ordinal;
		uint64_t bytes;
	};
	vector<Page> pages;
	uint64_t commit_ms = 0;
};
class PendingBaseData {
public:
	PendingBaseData(BufferManager &manager, std::span<const std::string_view> input, idx_t limit) : memory(manager, 0) {
		Require(!input.empty() && input.size() <= limit / 64 && input.size() <= UINT64_MAX / sizeof(string) / 2,
		        "Invalid private pending page count");
		idx_t upper = Add(sizeof(*this) + 128, input.size() * sizeof(string) * 2, UINT64_MAX);
		for (auto page : input) {
			Require(page.size() >= 64, "Private pending page is missing its original envelope");
			data_bytes = Add(data_bytes, page.size(), limit);
			upper = Add(upper, Add(Add(page.size(), page.size(), UINT64_MAX), 64, UINT64_MAX), UINT64_MAX);
		}
		memory.Resize(upper);
		pages.reserve(input.size());
		Require(pages.capacity() <= upper / sizeof(string), "Private pending page directory exceeds reservation");
		idx_t actual = Add(sizeof(*this) + 128, pages.capacity() * sizeof(string), upper);
		for (auto page : input) {
			pages.emplace_back(page.data(), page.size());
			actual = Add(actual, pages.back().capacity() + 1, upper);
		}
		memory.Resize(actual);
	}
	idx_t ReservedBytes() const {
		return memory.bytes;
	}
	idx_t DataBytes() const {
		return data_bytes;
	}
	idx_t PageCount() const {
		return pages.size();
	}
	std::string_view Page(idx_t index) const {
		Require(index < pages.size(), "Private pending page index is out of bounds");
		return pages[index];
	}

private:
	Reservation memory;
	vector<string> pages;
	idx_t data_bytes = 0;
};

inline string PendingBasePrefix(CatalogId catalog, TableId table, TabletId tablet, RowGroupId group, ObjectId object) {
	Require(group > 0 && group < UINT32_MAX && object > 0 && object != UINT64_MAX, "Invalid pending Base identity");
	auto key = Key(KeyDomain::PENDING_BASE, catalog, table, tablet);
	UInt(key, group);
	UInt(key, object);
	return key;
}
inline string PendingBaseKey(CatalogId catalog, TableId table, TabletId tablet, RowGroupId group, ObjectId object,
                             uint32_t column) {
	Require(column > 0 && column != UINT32_MAX, "Invalid pending Base column");
	auto key = PendingBasePrefix(catalog, table, tablet, group, object);
	UInt(key, column, 4);
	return key;
}
inline KeyRange PendingBaseRange(CatalogId catalog, TableId table, TabletId tablet, RowGroupId group, ObjectId object) {
	auto lower = PendingBasePrefix(catalog, table, tablet, group, object);
	auto upper = Key(KeyDomain::PENDING_BASE, catalog, table, tablet);
	UInt(upper, group);
	UInt(upper, object + 1);
	return {std::move(lower), std::move(upper)};
}
struct UnpublishedBase {
	BaseFileRef reference;
	TabletId tablet;
	uint64_t transaction;
	BaseFileLevel level;
	bool discarded = false;
	string header;
};
inline string UnpublishedBaseKey(CatalogId catalog, ObjectId object) {
	return TaggedKey(KeyDomain::CATALOG, catalog, 'I', object);
}
inline string EncodeUnpublishedBase(const UnpublishedBase &entry) {
	ValidateBaseFileRef(entry.reference);
	Require(entry.tablet > 0 && entry.tablet != UINT64_MAX && entry.transaction > 0 &&
	            entry.transaction != UINT64_MAX && entry.header.size() == 64 &&
	            (entry.level == BaseFileLevel::L0 || entry.level == BaseFileLevel::L1),
	        "Invalid unpublished Base ownership");
	string bytes("YHUP\0\1", 6);
	for (auto id : {entry.reference.catalog_id, entry.reference.table_id, entry.reference.object_id,
	                entry.reference.schema_version, entry.tablet, entry.transaction}) {
		UInt(bytes, id);
	}
	UInt(bytes, uint8_t(entry.level), 1);
	UInt(bytes, entry.discarded ? 1 : 0, 1);
	bytes.append(entry.header);
	return bytes;
}
inline UnpublishedBase DecodeUnpublishedBase(std::string_view bytes) {
	Reader reader(bytes);
	reader.ReadHeader("YHUP", 1);
	BaseFileRef reference {reader.Get(8), reader.Get(8), reader.Get(8), reader.Get(8)};
	reference.file_size = 112;
	reference.relative_locator = BaseObjectLocator(reference.object_id);
	const auto tablet = reader.Get(8), transaction = reader.Get(8);
	const auto level = reader.Get(1), discarded = reader.Get(1);
	Require(level <= 1 && discarded <= 1, "Invalid unpublished Base disposition");
	UnpublishedBase result {std::move(reference), tablet,         transaction,
	                        BaseFileLevel(level), discarded != 0, string(reader.Take(64))};
	reader.End();
	EncodeUnpublishedBase(result);
	return result;
}
struct FilePin {};
struct BaseEntry {
	BaseFileRef reference {};
	BaseReadScope scope;
	CommitVersion commit_version = 0;
	uint32_t statement_ordinal = 0;
	uint32_t piece_ordinal = 0;
	shared_ptr<PreparedBaseFile> prepared;
	shared_ptr<FilePin> pin;
	vector<uint32_t> columns;
	std::optional<PendingBaseRef> pending;
	shared_ptr<const PendingBaseData> pending_data;
	CatalogId Catalog() const {
		return pending ? pending->catalog_id : reference.catalog_id;
	}
	TableId Table() const {
		return pending ? pending->table_id : reference.table_id;
	}
	SchemaVersion Schema() const {
		return pending ? pending->schema_version : reference.schema_version;
	}
	ObjectId Object() const {
		return pending ? pending->object_id : reference.object_id;
	}
};
inline string EncodeBaseSource(const BaseEntry &entry) {
	if (!entry.pending) {
		Require(!entry.pending_data, "External Base cannot own private pending pages");
		return EncodeBaseFileRef(entry.reference);
	}
	Require(entry.reference == BaseFileRef {} && !entry.prepared && !entry.pin,
	        "Pending Base cannot also own an external file");
	const auto &source = *entry.pending;
	string output("YHP1\0\2", 6);
	for (auto id : {source.catalog_id, source.table_id, source.object_id, source.schema_version}) {
		Require(id > 0 && id != UINT64_MAX, "Invalid pending Base source identity");
		UInt(output, id);
	}
	UInt(output, source.pages.size(), 4);
	Require(!source.pages.empty() && source.pages.size() == entry.columns.size(),
	        "Pending Base column coverage mismatch");
	for (idx_t index = 0; index < source.pages.size(); ++index) {
		const auto &page = source.pages[index];
		Require(page.column_id > 0 && page.column_id != UINT32_MAX && page.column_id == entry.columns[index] &&
		            page.bytes >= 64 && page.bytes <= UINT32_MAX && page.column_ordinal < UINT32_MAX &&
		            page.page_ordinal < UINT32_MAX,
		        "Invalid pending Base page directory");
		UInt(output, page.column_id, 4);
		UInt(output, page.column_ordinal, 4);
		UInt(output, page.page_ordinal, 4);
		UInt(output, page.bytes);
	}
	Require(source.commit_ms <= uint64_t(INT64_MAX), "Invalid pending Base commit time");
	UInt(output, source.commit_ms);
	return output;
}
inline idx_t BaseScratchBytes(const vector<BaseEntry> &entries, idx_t limit) {
	idx_t bytes = 128;
	for (const auto &entry : entries) {
		bytes = Add(bytes, 2048, limit);
		bytes = Add(bytes, entry.columns.size() * 16, limit);
		if (entry.pending) {
			bytes = Add(bytes, entry.pending->pages.size() * 128, limit);
		}
	}
	return bytes;
}
inline string EncodeManifest(const vector<BaseEntry> &entries) {
	string output("YHM1\0\5", 6);
	UInt(output, entries.size(), 4);
	for (const auto &entry : entries) {
		UInt(output, entry.pending ? 1 : 0, 1);
		const auto ref = EncodeBaseSource(entry);
		UInt(output, ref.size(), 4);
		output.append(ref);
		for (auto coordinate : {entry.scope.row_group_id, uint64_t(entry.scope.row_count),
		                        uint64_t(entry.scope.first_row), entry.commit_version}) {
			UInt(output, coordinate);
		}
		UInt(output, entry.statement_ordinal, 4);
		UInt(output, entry.piece_ordinal, 4);
		Require(entry.columns.size() <= UINT32_MAX, "Too many Base manifest columns");
		UInt(output, entry.columns.size(), 4);
		uint32_t previous = 0;
		for (auto column : entry.columns) {
			Require(column > previous, "Base manifest columns must be positive and ordered");
			UInt(output, column, 4);
			previous = column;
		}
	}
	return output;
}
inline vector<BaseEntry> DecodeManifest(std::string_view bytes) {
	Reader reader(bytes);
	reader.ReadHeader("YHM1", 5);
	const auto count = reader.Get(4);
	Require(count <= bytes.size() / 64, "Invalid Base manifest count");
	vector<BaseEntry> result;
	for (idx_t index = 0; index < count; ++index) {
		BaseEntry entry;
		const auto kind = reader.Get(1);
		Require(kind <= 1, "Unknown Base source kind");
		const auto length = reader.Get(4);
		const auto source = reader.Take(length);
		if (kind == 0) {
			entry.reference = DecodeBaseFileRef(source);
		} else {
			Reader pending(source);
			pending.ReadHeader("YHP1", 2);
			PendingBaseRef ref {pending.Get(8), pending.Get(8), pending.Get(8), pending.Get(8)};
			const auto pages = pending.Get(4);
			Require(pages <= source.size() / 20, "Invalid pending Base page count");
			for (idx_t page = 0; page < pages; ++page) {
				ref.pages.push_back(
				    {uint32_t(pending.Get(4)), uint32_t(pending.Get(4)), uint32_t(pending.Get(4)), pending.Get(8)});
			}
			ref.commit_ms = pending.Get(8);
			Require(ref.commit_ms > 0 && ref.commit_ms <= uint64_t(INT64_MAX), "Invalid committed pending Base time");
			pending.End();
			entry.pending = std::move(ref);
		}
		entry.scope = {reader.Get(8), reader.Get(8), reader.Get(8)};
		entry.commit_version = reader.Get(8);
		entry.statement_ordinal = uint32_t(reader.Get(4));
		entry.piece_ordinal = uint32_t(reader.Get(4));
		const auto column_count = reader.Get(4);
		Require(column_count <= bytes.size() / 4, "Invalid Base manifest column count");
		Reader columns(reader.Take(column_count * 4));
		uint32_t previous = 0;
		for (idx_t column = 0; column < column_count; ++column) {
			const auto id = uint32_t(columns.Get(4));
			Require(id > previous, "Base manifest columns must be positive and ordered");
			entry.columns.push_back(id);
			previous = id;
		}
		Require(entry.commit_version > 0 && entry.commit_version != UINT64_MAX &&
		            entry.statement_ordinal != UINT32_MAX && entry.piece_ordinal != UINT32_MAX,
		        "Invalid Base manifest order");
		if (entry.pending) {
			EncodeBaseSource(entry);
		}
		result.push_back(std::move(entry));
	}
	reader.End();
	return result;
}
inline string ManifestKey(CatalogId catalog, TableId table, TabletId tablet, RowGroupId row_group) {
	auto key = Key(KeyDomain::MANIFEST, catalog, table, tablet);
	UInt(key, row_group);
	return key;
}
inline string ManifestGenerationKey(CatalogId catalog, TableId table, TabletId tablet, RowGroupId row_group) {
	return ManifestKey(catalog, table, tablet, row_group) + 'G';
}

inline string PendingBytesKey(CatalogId catalog, TableId table = 0, TabletId tablet = 0) {
	Require((!tablet || table) && table < UINT64_MAX && tablet < UINT64_MAX, "Invalid pending byte counter scope");
	auto key = Key(KeyDomain::CATALOG, catalog) + 'P';
	if (table) {
		key += Number(table);
		if (tablet) {
			key += Number(tablet);
		}
	}
	return key;
}
inline string BaseFileCountKey(CatalogId catalog, TableId table, TabletId tablet) {
	Require(table > 0 && table < UINT64_MAX && tablet > 0 && tablet < UINT64_MAX,
	        "Invalid physical Base file counter scope");
	return Key(KeyDomain::CATALOG, catalog) + 'N' + Number(table) + Number(tablet);
}
inline string BaseFileCountFormatKey(CatalogId catalog) {
	return Key(KeyDomain::CATALOG, catalog) + 'n';
}
inline uint64_t DecodePendingBytes(std::string_view bytes) {
	Require(bytes.size() == 8, "Invalid pending byte counter length");
	const auto value = ReadNumber(bytes);
	Require(value <= uint64_t(INT64_MAX), "Invalid pending byte counter value");
	return value;
}
inline uint64_t PendingBytes(const vector<BaseEntry> &bases) {
	uint64_t bytes = 0;
	for (const auto &base : bases) {
		if (base.pending) {
			for (const auto &page : base.pending->pages) {
				bytes = Add(bytes, page.bytes, INT64_MAX);
			}
		}
	}
	return bytes;
}

struct NativeLockDeleter {
	std::shared_ptr<rocksdb::Env> owner;
	void operator()(rocksdb::FileLock *lock) const {
		owner->UnlockFile(lock).PermitUncheckedError();
	}
};

class StorageRecoveryFence {
public:
	operator bool() const {
		return flags.load(std::memory_order_acquire) != 0;
	}
	void operator=(bool active) {
		if (active) {
			flags.fetch_or(WRITE, std::memory_order_release);
		} else {
			flags.fetch_and(uint8_t(~WRITE), std::memory_order_release);
		}
	}
	void FenceMaintenance() noexcept {
		flags.fetch_or(MAINTENANCE, std::memory_order_release);
	}

private:
	static constexpr uint8_t WRITE = 1;
	static constexpr uint8_t MAINTENANCE = 2;
	std::atomic<uint8_t> flags {0};
};

inline string OperationReceiptKey(CatalogId catalog, std::string_view id) {
	ValidateOperationId(id);
	auto key = TaggedKey(KeyDomain::COMMIT_RECEIPT, catalog, 'O');
	key.append(id);
	return key;
}

inline string EncodeOperationReceipt(const OperationReceipt &receipt) {
	ValidateCommitOutcome(receipt.outcome);
	Require(receipt.outcome.state == CommitState::COMMITTED && receipt.sync_requested,
	        "Invalid synchronous operation receipt");
	string value(reinterpret_cast<const char *>(receipt.request_digest.data()), receipt.request_digest.size());
	UInt(value, receipt.outcome.transaction_id);
	UInt(value, receipt.outcome.commit_version);
	value.push_back(1);
	return value;
}

struct DomainCore {
	std::atomic<bool> delta_pressure {false};
	bool positional_tables = false;

	StorageTableInfo DecodeCatalogTable(std::string_view bytes) const {
		auto table = DecodeTable(bytes);
		Require(positional_tables || table.definition.primary_key_column, "Positional table in a keyed catalog");
		return table;
	}

	BaseStoragePolicy BaseStorageDefaults() const {
		const auto policy = options.base_storage_source ? options.base_storage_source() : options.base_storage;
		return ResolveBaseStoragePolicy(policy, {});
	}

	DomainCore(FileSystem &fs, BufferManager &manager, string root, CatalogId catalog, StorageOptions options,
	           const NativeDeltaOptions &native_options)
	    : fs(fs), manager(manager), root(std::move(root)), catalog(catalog), options(options),
	      read_workspace(std::make_shared<HostNativeAdmission>(manager)), pressure_memory(manager, 0) {
		EncodeSnapshot({catalog, 1, 0, 0});
		BaseStorageDefaults();
		this->options.base.verified_pages = CreateVerifiedBasePages(manager, options.read_only);
		Require(options.max_metadata_bytes >= 1024 && options.max_metadata_bytes <= idx_t(INT32_MAX) &&
		            options.max_transaction_bytes >= 1024 && options.max_transaction_bytes <= idx_t(INT32_MAX) &&
		            options.delta_rows_per_range > 0 && options.id_reservation_size > 0 &&
		            options.rowgroup_max_rows > 0 && options.rowgroup_max_rows <= UINT32_MAX &&
		            options.rowgroup_max_bytes > 0 && options.base.max_page_bytes > 0,
		        "Invalid storage domain resource options");
		native_resources =
		    native_options.native_resources ? native_options.native_resources : CreateHostNativeResources(manager);
		Require(!native_options.native_resources || !native_options.env,
		        "Shared native environment must be configured before opening the owner");
		if (native_options.env) {
			const auto configured = native_resources->SetEnvironmentBeforeOpen(native_options.env);
			Require(configured.ok(), "Native environment is frozen");
		}
		const auto marker = fs.JoinPath(this->root, "catalog.identity");
		string identity("YHC1\0\32", 6);
		UInt(identity, catalog);
		const bool existed = fs.DirectoryExists(this->root);
		bool fresh = false;
		if (existed && fs.FileExists(marker)) {
			auto file = fs.OpenFile(marker, FileFlags::FILE_FLAGS_READ);
			Require(file->GetFileSize() == int64_t(identity.size()), "Unknown storage catalog identity format");
			string bytes(identity.size(), '\0');
			file->Read(bytes.data(), bytes.size(), 0);
			positional_tables = bytes == identity;
			if (!positional_tables) {
				identity[5] = 25;
				Require(bytes == identity, "Unknown or mismatched storage catalog identity");
			}
			Require(fs.DirectoryExists(fs.JoinPath(this->root, "delta")), "Storage catalog Delta directory is missing");
		} else {
			Require(!options.read_only, "Read-only Rocks storage cannot initialize a missing catalog");
			positional_tables = true;
			if (existed) {
				bool empty = true;
				Require(fs.ListFiles(this->root, [&](const string &, bool) { empty = false; }) && empty,
				        "Refusing to initialize an unknown nonempty storage directory");
			} else {
				fs.CreateDirectory(this->root);
			}
			auto file = fs.OpenFile(marker, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE |
			                                    FileFlags::FILE_FLAGS_EXCLUSIVE_CREATE);
			fs.Write(*file, identity.data(), identity.size(), 0);
			file->Sync();
			file->Close();
			fs.DirectorySync(this->root);
			if (!existed) {
				fs.DirectorySync(fs.JoinPath(this->root, ".."));
			}
			fresh = true;
		}
		rocksdb::Options native;
		native.create_if_missing = fresh;
		native.compression = rocksdb::kLZ4Compression;
		native_resources->ConfigureDatabase(native);
		native_resources->ConfigureColumnFamily(native);
		native.merge_operator = std::make_shared<CatalogBitmapMerge>(catalog, native_resources);
		env = DurableNativeEnvironment(fs, std::shared_ptr<rocksdb::Env>(native_resources, native.env));
		native.env = env.get();
		const auto delta_path = fs.JoinPath(this->root, "delta");
		if (options.read_only) {
			const auto lock_path = fs.JoinPath(delta_path, "LOCK");
			Require(fs.FileExists(lock_path), "Read-only Rocks storage requires an existing lock file");
			// Native read-only open does not lock: exclude writers before recovering its immutable view.
			rocksdb::FileLock *lock = nullptr;
			Check(env->LockFile(lock_path, &lock));
			readonly_lock = std::unique_ptr<rocksdb::FileLock, NativeLockDeleter>(lock, NativeLockDeleter {env});
			// The ordinary reader supports snapshots and committed data that still resides in WAL.
			std::vector<rocksdb::ColumnFamilyDescriptor> families {
			    {rocksdb::kDefaultColumnFamilyName, rocksdb::ColumnFamilyOptions(native)}};
			std::vector<rocksdb::ColumnFamilyHandle *> handles;
			const auto status = rocksdb::DB::OpenForReadOnly(native, delta_path, families, &handles, &db, false);
			for (auto handle : handles) {
				delete handle;
			}
			Check(status);
		} else {
			Check(rocksdb::DB::Open(native, delta_path, &db));
		}
		if (fresh) {
			rocksdb::WriteBatch batch;
			batch.Put(Key(KeyDomain::CATALOG, catalog), EncodeSnapshot({catalog, 1, 0, 0}));
			batch.Put(PendingBytesKey(catalog), Number(0));
			batch.Put(BaseFileCountFormatKey(catalog), Number(1));
			Check(Write(batch));
			fs.DirectorySync(this->root);
		}
		const auto descriptor = DecodeSnapshot(GetRequired({}, Key(KeyDomain::CATALOG, catalog)));
		Require(descriptor.catalog_id == catalog, "Storage catalog identity mismatch");
		Require(GetRequired({}, BaseFileCountFormatKey(catalog)) == Number(1),
		        "Unsupported physical Base ownership accounting format");
		pending_account.emplace(native_resources, DecodePendingBytes(GetRequired({}, PendingBytesKey(catalog))));
		transaction_high = Counter('T');
		object_high = Counter('O');
		opened_transaction_high = transaction_high;
	}
	bool GetPinned(const rocksdb::ReadOptions &reads, const string &key, rocksdb::PinnableSlice &value,
	               bool cache_fallback) const {
		auto governed = reads;
		if (governed.rate_limiter_priority == rocksdb::Env::IO_TOTAL) {
			governed.rate_limiter_priority = rocksdb::Env::IO_USER;
		}
		auto status = db->Get(governed, db->DefaultColumnFamily(), key, &value);
		if (cache_fallback && governed.fill_cache && status.IsMemoryLimit()) {
			value.Reset();
			governed.fill_cache = false;
			status = db->Get(governed, db->DefaultColumnFamily(), key, &value);
		}
		if (status.IsNotFound()) {
			return false;
		}
		CheckRead(status);
		Require(value.size() <= options.max_metadata_bytes, "Storage metadata record exceeds budget");
		return true;
	}
	std::optional<string> Get(const rocksdb::ReadOptions &reads, const string &key) const {
		rocksdb::PinnableSlice value;
		if (!GetPinned(reads, key, value, false)) {
			return std::nullopt;
		}
		return string(value.data(), value.size());
	}
	string GetRequired(const rocksdb::ReadOptions &reads, const string &key) const {
		auto result = Get(reads, key);
		Require(result.has_value(), "Required storage metadata is missing");
		return std::move(*result);
	}
	uint64_t CurrentBaseFileCount(TableId table, TabletId tablet) const {
		const auto value = Get({}, BaseFileCountKey(catalog, table, tablet));
		return value ? DecodePendingBytes(*value) : 0;
	}
	void ChangeBaseFileCount(rocksdb::WriteBatch &batch, TableId table, TabletId tablet, bool increase) const {
		const auto current = CurrentBaseFileCount(table, tablet);
		Require(increase || current > 0, "Physical Base file counter underflow");
		const auto next = increase ? Add(current, 1, INT64_MAX) : current - 1;
		if (next) {
			Check(batch.Put(BaseFileCountKey(catalog, table, tablet), Number(next)));
		} else {
			Check(batch.Delete(BaseFileCountKey(catalog, table, tablet)));
		}
	}
	bool BaseFileCreationMustWait(TableId table, TabletId tablet, uint64_t maximum) {
		const auto scope = std::make_pair(table, tablet);
		const auto count = CurrentBaseFileCount(table, tablet);
		const auto resume = (maximum / 100) * 60 + ((maximum % 100) * 60) / 100;
		if (!maximum || count <= resume) {
			if (base_file_stalls.erase(scope)) {
				pressure_memory.Resize(pressure_memory.bytes - 256);
			}
			return false;
		}
		if (count >= maximum && !base_file_stalls.count(scope)) {
			const auto before = pressure_memory.bytes;
			pressure_memory.Resize(Add(before, 256, options.max_metadata_bytes));
			try {
				base_file_stalls.insert(scope);
			} catch (...) {
				pressure_memory.Resize(before);
				throw;
			}
		}
		return base_file_stalls.count(scope) != 0;
	}
	bool BaseFilePressure(TableId table, TabletId tablet) {
		const auto bytes = Get({}, Key(KeyDomain::TABLE_METADATA, catalog, table));
		if (!bytes) {
			BaseFileCreationMustWait(table, tablet, 0);
			return false;
		}
		Reservation metadata(manager, TableMetadataCost(*bytes, options.max_metadata_bytes));
		const auto policy =
		    ResolveBaseStoragePolicy(BaseStorageDefaults(), DecodeCatalogTable(*bytes).definition.base_storage);
		const auto stalled = BaseFileCreationMustWait(table, tablet, policy.max_files);
		const auto soft = (policy.max_files / 100) * 80 + ((policy.max_files % 100) * 80 + 99) / 100;
		return stalled || (policy.max_files && CurrentBaseFileCount(table, tablet) >= soft);
	}
	uint64_t CurrentPendingTablet(TableId table, TabletId tablet) const {
		const auto bytes = Get({}, PendingBytesKey(catalog, table, tablet));
		if (bytes) {
			return DecodePendingBytes(*bytes);
		}
		Require(!Get({}, Key(KeyDomain::TABLE_METADATA, catalog, table)), "Required pending tablet counter is missing");
		return 0;
	}
	void ClearPendingStall(const std::pair<TableId, TabletId> &scope) {
		if (pending_stalls.erase(scope)) {
			pressure_memory.Resize(pressure_memory.bytes - 256);
		}
	}
	template <class GROWTHS>
	bool PendingWriteMustWait(const GROWTHS &growths) {
		if (growths.empty()) {
			return false;
		}
		const auto resume = native_resources->pending_tablet_resume_bytes();
		auto item = pending_stalls.upper_bound(pending_stall_after);
		if (item == pending_stalls.end()) {
			item = pending_stalls.begin();
		}
		for (idx_t examined = 0; item != pending_stalls.end() && examined < 64; ++examined) {
			const auto scope = *item++;
			pending_stall_after = scope;
			if (CurrentPendingTablet(scope.first, scope.second) <= resume) {
				ClearPendingStall(scope);
			}
		}
		if (item == pending_stalls.end()) {
			pending_stall_after = {};
		}
		bool wait = false;
		const auto hard = native_resources->pending_tablet_hard_bytes();
		for (const auto &growth : growths) {
			Require(growth.bytes < hard, "One tablet pending payload reaches its hard limit");
			const auto scope = std::make_pair(growth.table, growth.tablet);
			const auto current = CurrentPendingTablet(growth.table, growth.tablet);
			if (current <= resume) {
				ClearPendingStall(scope);
			}
			if (pending_stalls.count(scope)) {
				wait = true;
				continue;
			}
			if (current >= hard - growth.bytes) {
				const auto before = pressure_memory.bytes;
				pressure_memory.Resize(Add(before, 256, options.max_metadata_bytes));
				try {
					pending_stalls.insert(scope);
				} catch (...) {
					pressure_memory.Resize(before);
					throw;
				}
				wait = true;
			}
		}
		return wait;
	}
	std::optional<OperationReceipt> FindReceipt(std::string_view id) const {
		ValidateOperationId(id);
		Require(!recovery, "Storage domain requires recovery before operation receipt lookup");
		Reservation memory(manager, 1024);
		const auto value = Get({}, OperationReceiptKey(catalog, id));
		if (!value) {
			return std::nullopt;
		}
		Require(value->size() == 49 && (*value)[48] == 1, "Invalid operation receipt");
		OperationReceipt receipt;
		std::copy_n(reinterpret_cast<const uint8_t *>(value->data()), 32, receipt.request_digest.begin());
		receipt.outcome = {CommitState::COMMITTED, ReadNumber(std::string_view(*value).substr(32, 8)),
		                   ReadNumber(std::string_view(*value).substr(40, 8))};
		receipt.sync_requested = true;
		ValidateCommitOutcome(receipt.outcome);
		Require(ResolveCommit(receipt.outcome.transaction_id).commit_version == receipt.outcome.commit_version,
		        "Operation receipt does not match transaction receipt");
		return receipt;
	}
	CommitOutcome ResolveCommit(uint64_t id) const {
		Require(id > 0 && id != UINT64_MAX, "Invalid transaction receipt ID");
		auto value = Get({}, TaggedKey(KeyDomain::COMMIT_RECEIPT, catalog, 'R', id));
		if (value) {
			const auto version = ReadNumber(*value);
			CommitOutcome result {CommitState::COMMITTED, id, version};
			ValidateCommitOutcome(result);
			return result;
		}
		return {(!recovery && id <= opened_transaction_high) ? CommitState::REJECTED : CommitState::UNKNOWN, id, 0};
	}
	uint64_t Counter(char kind) const {
		auto value = Get({}, TaggedKey(KeyDomain::CATALOG, catalog, kind));
		return value ? ReadNumber(*value) : 0;
	}
	BaseFileOptions BaseOptions(uint64_t original_page_limit = 0) const {
		auto result = options.base;
		if (original_page_limit) {
			Require(original_page_limit > 64, "Original column page limit cannot fit values");
			result.max_page_bytes = original_page_limit - 64;
		}
		result.rate_limiter =
		    std::shared_ptr<rocksdb::RateLimiter>(native_resources, native_resources->rate_limiter().get());
		return result;
	}
	std::unique_ptr<rocksdb::Iterator> TryNewIterator(const rocksdb::ReadOptions &reads) const {
		return migration::TryNewGovernedIterator(*db, native_resources, reads);
	}
	std::unique_ptr<rocksdb::Iterator> NewIterator(const rocksdb::ReadOptions &reads) const {
		auto it = TryNewIterator(reads);
		if (!it) {
			it.reset(rocksdb::NewErrorIterator(rocksdb::Status::Busy("node iterator slots exhausted")));
		}
		return it;
	}
	rocksdb::Status Write(PreparedWriteBatch &batch);
	template <class BEFORE_WRITE>
	rocksdb::Status Write(PreparedWriteBatch &batch, BEFORE_WRITE before_write, bool maintenance = false);
	rocksdb::Status Write(rocksdb::WriteBatch &batch) {
		return Write(batch, [] {});
	}
	template <class BEFORE_WRITE>
	rocksdb::Status Write(rocksdb::WriteBatch &batch, BEFORE_WRITE before_write, uint64_t payload_bytes = 0,
	                      bool maintenance = false) {
		Require(!options.read_only, "Read-only Rocks storage cannot write");
		Require(!recovery, "Storage domain requires recovery");
		auto admitted = native_resources->TryAdmitWriteBatch(batch, payload_bytes,
		                                                     maintenance ? migration::NativeWriteKind::Maintenance
		                                                                 : migration::NativeWriteKind::Ordinary);
		if (!admitted.ok()) {
			if (admitted.error().code == migration::ErrorCode::kBackpressure) {
				throw TransactionException("Rocks native resource backpressure: %s", admitted.error().message);
			}
			if (admitted.error().code == migration::ErrorCode::kCapacityExceeded) {
				throw InvalidInputException("Rocks native write capacity exceeded: %s", admitted.error().message);
			}
			throw IOException("Rocks native write admission failed: %s", admitted.error().message);
		}
		before_write();
		++write_attempts;
		// Submission can make the durable outcome uncertain even if native code throws.
		recovery = true;
		try {
			const auto status = db->Write(migration::ForegroundWriteOptions(true), &batch);
			if (status.ok()) {
				recovery = false;
			}
			pending_changed.notify_all();
			return status;
		} catch (...) {
			pending_changed.notify_all();
			throw;
		}
	}
	DiskSpaceInfo QueryDiskSpace() const {
		auto info = fs.GetDiskSpace(root);
		if (!info || !info->capacity_bytes || info->available_bytes > info->capacity_bytes ||
		    info->available_bytes > info->free_bytes || info->volume_id.empty() || info->volume_id.size() > 4096) {
			throw IOException("Storage disk capacity query failed or lacks a stable volume identity");
		}
		return std::move(*info);
	}
	void EnsureDiskAccount() {
		{
			std::lock_guard<std::mutex> guard(disk_gate);
			if (disk_account) {
				return;
			}
		}
		const auto info = QueryDiskSpace();
		auto acquired = native_resources->AcquireDiskVolume(info.volume_id);
		if (!acquired.ok()) {
			throw OutOfMemoryException("Storage disk pressure admission failed: %s", acquired.error().message);
		}
		std::lock_guard<std::mutex> guard(disk_gate);
		if (!disk_account) {
			disk_account.emplace(std::move(acquired.value()));
		}
		if (disk_account->volume() != info.volume_id) {
			throw IOException("Storage disk capacity volume changed; reopen the catalog");
		}
	}
	bool DiskWriteMustWait() {
		const auto info = QueryDiskSpace();
		std::lock_guard<std::mutex> guard(disk_gate);
		if (!disk_account || disk_account->volume() != info.volume_id) {
			throw IOException("Storage disk capacity volume changed; reopen the catalog");
		}
		return disk_account->MustWait(info.available_bytes, info.capacity_bytes);
	}
	bool DiskPressure() {
		try {
			EnsureDiskAccount();
			const auto info = QueryDiskSpace();
			std::lock_guard<std::mutex> guard(disk_gate);
			if (disk_account->volume() != info.volume_id) {
				return true;
			}
			return disk_account->Pressure(info.available_bytes, info.capacity_bytes);
		} catch (const IOException &) {
			return true;
		}
	}
	idx_t DiskRetainedBytes() const {
		std::lock_guard<std::mutex> guard(disk_gate);
		return disk_account ? disk_account->reserved_bytes() : 0;
	}
	uint64_t Allocate(bool transaction) {
		std::lock_guard<std::mutex> guard(gate);
		Require(!options.read_only, "Read-only Rocks storage cannot allocate persistent IDs");
		Require(!recovery, "Storage domain requires recovery");
		auto &next = transaction ? next_transaction : next_object;
		auto &high = transaction ? transaction_high : object_high;
		if (next == 0 || next > high) {
			Require(high <= UINT64_MAX - 1 - options.id_reservation_size, "Storage ID space exhausted");
			const auto reserved = high + options.id_reservation_size;
			rocksdb::WriteBatch batch;
			batch.Put(TaggedKey(KeyDomain::CATALOG, catalog, transaction ? 'T' : 'O'), Number(reserved));
			const auto status = Write(batch);
			if (!status.ok()) {
				recovery = true;
				Check(status);
			}
			next = high + 1;
			high = reserved;
		}
		return next++;
	}
	FileSystem &fs;
	BufferManager &manager;
	string root;
	CatalogId catalog;
	StorageOptions options;
	std::shared_ptr<HostNativeAdmission> read_workspace;
	std::shared_ptr<migration::NativeResources> native_resources;
	std::shared_ptr<rocksdb::Env> env;
	mutable std::mutex disk_gate;
	std::optional<migration::NativeResources::DiskAccount> disk_account;
	std::unique_ptr<rocksdb::FileLock, NativeLockDeleter> readonly_lock;
	std::unique_ptr<rocksdb::DB> db;
	std::optional<migration::NativeResources::PendingAccount> pending_account;
	mutable std::mutex gate;
	std::condition_variable pending_changed;
	Reservation pressure_memory;
	std::set<std::pair<TableId, TabletId>> pending_stalls;
	std::set<std::pair<TableId, TabletId>> base_file_stalls;
	std::map<std::pair<TableId, TabletId>, bool> maintenance_scopes;
	std::pair<TableId, TabletId> pending_stall_after {};
	std::mutex reclamation_gate;
	ObjectId next_reclaim_object = 0;
	ObjectId next_unpublished_object = 0;
	bool reclaim_unpublished_first = false;
	TableId next_dropped_table = 0;
	StorageRecoveryFence recovery;
	uint64_t write_attempts = 0;
	uint64_t transaction_high = 0;
	uint64_t object_high = 0;
	uint64_t next_transaction = 0;
	uint64_t next_object = 0;
	uint64_t opened_transaction_high = 0;
	std::mutex pins_gate;
	std::map<ObjectId, weak_ptr<FilePin>> pins;
	std::multiset<CommitVersion> snapshot_horizons;
};

struct TabletMaintenanceGuard {
	TabletMaintenanceGuard(shared_ptr<DomainCore> domain, std::pair<TableId, TabletId> scope, std::stop_token stop)
	    : domain(std::move(domain)), scope(scope), control(this->domain->manager, 0) {
		std::unique_lock<std::mutex> guard(this->domain->gate);
		std::stop_callback wake(stop, [&] { this->domain->pending_changed.notify_all(); });
		while (this->domain->maintenance_scopes.count(scope)) {
			if (stop.stop_requested()) {
				throw InterruptException("Tablet maintenance admission cancelled");
			}
			this->domain->pending_changed.wait_for(guard, std::chrono::milliseconds(25));
		}
		if (stop.stop_requested()) {
			throw InterruptException("Tablet maintenance admission cancelled");
		}
		Require(!this->domain->recovery, "Storage domain requires recovery");
		control.Resize(256);
		Require(this->domain->maintenance_scopes.emplace(scope, false).second, "Duplicate tablet maintenance scope");
	}
	~TabletMaintenanceGuard() {
		std::lock_guard<std::mutex> guard(domain->gate);
		domain->maintenance_scopes.erase(scope);
		domain->pending_changed.notify_all();
	}
	shared_ptr<DomainCore> domain;
	std::pair<TableId, TabletId> scope;
	Reservation control;
};

using RowGroupCoordinate = std::tuple<TableId, TabletId, RowGroupId>;

struct SnapshotCore {
	string PositionProof(TableId table, const RowLocation &location) const;
	mutable std::once_flag position_init;
	mutable std::array<char, POSITION_PROOF_BYTES> position_secret {};
	explicit SnapshotCore(shared_ptr<DomainCore> domain)
	    : domain(std::move(domain)), metadata(this->domain->manager, this->domain->options.max_metadata_bytes) {
		std::lock_guard<std::mutex> guard(this->domain->gate);
		Require(!this->domain->recovery, "Storage domain requires recovery");
		{
			std::lock_guard<std::mutex> pins_guard(this->domain->pins_gate);
			for (auto pin = this->domain->pins.begin(); pin != this->domain->pins.end();) {
				if (pin->second.expired()) {
					pin = this->domain->pins.erase(pin);
				} else {
					++pin;
				}
			}
		}
		snapshot = this->domain->db->GetSnapshot();
		Require(snapshot != nullptr, "Native Rocks snapshot is unavailable");
		try {
			descriptor =
			    DecodeSnapshot(this->domain->GetRequired(Reads(), Key(KeyDomain::CATALOG, this->domain->catalog)));
			// A lazy snapshot protects even Base objects it has not opened yet.
			std::lock_guard<std::mutex> pins_guard(this->domain->pins_gate);
			this->domain->snapshot_horizons.insert(descriptor.commit_version);
		} catch (...) {
			this->domain->db->ReleaseSnapshot(snapshot);
			snapshot = nullptr;
			throw;
		}
	}
	~SnapshotCore() {
		ReleaseBaseLayout();
		if (snapshot) {
			// Retain the horizon until RocksDB has released the snapshot, even during a concurrent publication.
			domain->db->ReleaseSnapshot(snapshot);
			std::lock_guard<std::mutex> guard(domain->pins_gate);
			domain->snapshot_horizons.erase(domain->snapshot_horizons.find(descriptor.commit_version));
		}
	}
	rocksdb::ReadOptions Reads() const {
		auto result = migration::ForegroundReadOptions();
		result.snapshot = snapshot;
		return result;
	}
	// Only an empty native iterator on this exact snapshot can supply this proof.
	void RememberEmptyDeltaGroup(const RowGroupCoordinate &key) const {
		std::lock_guard<std::mutex> guard(empty_delta_gate);
		empty_delta_groups[std::get<2>(key) % empty_delta_groups.size()] = key;
	}
	bool HasEmptyDeltaGroup(const RowGroupCoordinate &key) const {
		std::lock_guard<std::mutex> guard(empty_delta_gate);
		return empty_delta_groups[std::get<2>(key) % empty_delta_groups.size()] == key;
	}
	struct CachedBaseLayout {
		BaseFileRef reference;
		TabletId tablet;
		BaseReadScope scope;
		vector<BaseColumnSpec> projection;
		idx_t max_page_bytes, max_metadata_bytes, charge;
		std::shared_ptr<rocksdb::RateLimiter> limiter;
		std::shared_ptr<const BaseSegmentLayout> layout;
		std::optional<std::tuple<CommitVersion, uint32_t, uint32_t>> original_directory_order;
	};
	static_assert(sizeof(CachedBaseLayout) <= 512, "Base layout slot exceeds its fixed metadata charge");
	optional_ptr<CachedBaseLayout> FindLayout(const RowGroupCoordinate &key) const {
		auto it = base_layouts.find(key);
		return it == base_layouts.end() ? nullptr : &it->second;
	}
	void ReleaseBaseLayout(const RowGroupCoordinate &key) const {
		if (auto cached = FindLayout(key)) {
			D_ASSERT(cached->charge <= metadata.used);
			metadata.used -= cached->charge;
			base_layouts.erase(key);
		}
	}
	void ReleaseBaseLayout() const {
		while (!base_layouts.empty()) {
			ReleaseBaseLayout(base_layouts.begin()->first);
		}
	}
	std::shared_ptr<const BaseSegmentLayout> BaseLayout(TabletId tablet, const BaseFileRef &reference,
	                                                    const BaseReadScope &scope,
	                                                    const vector<BaseColumnSpec> &projection,
	                                                    const BaseFileOptions &options) const {
		std::lock_guard<std::recursive_mutex> guard(metadata_gate);
		const RowGroupCoordinate key {reference.table_id, tablet, scope.row_group_id};
		auto base_layout = FindLayout(key);
		bool same_projection = base_layout && projection.size() == base_layout->projection.size();
		for (idx_t column = 0; same_projection && column < projection.size(); ++column) {
			same_projection = projection[column].column_id == base_layout->projection[column].column_id &&
			                  projection[column].type == base_layout->projection[column].type;
		}
		if (same_projection && base_layout->tablet == tablet && base_layout->reference == reference &&
		    base_layout->scope.row_group_id == scope.row_group_id && base_layout->scope.first_row == scope.first_row &&
		    base_layout->scope.row_count == scope.row_count && base_layout->max_page_bytes == options.max_page_bytes &&
		    base_layout->max_metadata_bytes == options.max_metadata_bytes &&
		    base_layout->limiter == options.rate_limiter) {
			return base_layout->layout;
		}
		ReleaseBaseLayout(key);
		return {};
	}
	void RememberBaseLayout(TabletId tablet, const BaseFileRef &reference, const BaseReadScope &scope,
	                        const vector<BaseColumnSpec> &projection, const BaseFileOptions &options,
	                        std::shared_ptr<const BaseSegmentLayout> source, idx_t bytes) const {
		std::lock_guard<std::recursive_mutex> guard(metadata_gate);
		const RowGroupCoordinate key {reference.table_id, tablet, scope.row_group_id};
		ReleaseBaseLayout(key);
		// Reuse snapshot metadata capacity; cache admission must not reject a legal read.
		if (bytes > metadata.bytes || metadata.bytes - bytes < 512 ||
		    projection.size() > (metadata.bytes - bytes - 512) / 256) {
			return;
		}
		const auto fixed = bytes + 512 + projection.size() * 256;
		if (reference.relative_locator.size() > (metadata.bytes - fixed) / 2) {
			return;
		}
		const auto charge = fixed + reference.relative_locator.size() * 2;
		if (charge > metadata.bytes - metadata.used) {
			return;
		}
		metadata.Take(charge);
		try {
			base_layouts.emplace(key, CachedBaseLayout {reference, tablet, scope, projection, options.max_page_bytes,
			                                            options.max_metadata_bytes, charge, options.rate_limiter,
			                                            std::move(source), std::nullopt});
		} catch (...) {
			metadata.used -= charge;
			throw;
		}
	}
	bool MatchesBaseLayout(optional_ptr<CachedBaseLayout> base_layout, TabletId tablet, const BaseEntry &entry,
	                       const BaseSegmentLayout &layout) const {
		return base_layout && base_layout->layout.get() == &layout && base_layout->tablet == tablet &&
		       base_layout->reference == entry.reference &&
		       base_layout->scope.row_group_id == entry.scope.row_group_id &&
		       base_layout->scope.first_row == entry.scope.first_row &&
		       base_layout->scope.row_count == entry.scope.row_count && !entry.pending && !entry.prepared &&
		       entry.commit_version && entry.commit_version <= descriptor.commit_version;
	}
	bool MatchesOriginalDirectoryInput(const StorageTableInfo &table, TabletId tablet, const StorageRowGroupInfo &group,
	                                   optional_ptr<ScanReadMetrics> metrics) const {
		ScanReadTimer sample(metrics, &ScanReadMetrics::base_directory_proof_ns);
		if (metrics) {
			++metrics->base_directory_proof_checks;
		}
		const auto schema = tables.find(table.table_id);
		const auto original = row_groups.find({table.table_id, tablet, group.row_group_id});
		if (schema == tables.end() || original == row_groups.end()) {
			return false;
		}
		const auto &definition = schema->second.definition;
		if (schema->second.schema_version != table.schema_version ||
		    schema->second.write_version != table.write_version ||
		    definition.primary_key_column != table.definition.primary_key_column ||
		    definition.tablets != table.definition.tablets ||
		    definition.columns.size() != table.definition.columns.size()) {
			return false;
		}
		for (idx_t column = 0; column < definition.columns.size(); ++column) {
			const auto &left = definition.columns[column], &right = table.definition.columns[column];
			if (left.column_id != right.column_id || left.nullable != right.nullable ||
			    !left.type.EqualsIncludingCollation(right.type)) {
				return false;
			}
		}
		const auto &source = original->second;
		if (source.row_count != group.row_count || source.delta_rows_per_range != group.delta_rows_per_range ||
		    source.sealed != group.sealed || source.bytes != group.bytes ||
		    source.page_set_count != group.page_set_count || source.pages.size() != group.pages.size()) {
			return false;
		}
		// The common equal case compares the complete fixed-width directory in one pass.
		if constexpr (std::has_unique_object_representations_v<StoragePageEntry>) {
			if (!source.pages.empty() && std::memcmp(source.pages.data(), group.pages.data(),
			                                         source.pages.size() * sizeof(StoragePageEntry)) == 0) {
				if (metrics) {
					metrics->base_directory_proof_entries_compared += source.pages.size();
				}
				return true;
			}
		}
		for (idx_t page = 0; page < source.pages.size(); ++page) {
			if (metrics) {
				++metrics->base_directory_proof_entries_compared;
			}
			const auto &left = source.pages[page], &right = group.pages[page];
			if (left.column_id != right.column_id || left.page_ordinal != right.page_ordinal ||
			    left.first_row_ordinal != right.first_row_ordinal || left.row_count != right.row_count ||
			    left.page_bytes != right.page_bytes) {
				return false;
			}
		}
		return true;
	}
	bool HasOriginalDirectoryProof(TabletId tablet, const BaseEntry &entry, const BaseSegmentLayout &layout,
	                               const StorageTableInfo &table, const StorageRowGroupInfo &group,
	                               optional_ptr<ScanReadMetrics> metrics) const {
		std::lock_guard<std::recursive_mutex> guard(metadata_gate);
		auto base_layout = FindLayout({entry.Table(), tablet, entry.scope.row_group_id});
		return table.table_id == entry.Table() && group.row_group_id == entry.scope.row_group_id &&
		       MatchesBaseLayout(base_layout, tablet, entry, layout) && base_layout->original_directory_order &&
		       *base_layout->original_directory_order ==
		           std::make_tuple(entry.commit_version, entry.statement_ordinal, entry.piece_ordinal) &&
		       MatchesOriginalDirectoryInput(table, tablet, group, metrics);
	}
	void RememberOriginalDirectoryProof(TabletId tablet, const BaseEntry &entry, const BaseSegmentLayout &layout,
	                                    const StorageTableInfo &table, const StorageRowGroupInfo &group,
	                                    optional_ptr<ScanReadMetrics> metrics) const {
		std::lock_guard<std::recursive_mutex> guard(metadata_gate);
		auto base_layout = FindLayout({entry.Table(), tablet, entry.scope.row_group_id});
		if (table.table_id == entry.Table() && group.row_group_id == entry.scope.row_group_id &&
		    MatchesBaseLayout(base_layout, tablet, entry, layout) &&
		    MatchesOriginalDirectoryInput(table, tablet, group, metrics)) {
			base_layout->original_directory_order =
			    std::make_tuple(entry.commit_version, entry.statement_ordinal, entry.piece_ordinal);
		}
	}
	TabletMetadata Head(TableId table, TabletId tablet) const {
		rocksdb::PinnableSlice value;
		const auto status = domain->db->Get(Reads(), domain->db->DefaultColumnFamily(),
		                                    Key(KeyDomain::TABLET_METADATA, domain->catalog, table, tablet), &value);
		Require(!status.IsNotFound(), "Required tablet policy is missing");
		CheckRead(status);
		return DecodeTabletMetadata(value.ToStringView());
	}
	vector<TableId> Tables() const {
		Reservation scratch(domain->manager, domain->options.max_metadata_bytes);
		const auto bounds = CatalogDomainRange(KeyDomain::TABLE_METADATA, domain->catalog);
		rocksdb::Slice lower(bounds.lower), upper(bounds.upper);
		auto reads = Reads();
		reads.iterate_lower_bound = &lower;
		reads.iterate_upper_bound = &upper;
		std::unique_ptr<rocksdb::Iterator> iterator(domain->NewIterator(reads));
		vector<TableId> result;
		for (iterator->SeekToFirst(); iterator->Valid(); iterator->Next()) {
			// Account vector capacity growth and the returned ID copy conservatively.
			scratch.Take(sizeof(TableId) * 4);
			result.push_back(DecodeNamespace(iterator->key().ToStringView()).table_id);
		}
		CheckRead(iterator->status());
		return result;
	}
	void TakeMetadata(idx_t bytes) const {
		if (bytes <= metadata.bytes && bytes > metadata.bytes - metadata.used) {
			ReleaseBaseLayout();
		}
		while (bytes <= metadata.bytes && bytes > metadata.bytes - metadata.used && !row_group_charges.empty()) {
			ReleaseRowGroupCache(row_group_charges.begin()->first);
		}
		metadata.Take(bytes);
	}
	StorageTableInfo Table(TableId id) const {
		return TableReference(id);
	}
	const StorageTableInfo &TableReference(TableId id) const {
		std::lock_guard<std::recursive_mutex> guard(metadata_gate);
		auto found = tables.find(id);
		if (found != tables.end()) {
			return found->second;
		}
		const auto bytes = domain->GetRequired(Reads(), Key(KeyDomain::TABLE_METADATA, domain->catalog, id));
		// LogicalType and container ownership are larger than the compact disk record.
		const auto charged = TableMetadataCost(bytes, metadata.bytes);
		TakeMetadata(charged);
		try {
			auto table = domain->DecodeCatalogTable(bytes);
			Require(table.table_id == id && table.write_version <= descriptor.commit_version &&
			            table.schema_version <= descriptor.schema_version,
			        "Storage table is inconsistent with the snapshot");
			return tables.emplace(id, std::move(table)).first->second;
		} catch (...) {
			tables.erase(id);
			metadata.used -= charged;
			throw;
		}
	}
	StorageRowGroupInfo RowGroup(TableId table_id, TabletId tablet, RowGroupId row_group_id,
	                             optional_ptr<unique_ptr<FileHandle>> opened = nullptr) const {
		std::lock_guard<std::recursive_mutex> guard(metadata_gate);
		const auto table = Table(table_id);
		Require(std::find(table.definition.tablets.begin(), table.definition.tablets.end(), tablet) !=
		                table.definition.tablets.end() &&
		            row_group_id > 0 && row_group_id != UINT64_MAX,
		        "Storage row_group does not exist in this snapshot");
		const RowGroupCoordinate coordinate {table_id, tablet, row_group_id};
		auto found = row_groups.find(coordinate);
		if (found != row_groups.end()) {
			return found->second;
		}
		idx_t charged = 0;
		auto take = [&](idx_t bytes) {
			TakeMetadata(bytes);
			charged += bytes;
		};
		try {
			const auto bytes =
			    domain->GetRequired(Reads(), RowGroupKey(domain->catalog, table_id, tablet, row_group_id));
			take(Add(384, Add(bytes.size() * 2, (bytes.size() / 20) * sizeof(StoragePageEntry) * 6, metadata.bytes),
			         metadata.bytes));
			const auto row_group = DecodeRowGroup(bytes, row_group_id, Head(table_id, tablet).delta_page_rows);
			const auto valid = migration::codec::ValidateGroup(table.definition.columns.size(), row_group);
			Require(valid.ok(), valid.ok() ? "" : valid.error().message.c_str());
			Require(row_group.row_group_id == row_group_id, "Storage row_group key mismatch");
			const auto manifest = domain->Get(Reads(), ManifestKey(domain->catalog, table_id, tablet, row_group_id));
			vector<BaseEntry> entries;
			if (manifest) {
				Require(manifest->size() <= metadata.bytes / 9, "Storage manifest metadata exceeds budget");
				take(manifest->size() * 9);
				entries = DecodeManifest(*manifest);
				for (auto &entry : entries) {
					for (auto id : entry.columns) {
						Require(std::any_of(table.definition.columns.begin(), table.definition.columns.end(),
						                    [&](const StorageColumn &column) { return column.column_id == id; }),
						        "Base manifest contains an unknown column");
					}
					Require(entry.Catalog() == domain->catalog && entry.Table() == table_id &&
					            entry.Schema() <= table.schema_version &&
					            entry.scope.row_group_id == row_group.row_group_id &&
					            entry.scope.first_row <= row_group.row_count &&
					            entry.scope.row_count <= row_group.row_count - entry.scope.first_row &&
					            entry.commit_version <= descriptor.commit_version,
					        "Base manifest does not match row_group snapshot");
					if (entry.pending) {
						Require(entry.scope.row_count > 0, "Empty pending Base scope");
						continue;
					}
					auto file = domain->fs.OpenFile(domain->fs.JoinPath(domain->root, entry.reference.relative_locator),
					                                FileFlags::FILE_FLAGS_READ);
					Require(file->GetFileSize() == entry.reference.file_size,
					        "Committed Base file is missing or truncated");
					if (opened && entries.size() == 1) {
						*opened = std::move(file);
					}
					std::lock_guard<std::mutex> pins_guard(domain->pins_gate);
					auto &pin = domain->pins[entry.reference.object_id];
					entry.pin = pin.lock();
					if (!entry.pin) {
						entry.pin = make_shared_ptr<FilePin>();
						pin = entry.pin;
					}
				}
			}
			bases.emplace(coordinate, std::move(entries));
			row_groups.emplace(coordinate, row_group);
			row_group_charges.emplace(coordinate, charged);
			return row_group;
		} catch (...) {
			row_group_charges.erase(coordinate);
			row_groups.erase(coordinate);
			bases.erase(coordinate);
			metadata.used -= charged;
			throw;
		}
	}
	void ReleaseRowGroupCache(const RowGroupCoordinate &coordinate) const {
		std::lock_guard<std::recursive_mutex> guard(metadata_gate);
		ReleaseBaseLayout(coordinate);
		const auto found = row_group_charges.find(coordinate);
		if (found == row_group_charges.end()) {
			return;
		}
		const auto bytes = found->second;
		row_groups.erase(coordinate);
		bases.erase(coordinate);
		row_group_charges.erase(found);
		D_ASSERT(bytes <= metadata.used);
		metadata.used -= bytes;
	}
	struct CachedManifest {
		explicit CachedManifest(vector<BaseEntry> sources)
		    : entries(std::move(sources)), disjoint(OrderedDisjoint(entries)) {
		}
		static bool OrderedDisjoint(const vector<BaseEntry> &sources) {
			idx_t end = 0;
			for (const auto &entry : sources) {
				if (!entry.scope.row_count || entry.scope.first_row < end) {
					return false;
				}
				end = Add(entry.scope.first_row, entry.scope.row_count, UINT64_MAX - 1);
			}
			return true;
		}
		const vector<BaseEntry> entries;
		const bool disjoint;
	};
	vector<BaseEntry> Bases(const RowGroupCoordinate &coordinate, optional_ptr<Reservation> copy_budget = nullptr,
	                        std::optional<BaseReadScope> read_scope = std::nullopt,
	                        std::span<const BaseEntry> private_bases = {}) const {
		std::lock_guard<std::recursive_mutex> guard(metadata_gate);
		const auto table = std::get<0>(coordinate);
		if (row_groups.find(coordinate) == row_groups.end()) {
			// A table created by the caller's private transaction has no committed manifest.
			if (!domain->Get(Reads(),
			                 RowGroupKey(domain->catalog, table, std::get<1>(coordinate), std::get<2>(coordinate)))) {
				return {};
			}
			RowGroup(table, std::get<1>(coordinate), std::get<2>(coordinate));
		}
		const auto &manifest = bases.at(coordinate);
		const auto &entries = manifest.entries;
		if (copy_budget) {
			const auto bytes = BaseScratchBytes(entries, domain->options.max_transaction_bytes);
			copy_budget->Resize(MaxValue(copy_budget->bytes, bytes));
		}
		if (!read_scope) {
			return entries;
		}
		Require(read_scope->row_group_id == std::get<2>(coordinate), "Base read scope changed its row_group");
		const auto first = read_scope->first_row;
		const auto end = Add(first, read_scope->row_count, UINT64_MAX - 1);
		if (first == end) {
			return {};
		}
		// A disjoint manifest has no superseding sources outside the requested interval.
		if (private_bases.empty() && manifest.disjoint && entries.size() > 1) {
			const auto begin = std::partition_point(entries.begin(), entries.end(), [&](const BaseEntry &entry) {
				return entry.scope.first_row + entry.scope.row_count <= first;
			});
			auto past = begin;
			while (past != entries.end() && past->scope.first_row < end) {
				++past;
			}
			return vector<BaseEntry>(begin, past);
		}
		auto overlaps = [](const BaseEntry &entry, idx_t begin, idx_t past_last) {
			return entry.scope.first_row < past_last &&
			       begin < Add(entry.scope.first_row, entry.scope.row_count, UINT64_MAX - 1);
		};
		auto covered_first = first, covered_end = end;
		optional_ptr<const BaseEntry> match;
		idx_t matches = 0;
		// Whole-source directory checks need superseding entries beyond the requested rows.
		for (const auto sources : {std::span<const BaseEntry>(entries), private_bases}) {
			for (const auto &entry : sources) {
				if (overlaps(entry, first, end)) {
					match = &entry;
					++matches;
					covered_first = MinValue(covered_first, entry.scope.first_row);
					covered_end =
					    MaxValue(covered_end, Add(entry.scope.first_row, entry.scope.row_count, UINT64_MAX - 1));
				}
			}
		}
		// An unchanged interval makes the first pass exhaustive for a single committed source.
		if (private_bases.empty() && matches == 1 && covered_first == first && covered_end == end) {
			return vector<BaseEntry>(1, *match);
		}
		auto needed = [&](const BaseEntry &entry) {
			return overlaps(entry, covered_first, covered_end);
		};
		const auto count = idx_t(std::count_if(entries.begin(), entries.end(), needed));
		if (count == entries.size()) {
			return entries;
		}
		vector<BaseEntry> selected;
		selected.reserve(count);
		for (const auto &entry : entries) {
			if (needed(entry)) {
				selected.push_back(entry);
			}
		}
		return selected;
	}
	shared_ptr<DomainCore> domain;
	mutable Reservation metadata;
	const rocksdb::Snapshot *snapshot = nullptr;
	SnapshotDescriptor descriptor;
	mutable std::recursive_mutex metadata_gate;
	// Empty range probes need only the snapshot-local coordinates, independent of Base directory validation.
	mutable std::mutex empty_delta_gate;
	mutable std::array<RowGroupCoordinate, 4> empty_delta_groups {};
	mutable std::map<TableId, StorageTableInfo> tables;
	mutable std::map<RowGroupCoordinate, StorageRowGroupInfo> row_groups;
	mutable std::map<RowGroupCoordinate, CachedManifest> bases;
	mutable std::map<RowGroupCoordinate, idx_t> row_group_charges;
	mutable std::map<RowGroupCoordinate, CachedBaseLayout> base_layouts;
};

struct MetadataChanges {
	struct Compaction {
		StorageRowGroupInfo group;
		bool retired = false;
		bool base_only = false;
	};
	bool schema_changed = false;
	std::map<TableId, std::optional<StorageTableInfo>> tables;
	std::map<RowGroupCoordinate, StorageRowGroupInfo> row_groups;
	std::map<std::pair<TableId, TabletId>, TabletMetadata> tablet_heads;
	std::set<std::pair<TableId, TabletId>> tablet_publications;
	std::map<ObjectId, std::optional<string>> catalog;
	std::map<string, std::optional<ObjectId>> catalog_names;
	struct Delta {
		EncodedDeltaRecord record;
		uint32_t retained_committed_min = 0;
		bool may_retain_committed = false;
	};
	std::map<string, shared_ptr<const Delta>> deltas;
	std::map<string, shared_ptr<const string>> synopses;
	std::map<RowGroupCoordinate, vector<shared_ptr<const string>>> deleted;
	std::map<string, std::optional<migration::codec::RowLocation>> primary;
	std::set<string> statement_targets;
	std::map<RowGroupCoordinate, vector<BaseEntry>> bases;
	std::map<RowGroupCoordinate, Compaction> compactions;
	std::set<RowGroupCoordinate> base_replacements;
	bool Empty() const {
		return tables.empty() && row_groups.empty() && catalog.empty() && catalog_names.empty() && deltas.empty() &&
		       synopses.empty() && primary.empty() && bases.empty() && compactions.empty() && deleted.empty() &&
		       tablet_heads.empty() && tablet_publications.empty() && base_replacements.empty();
	}
	void Merge(MetadataChanges &other) {
		schema_changed = schema_changed || other.schema_changed;
		for (auto &entry : other.tables) {
			tables.insert_or_assign(entry.first, std::move(entry.second));
		}
		for (auto &entry : other.row_groups) {
			row_groups.insert_or_assign(entry.first, entry.second);
		}
		for (auto &entry : other.tablet_heads) {
			tablet_heads.insert_or_assign(entry.first, entry.second);
		}
		for (auto &entry : other.catalog) {
			catalog.insert_or_assign(entry.first, std::move(entry.second));
		}
		for (auto &entry : other.catalog_names) {
			catalog_names.insert_or_assign(entry.first, entry.second);
		}
		for (auto &entry : other.synopses) {
			synopses.insert_or_assign(entry.first, std::move(entry.second));
		}
		for (auto &entry : other.deltas) {
			deltas.insert_or_assign(entry.first, std::move(entry.second));
		}
		if (primary.empty()) {
			primary.swap(other.primary);
		} else {
			while (!other.primary.empty()) {
				auto result = primary.insert(other.primary.extract(other.primary.begin()));
				if (!result.inserted) {
					// The latest statement wins, including a private deletion.
					result.position->second = std::move(result.node.mapped());
				}
			}
		}
		for (auto &entry : other.deleted) {
			auto &target = deleted[entry.first];
			for (auto &operand : entry.second) {
				target.push_back(std::move(operand));
			}
		}
		for (const auto &coordinate : other.base_replacements) {
			bases.erase(coordinate);
		}
		for (auto &entry : other.bases) {
			auto &target = bases[entry.first];
			for (auto &base : entry.second) {
				target.push_back(std::move(base));
			}
		}
		for (auto &entry : other.compactions) {
			Require(compactions.emplace(entry.first, std::move(entry.second)).second,
			        "Duplicate compaction row_group in a transaction");
		}
		base_replacements.insert(other.base_replacements.begin(), other.base_replacements.end());
		other = {};
	}
};

inline TabletMetadata ReadTabletHead(const SnapshotCore &snapshot, const MetadataChanges *overlay, TableId table,
                                     TabletId tablet) {
	if (overlay) {
		const auto found = overlay->tablet_heads.find({table, tablet});
		if (found != overlay->tablet_heads.end()) {
			return found->second;
		}
	}
	return snapshot.Head(table, tablet);
}

struct TransactionCore {
	static constexpr idx_t BASE_CREATION_METADATA_BYTES = 2048;
	explicit TransactionCore(shared_ptr<DomainCore> domain,
	                         std::optional<std::pair<TableId, TabletId>> maintenance = {}, std::stop_token stop = {}) {
		if (maintenance) {
			maintenance_guard = make_uniq<TabletMaintenanceGuard>(domain, *maintenance, stop);
		}
		snapshot = make_shared_ptr<SnapshotCore>(std::move(domain));
	}
	void CheckActive() const {
		Require(!invalid && !closed && !prepared, "Storage transaction is invalid, closed or prepared");
	}
	void Invalidate() {
		invalid = true;
		maintenance_guard.reset();
	}
	bool IsDropped(TableId table) const {
		const auto entry = finished.tables.find(table);
		return entry != finished.tables.end() && !entry->second;
	}
	TabletMetadata Head(TableId table, TabletId tablet, bool include_pending = false) const {
		if (include_pending) {
			const auto found = pending.tablet_heads.find({table, tablet});
			if (found != pending.tablet_heads.end()) {
				return found->second;
			}
		}
		return ReadTabletHead(*snapshot, &finished, table, tablet);
	}
	void CheckStatement() const {
		CheckActive();
		Require(statement, "Storage write requires an active statement");
	}
	void CheckMutation() const {
		CheckStatement();
		Require(finished.compactions.empty() && pending.compactions.empty(),
		        "Maintenance cannot mix with another storage mutation");
	}
	uint64_t Id() {
		CheckActive();
		if (!id) {
			id = snapshot->domain->Allocate(true);
		}
		return id;
	}
	idx_t Budget() const {
		return compaction_options ? compaction_options->max_workspace_bytes
		                          : snapshot->domain->options.max_transaction_bytes;
	}
	idx_t PrivateBaseLimit() const {
		return compaction_options ? compaction_options->max_output_bytes
		                          : snapshot->domain->options.max_private_base_bytes;
	}
	void TrackBaseCreation(BaseFileOptions &options, TabletId tablet, BaseFileLevel level) {
		Charge(BASE_CREATION_METADATA_BYTES);
		options.register_creation = [&transaction = *this, tablet, level](const BaseFileRef &reference,
		                                                                  std::string_view header) {
			auto domain = transaction.snapshot->domain;
			Require(reference.catalog_id == domain->catalog, "Base creation catalog mismatch");
			UnpublishedBase record {reference, tablet, transaction.Id(), level, false, string(header)};
			const auto bytes = EncodeUnpublishedBase(record);
			Require(transaction.unpublished_bases.emplace(reference.object_id, record).second,
			        "Duplicate Base creation object");
			struct Owner {
				shared_ptr<DomainCore> domain;
				shared_ptr<FilePin> pin;
			};
			auto owner = std::make_shared<Owner>(Owner {domain, make_shared_ptr<FilePin>()});
			std::lock_guard<std::mutex> guard(domain->gate);
			Require(!domain->recovery, "Storage domain requires recovery");
			const auto policy = ResolveBaseStoragePolicy(
			    domain->BaseStorageDefaults(), transaction.Table(reference.table_id, true).definition.base_storage);
			if (!transaction.compaction_options &&
			    domain->BaseFileCreationMustWait(reference.table_id, tablet, policy.max_files)) {
				throw TransactionException("Storage Base file hard watermark prevents private Base output");
			}
			Require(!domain->Get({}, UnpublishedBaseKey(domain->catalog, reference.object_id)) &&
			            !domain->Get({}, TaggedKey(KeyDomain::CATALOG, domain->catalog, 'F', reference.object_id)),
			        "Base creation already has durable ownership");
			{
				std::lock_guard<std::mutex> pin_guard(domain->pins_gate);
				auto &pin = domain->pins[reference.object_id];
				Require(pin.expired(), "New Base object already has an active pin");
				pin = owner->pin;
			}
			rocksdb::WriteBatch registration;
			Check(registration.Put(UnpublishedBaseKey(domain->catalog, reference.object_id), bytes));
			domain->ChangeBaseFileCount(registration, reference.table_id, tablet, true);
			Check(domain->Write(registration));
			return std::static_pointer_cast<const void>(owner);
		};
	}
	void CheckBaseDiskSpace(idx_t output_bytes, idx_t batch_bytes) const {
		if (!compaction_options) {
			if (output_bytes) {
				snapshot->domain->EnsureDiskAccount();
				if (snapshot->domain->DiskWriteMustWait()) {
					throw TransactionException("Storage disk hard watermark prevents private Base output");
				}
			}
			return;
		}
		uint64_t available = 0;
		CheckRead(snapshot->domain->env->GetFreeSpace(snapshot->domain->root, &available));
		Require(batch_bytes <= available && output_bytes <= available - batch_bytes,
		        "Insufficient disk space for maintenance Base output and atomic publication");
	}
	idx_t PrivateBaseBytes() const {
		const auto limit = PrivateBaseLimit();
		idx_t bytes = private_base_bytes;
		for (const auto *changes : {&finished, &pending}) {
			for (const auto &entry : changes->bases) {
				if (changes == &finished && pending.base_replacements.count(entry.first)) {
					continue;
				}
				for (const auto &base : entry.second) {
					if (base.pending_data) {
						bytes = Add(bytes, base.pending_data->DataBytes(), limit);
					}
				}
			}
		}
		return bytes;
	}
	idx_t RetainedMemoryBytes() const {
		idx_t bytes = Add(snapshot->domain->native_resources->provisioned_bytes(),
		                  snapshot->domain->DiskRetainedBytes(), UINT64_MAX);
		bytes = Add(bytes, snapshot->metadata.bytes, UINT64_MAX);
		if (reservation) {
			bytes = Add(bytes, reservation->bytes, UINT64_MAX);
		}
		for (const auto &entry : finished.bases) {
			for (const auto &base : entry.second) {
				if (base.pending_data) {
					bytes = Add(bytes, base.pending_data->ReservedBytes(), UINT64_MAX);
				}
			}
		}
		for (const auto &entry : finished.deltas) {
			bytes = Add(bytes, entry.second->record.bytes.GetSize(), UINT64_MAX);
		}
		return bytes;
	}
	idx_t BatchLimit() const {
		return compaction_options ? compaction_options->max_write_batch_bytes
		                          : snapshot->domain->options.max_transaction_bytes;
	}
	void Charge(idx_t bytes) {
		Id();
		const auto limit = Budget();
		if (!reservation) {
			reservation = make_uniq<Reservation>(snapshot->domain->manager, compaction_options ? 0 : limit);
		}
		if (compaction_options) {
			reservation->Resize(Add(reservation->used, bytes, limit));
		}
		reservation->Take(bytes);
		logical_bytes = Add(logical_bytes, bytes, limit);
	}
	void TouchTablet(TableId table, TabletId tablet) {
		const auto coordinate = std::make_pair(table, tablet);
		if (!pending.tablet_heads.count(coordinate)) {
			Charge(256);
			pending.tablet_heads.emplace(coordinate, Head(table, tablet, true));
		}
		if (!pending.tablet_publications.count(coordinate)) {
			Charge(128);
			pending.tablet_publications.insert(coordinate);
		}
	}
	void ChargeData(idx_t bytes) {
		logical_bytes = Add(logical_bytes, bytes, Budget());
	}
	StorageTableInfo Table(TableId id, bool include_pending = false) const {
		if (include_pending) {
			auto found = pending.tables.find(id);
			if (found != pending.tables.end()) {
				Require(found->second.has_value(), "Storage table was dropped");
				return *found->second;
			}
		}
		auto found = finished.tables.find(id);
		if (found != finished.tables.end()) {
			Require(found->second.has_value(), "Storage table was dropped");
			return *found->second;
		}
		return snapshot->Table(id);
	}
	StorageRowGroupInfo RowGroup(TableId table, TabletId tablet, RowGroupId row_group,
	                             bool include_pending = false) const {
		Table(table, include_pending);
		const RowGroupCoordinate coordinate {table, tablet, row_group};
		for (const auto *changes : {&pending, &finished}) {
			const auto compact = changes->compactions.find(coordinate);
			if (compact != changes->compactions.end()) {
				Require(!compact->second.retired, "Storage rowgroup was retired");
				return compact->second.group;
			}
		}
		if (include_pending) {
			auto found = pending.row_groups.find(coordinate);
			if (found != pending.row_groups.end()) {
				return found->second;
			}
		}
		auto found = finished.row_groups.find(coordinate);
		return found != finished.row_groups.end() ? found->second : snapshot->RowGroup(table, tablet, row_group);
	}
	unique_ptr<TabletMaintenanceGuard> maintenance_guard;
	bool maintenance_contended = false;
	shared_ptr<SnapshotCore> snapshot;
	mutable std::recursive_mutex operation_gate;
	shared_ptr<Reservation> reservation;
	MetadataChanges pending;
	MetadataChanges finished;
	std::map<ObjectId, UnpublishedBase> unpublished_bases;
	std::optional<OperationRequest> operation_request;
	uint64_t id = 0;
	uint32_t next_statement = 0;
	uint32_t statement_ordinal = 0;
	uint32_t next_piece = 0;
	idx_t logical_bytes = 0;
	idx_t private_base_bytes = 0;
	std::map<std::pair<TableId, TabletId>, uint64_t> statement_base_bytes;
	StorageWriteMetrics write_metrics;
	std::optional<CompactionOptions> compaction_options;
	bool statement = false;
	bool invalid = false;
	bool closed = false;
	bool prepared = false;
};

std::optional<RowTarget> LookupPrimary(const SnapshotCore &snapshot, const MetadataChanges *finished,
                                       const MetadataChanges *pending, TableId table, TabletId tablet,
                                       std::string_view encoded_key);
void FinishInsertSources(TransactionCore &transaction);
void StageData(TransactionCore &transaction, TableId table, TabletId tablet, MutationKind kind, const DataChunk &input,
               std::span<const uint32_t> columns, std::span<const RowTarget> targets);
// Execution-local prepared sources for one immutable logical page and projection.
struct ReadDataCache {
	explicit ReadDataCache(std::shared_ptr<const void> owner, bool index_rows = true);
	~ReadDataCache();
	struct State;
	unique_ptr<State> state;
};

class SynopsisStream {
public:
	void Open(std::unique_ptr<rocksdb::Iterator> source);
	//! The returned bytes remain valid until this stream advances or closes.
	std::optional<std::string_view> Read(const string &key, optional_ptr<ScanReadMetrics> metrics);

private:
	std::unique_ptr<rocksdb::Iterator> iterator;
};

synopsis::ColumnSynopsis ReadSynopsisByKey(const SnapshotCore &snapshot, const MetadataChanges *overlay,
                                           const MetadataChanges *pending, const StorageColumn &column,
                                           const string &key, RowGroupId group, uint32_t ordinal, uint32_t page,
                                           uint32_t rows, optional_ptr<ScanReadMetrics> metrics,
                                           optional_ptr<uint64_t> input_bytes, bool fill_cache,
                                           optional_ptr<DataChunk> scratch, std::span<uint8_t> scratch_bytes,
                                           optional_ptr<SynopsisStream> pages);
synopsis::ColumnSynopsis ReadSynopsis(const SnapshotCore &snapshot, const MetadataChanges *overlay,
                                      const MetadataChanges *pending, const StorageColumn &column, TableId table,
                                      TabletId tablet, RowGroupId group, uint32_t ordinal, uint32_t page, uint32_t rows,
                                      optional_ptr<ScanReadMetrics> metrics = nullptr,
                                      optional_ptr<uint64_t> input_bytes = nullptr, bool fill_cache = true,
                                      optional_ptr<DataChunk> scratch = nullptr, std::span<uint8_t> scratch_bytes = {},
                                      optional_ptr<SynopsisStream> pages = nullptr);
void PrepareReadData(const SnapshotCore &snapshot, const MetadataChanges *overlay, const StorageTableInfo &table,
                     TabletId tablet, const StorageRowGroupInfo &row_group, idx_t first, idx_t count,
                     std::span<const uint32_t> columns, bool include_targets, ReadDataCache &cache,
                     const std::function<void(idx_t, idx_t)> &charge_delta, optional_ptr<ScanReadMetrics> scan_metrics,
                     const std::function<void()> &check);

void ReadData(const SnapshotCore &snapshot, const MetadataChanges *overlay, const StorageTableInfo &table,
              TabletId tablet, const StorageRowGroupInfo &row_group, idx_t first, idx_t count,
              std::span<const uint32_t> columns, bool include_targets, StorageReadBatch &output, Reservation &metadata,
              bool physical = false, std::optional<std::span<const uint32_t>> selection = std::nullopt,
              const std::function<void(idx_t, idx_t)> &charge_delta = {}, bool selection_visible = false,
              bool page_admitted = false, optional_ptr<ReadDataCache> cache = nullptr,
              optional_ptr<ScanReadMetrics> scan_metrics = nullptr, bool base_only = false, bool defer_targets = false,
              bool require_base_transfer = false, unique_ptr<FileHandle> opened = nullptr,
              optional_ptr<uint64_t> cursor_page_limit = nullptr,
              optional_ptr<const migration::DeleteBitmap> empty_bitmap = nullptr);
idx_t ReadMetadataBytesPerRow(const StorageOptions &options, const StorageTableDefinition &table,
                              std::span<const uint32_t> columns, bool include_targets);
idx_t ReadPageWorkspaceBound(const StorageTableInfo &table, const StorageRowGroupInfo &group, idx_t first,
                             std::span<const uint32_t> columns, bool include_targets, idx_t selected,
                             idx_t multiplicity, idx_t limit, bool sequential_base_pages = false,
                             optional_ptr<idx_t> transient_bytes = nullptr);
void LookupColumnsData(const SnapshotCore &snapshot, const MetadataChanges *overlay, const StorageTableInfo &table,
                       TabletId tablet, const Vector &keys, std::span<const uint32_t> projection,
                       const ReadRequestOptions &options, ColumnLookupResult &result, Reservation &retained);
CompactionStats StageCompactionData(TransactionCore &transaction, TableId table, TabletId tablet, RowGroupId row_group,
                                    const CompactionOptions &options);
CompactionStats StageCompactionData(TransactionCore &transaction, TableId table, TabletId tablet,
                                    std::span<const RowGroupId> row_groups, const CompactionOptions &options,
                                    optional_ptr<SparseDeleteWaits> waits = nullptr);
BaseFlushStats StageSelectedBaseFlushData(TransactionCore &transaction, TableId table, TabletId tablet,
                                          unique_ptr<PendingBaseCursor> cursor, const CompactionOptions &options,
                                          bool include_active, bool only_due);
BaseFlushStats StageBaseFlushData(TransactionCore &transaction, TableId table, TabletId tablet,
                                  std::span<const RowGroupId> row_groups, const CompactionOptions &options);

BaseFlushStats StageBaseRelocationData(TransactionCore &transaction, TableId table, TabletId tablet,
                                       std::span<const RowGroupId> row_groups, const CompactionOptions &options);

migration::DeleteBitmap ReadDeleted(const SnapshotCore &snapshot, const MetadataChanges *overlay, TableId table,
                                    TabletId tablet, const StorageRowGroupInfo &group, Reservation &retained,
                                    bool persisted = true, const MetadataChanges *pending = nullptr,
                                    const std::function<void(idx_t)> &charge_input = {});

NativeReclaimStats ReclaimNative(const shared_ptr<DomainCore> &owner, const NativeReclaimOptions &options);

} // namespace domain_detail
} // namespace rocks_storage
} // namespace duckdb
