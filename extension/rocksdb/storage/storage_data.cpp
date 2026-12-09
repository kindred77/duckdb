#include "storage_domain_internal.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"

#include <cstring>

namespace duckdb {
namespace rocks_storage {
namespace domain_detail {
namespace {

uint64_t OriginalPageBytes(const DataChunk &input, const TabletStoragePolicy &policy, vector<uint32_t> &sizes) {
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

idx_t ReadMetadataBytesPerRow(const StorageOptions &options, const StorageTableDefinition &table,
                              std::span<const uint32_t> columns, bool include_targets) {
	idx_t column_count = columns.size();
	if (include_targets && std::find(columns.begin(), columns.end(), table.primary_key_column) == columns.end()) {
		++column_count;
	}
	const idx_t overhead = (include_targets ? 256 : 128) + (options.delta_defer_overwrites ? 384 : 0);
	Require(column_count <= (options.max_metadata_bytes - MinValue(overhead, options.max_metadata_bytes)) / 96,
	        "Storage read projection exceeds metadata budget");
	return Add(overhead, column_count * 96, options.max_metadata_bytes);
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
template <class T>
vector<string> PrimaryKeys(const Vector &input, idx_t limit, optional_ptr<StorageWriteMetrics> metrics = nullptr) {
	PrimaryKeyBytes<T>(input, limit, limit);
	vector<string> result;
	result.reserve(input.size());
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
		result.push_back(std::move(encoded));
	}
	return result;
}
vector<string> PrimaryKeys(const Vector &input, idx_t limit, optional_ptr<StorageWriteMetrics> metrics = nullptr) {
	if (input.GetType() == LogicalType::BIGINT) {
		return PrimaryKeys<int64_t>(input, limit, metrics);
	}
	Require(input.GetType() == LogicalType::VARCHAR, "Unsupported storage primary key type");
	return PrimaryKeys<string_t>(input, limit, metrics);
}

using Order = std::tuple<uint64_t, uint32_t, uint32_t, uint32_t>;
struct Life {
	bool active = false;
	RowIncarnation incarnation {};
	Order order {};
};

// Iterator values expire on advancement. Retain encoded pages only for slots
// still waiting for their final overwrite; superseded owners release immediately.
class DeferredColumnValues {
	struct Page {
		Page(Allocator &allocator, const ColumnPageView &source, idx_t &live_bytes, idx_t id)
		    : encoded(allocator.Allocate(MaxValue<idx_t>(source.bytes.size(), 1))), view(source),
		      live_bytes(live_bytes), id(id) {
			memcpy(encoded.get(), source.bytes.data(), source.bytes.size());
			view.bytes = std::string_view(reinterpret_cast<const char *>(encoded.get()), source.bytes.size());
			live_bytes += encoded.GetSize();
		}
		~Page() {
			live_bytes -= encoded.GetSize();
		}
		AllocatedData encoded;
		ColumnPageView view;
		idx_t &live_bytes;
		idx_t id;
	};
	struct Slot {
		shared_ptr<Page> page;
		idx_t source = 0;
	};

public:
	DeferredColumnValues(Allocator &allocator, idx_t count, StorageReadMetrics &metrics)
	    : allocator(allocator), count(count), metrics(metrics) {
	}
	void Defer(const ColumnPageView &view, std::span<const ColumnScatterPosition> positions) {
		if (slots.empty()) {
			slots.resize(count);
		}
		for (const auto &position : positions) {
			slots[position.target].page.reset();
		}
		Require(next_id != UINT64_MAX, "Deferred column page ID exhausted");
		auto page = make_shared_ptr<Page>(allocator, view, live_bytes, next_id++);
		metrics.delta_deferred_peak_bytes = MaxValue<uint64_t>(metrics.delta_deferred_peak_bytes, live_bytes);
		for (const auto &position : positions) {
			slots[position.target].source = position.source;
			slots[position.target].page = page;
		}
	}
	template <class CALLBACK>
	void Finish(CALLBACK &&callback) {
		std::map<idx_t, vector<ColumnScatterPosition>> groups;
		for (idx_t index = 0; index < slots.size(); ++index) {
			if (slots[index].page) {
				groups[slots[index].page->id].push_back({slots[index].source, index});
			}
		}
		for (const auto &group : groups) {
			auto page = slots[group.second.front().target].page;
			callback(page->view, group.second);
			for (const auto &position : group.second) {
				slots[position.target].page.reset();
			}
		}
	}

private:
	Allocator &allocator;
	idx_t count;
	StorageReadMetrics &metrics;
	idx_t next_id = 0;
	idx_t live_bytes = 0;
	// Declared last so every Page releases before its live-byte counter dies.
	vector<Slot> slots;
};

template <class CALLBACK>
void VisitRange(const SnapshotCore &snapshot, const MetadataChanges *overlay, const StorageTableInfo &table,
                TabletId tablet, const StorageRowGroupInfo &row_group, uint32_t column, uint64_t range,
                KeyDomain domain, StorageReadMetrics &metrics, CALLBACK &&callback) {
	const KeyNamespace ns {domain, snapshot.domain->catalog, table.table_id, tablet};
	const auto bounds = DeltaRange(ns, row_group.row_group_id, column, range);
	rocksdb::Slice lower(bounds.lower), upper(bounds.upper);
	auto reads = snapshot.Reads();
	reads.iterate_lower_bound = &lower;
	reads.iterate_upper_bound = &upper;
	std::unique_ptr<rocksdb::Iterator> iterator(snapshot.domain->NewIterator(reads));
	++metrics.delta_ranges;
	auto consume = [&](const DeltaKey &key, std::string_view bytes, bool private_record) {
		const auto record = DecodeDeltaRecord(key, bytes, {row_group.delta_rows_per_range, row_group.row_count},
		                                      snapshot.domain->options.max_record_bytes);
		++metrics.delta_records;
		callback(key, record, private_record);
	};
	for (iterator->SeekToFirst(); iterator->Valid(); iterator->Next()) {
		const auto key = DecodeDeltaKey(iterator->key().ToStringView());
		Require(key.commit_version <= snapshot.descriptor.commit_version, "Delta exceeds snapshot commit version");
		consume(key, iterator->value().ToStringView(), false);
	}
	CheckRead(iterator->status());
	if (overlay) {
		for (auto found = overlay->deltas.lower_bound(bounds.lower);
		     found != overlay->deltas.end() && found->first < bounds.upper; ++found) {
			consume(found->second->key, found->second->record.View(), true);
		}
	}
}

Order RecordOrder(const DeltaKey &key, const DeltaPosition &position, bool private_record) {
	return {private_record ? UINT64_MAX - 1 : key.commit_version, key.statement_ordinal, key.piece_ordinal,
	        position.operation_ordinal};
}

} // namespace

std::optional<RowTarget> LookupPrimary(const SnapshotCore &snapshot, const MetadataChanges *finished,
                                       const MetadataChanges *pending, TableId table, TabletId tablet,
                                       std::string_view encoded_key) {
	const auto key =
	    EncodePrimaryIndexKey({KeyDomain::PRIMARY_KEY, snapshot.domain->catalog, table, tablet}, encoded_key);
	for (auto changes : {pending, finished}) {
		if (changes) {
			const auto found = changes->primary.find(key);
			if (found != changes->primary.end()) {
				return found->second;
			}
		}
	}
	auto bytes = snapshot.domain->Get(snapshot.Reads(), key);
	if (!bytes) {
		return std::nullopt;
	}
	auto result = DecodeRowTarget(*bytes);
	Require(result.identity.catalog_id == snapshot.domain->catalog && result.identity.table_id == table &&
	            result.identity.encoded_primary_key == encoded_key && result.location.tablet_id == tablet,
	        "Primary index namespace or identity mismatch");
	const auto group = snapshot.RowGroup(table, tablet, result.location.row_group_id);
	Reservation metadata(snapshot.domain->manager, snapshot.domain->options.max_metadata_bytes);
	auto deleted = ReadDeleted(snapshot, nullptr, table, tablet, group, metadata);
	Require(result.location.ordinal <= UINT32_MAX, "Primary ordinal exceeds original uint32 domain");
	const std::array<uint32_t, 1> probe {uint32_t(result.location.ordinal)};
	auto visible = deleted.ProbeVisible(probe);
	Require(visible.ok(), "Primary index points outside its rowgroup");
	if (!visible.value()[0]) {
		return std::nullopt;
	}
	return result;
}

void StageGroupData(TransactionCore &transaction, TableId table_id, TabletId tablet, RowGroupId group_id,
                    MutationKind kind, const DataChunk &input, std::span<const uint32_t> columns,
                    std::span<const RowTarget> targets, InsertStorage storage, const TabletStoragePolicy &policy,
                    std::span<const uint32_t> append_page_bytes = {}, uint64_t append_bytes = 0) {
	transaction.CheckStatement();
	auto &domain = *transaction.snapshot->domain;
	Require(storage == InsertStorage::DELTA || (storage == InsertStorage::BASE && kind == MutationKind::INSERT),
	        "Only INSERT can directly prepare Base storage");
	Require(kind == MutationKind::INSERT || kind == MutationKind::UPDATE || kind == MutationKind::DELETE,
	        "Invalid storage mutation kind");
	const auto table = transaction.Table(table_id, true);
	auto row_group = transaction.RowGroup(table_id, tablet, group_id, true);
	const auto count = kind == MutationKind::DELETE ? targets.size() : input.size();
	Require(count <= UINT32_MAX && columns.size() == input.ColumnCount(), "Invalid storage mutation batch shape");
	Require(kind != MutationKind::DELETE || (columns.empty() && input.ColumnCount() == 0),
	        "DELETE carries user values");
	Require(kind == MutationKind::INSERT ? targets.empty() : targets.size() == count, "Invalid mutation targets");
	Require(kind != MutationKind::INSERT || columns.size() == table.definition.columns.size(),
	        "INSERT requires all columns");
	std::set<uint32_t> unique_columns;
	idx_t primary_index = columns.size();
	for (idx_t index = 0; index < columns.size(); ++index) {
		const auto &column = Column(table, columns[index]);
		Require(unique_columns.insert(column.column_id).second && input.data[index].GetType() == column.type,
		        "Duplicate column or storage input type mismatch");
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
	if (count == 0) {
		return;
	}
	transaction.Charge(
	    Add(256, row_group.pages.size() * sizeof(StoragePageEntry) * 6, domain.options.max_transaction_bytes));
	Require(kind != MutationKind::INSERT || row_group.page_set_count < UINT32_MAX,
	        "Original group page-set capacity exceeded");
	Require(count <= UINT32_MAX - 1 - transaction.next_operation, "Storage statement operation space exhausted");
	const auto limit = domain.options.max_transaction_bytes;
	idx_t primary_bytes = 0;
	Require(domain.options.max_metadata_bytes >= ROW_TARGET_FIXED_BYTES, "Invalid primary target budget");
	const auto key_limit = domain.options.max_metadata_bytes - ROW_TARGET_FIXED_BYTES;
	if (primary_index < columns.size()) {
		primary_bytes = PrimaryKeyBytes(input.data[primary_index], domain.options.max_record_bytes, key_limit);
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
		keys = PrimaryKeys(input.data[primary_index], domain.options.max_record_bytes, transaction.write_metrics);
	}
	struct Group {
		vector<DeltaPosition> positions;
		vector<sel_t> selection;
	};
	std::map<uint64_t, Group> groups;
	vector<uint32_t> delete_positions;
	for (idx_t index = 0; index < count; ++index) {
		RowTarget target;
		if (kind == MutationKind::INSERT) {
			Require(primary_index < columns.size(), "INSERT omitted its primary key");
			for (auto key_tablet : table.definition.tablets) {
				Require(!LookupPrimary(*transaction.snapshot, &transaction.finished, &transaction.pending, table_id,
				                       key_tablet, keys[index]),
				        "Duplicate storage primary key");
			}
			target = {{domain.catalog, table_id, keys[index], {transaction.id, transaction.creation_ordinal}},
			          {tablet, group_id, row_group.row_count}};
			transaction.creation_ordinal = NextVersion(transaction.creation_ordinal);
			row_group.row_count = NextVersion(row_group.row_count);
		} else {
			target = targets[index];
			transaction.write_metrics.primary_target_copied_bytes += target.identity.encoded_primary_key.size();
			const auto current = LookupPrimary(*transaction.snapshot, &transaction.finished, &transaction.pending,
			                                   table_id, tablet, target.identity.encoded_primary_key);
			Require(current && current->identity == target.identity && current->location == target.location &&
			            target.location.row_group_id == group_id,
			        "Storage target identity or layout is stale");
			Require(transaction.pending.statement_targets.insert(EncodeRowIdentity(target.identity)).second,
			        "A storage statement targeted the same row more than once");
			if (primary_index < columns.size()) {
				Require(keys[index] == target.identity.encoded_primary_key,
				        "Primary key changes require delete and insert");
			}
		}
		const auto key = EncodePrimaryIndexKey({KeyDomain::PRIMARY_KEY, domain.catalog, table_id, tablet},
		                                       target.identity.encoded_primary_key);
		const auto encoded_target = EncodeRowTarget(target);
		Require(encoded_target.size() <= domain.options.max_metadata_bytes,
		        "Primary target exceeds the metadata read budget");
		transaction.pending.primary.insert_or_assign(
		    key, kind == MutationKind::DELETE ? std::nullopt : std::optional<RowTarget>(target));
		if (kind == MutationKind::DELETE) {
			Require(target.location.ordinal < UINT32_MAX, "Delete ordinal exceeds original uint32 domain");
			delete_positions.push_back(uint32_t(target.location.ordinal));
			continue;
		}
		auto &group = groups[target.location.ordinal / row_group.delta_rows_per_range];
		group.positions.push_back({uint32_t(target.location.ordinal % row_group.delta_rows_per_range),
		                           target.identity.incarnation, transaction.next_operation + uint32_t(index)});
		group.selection.push_back(sel_t(index));
	}
	const auto piece = transaction.next_piece;
	transaction.next_piece = NextOrdinal(transaction.next_piece);
	transaction.next_operation += uint32_t(count);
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
	if (storage == InsertStorage::BASE) {
		vector<BaseColumnSpec> specs {{0, LogicalType::VARCHAR}};
		vector<LogicalType> types {LogicalType::VARCHAR};
		for (const auto &column : table.definition.columns) {
			specs.push_back({column.column_id, column.type});
			types.push_back(column.type);
		}
		DataChunk base;
		base.Initialize(domain.manager.GetBufferAllocator(), types, count);
		{
			auto writer = FlatVector::Writer<string_t>(base.data[0], count);
			for (idx_t index = 0; index < count; ++index) {
				string identity;
				UInt(identity, transaction.id);
				UInt(identity, transaction.creation_ordinal - count + index);
				writer.WriteValue(string_t(identity));
			}
		}
		for (idx_t index = 0; index < table.definition.columns.size(); ++index) {
			const auto found = std::find(columns.begin(), columns.end(), table.definition.columns[index].column_id);
			Require(found != columns.end(), "Base INSERT omitted a required column");
			base.data[index + 1].Reference(input.data[found - columns.begin()]);
		}
		auto options = domain.BaseOptions();
		Require(transaction.private_base_bytes < domain.options.max_private_base_bytes,
		        "Private Base file budget exhausted");
		options.max_file_bytes =
		    MinValue(options.max_file_bytes, domain.options.max_private_base_bytes - transaction.private_base_bytes);
		const auto first = row_group.row_count - count;
		BaseSegmentWriter writer(
		    domain.fs, domain.manager, domain.root,
		    {domain.catalog, table_id, domain.Allocate(false), table.schema_version, group_id, first}, std::move(specs),
		    options);
		writer.Append(base);
		auto prepared = writer.Finish();
		transaction.private_base_bytes =
		    Add(transaction.private_base_bytes, prepared.Reference().file_size, domain.options.max_private_base_bytes);
		BaseEntry entry {prepared.Reference(), {group_id, count, first}, 0, transaction.statement_ordinal, piece};
		entry.prepared = make_shared_ptr<PreparedBaseFile>(std::move(prepared));
		transaction.Charge(table.definition.columns.size() * sizeof(uint32_t) * 2);
		for (const auto &column : table.definition.columns) {
			entry.columns.push_back(column.column_id);
		}
		std::sort(entry.columns.begin(), entry.columns.end());
		transaction.Charge(Add(EncodeBaseFileRef(entry.reference).size(), 512, domain.options.max_transaction_bytes));
		transaction.pending.bases[{table_id, tablet, group_id}].push_back(std::move(entry));
	}
	for (auto &entry : groups) {
		if (storage == InsertStorage::BASE) {
			break;
		}
		auto &group = entry.second;
		vector<idx_t> order;
		for (idx_t index = 0; index < group.positions.size(); ++index) {
			order.push_back(index);
		}
		std::sort(order.begin(), order.end(), [&](idx_t left, idx_t right) {
			return group.positions[left].offset < group.positions[right].offset;
		});
		vector<DeltaPosition> positions;
		SelectionVector selection(group.positions.size());
		for (idx_t index = 0; index < order.size(); ++index) {
			positions.push_back(group.positions[order[index]]);
			selection.set_index(index, group.selection[order[index]]);
		}
		auto emit = [&](uint32_t column, std::optional<ColumnPageView> page) {
			DeltaKey key {{KeyDomain::DELTA, domain.catalog, table_id, tablet},
			              row_group.row_group_id,
			              column,
			              entry.first,
			              1,
			              transaction.statement_ordinal,
			              piece};
			auto record =
			    EncodeDeltaRecord(key, kind, positions, page, {row_group.delta_rows_per_range, row_group.row_count},
			                      domain.manager.GetBufferAllocator(), domain.options.max_record_bytes);
			transaction.Charge(256);
			transaction.ChargeData(record.byte_count);
			auto value = make_uniq<MetadataChanges::Delta>();
			value->key = key;
			value->record = std::move(record);
			Require(transaction.pending.deltas.emplace(EncodeDeltaKey(key), std::move(value)).second,
			        "Duplicate statement Delta piece");
		};
		if (kind != MutationKind::UPDATE) {
			emit(0, std::nullopt);
		}
		for (idx_t column = 0; column < columns.size(); ++column) {
			auto selected = Vector::Ref(input.data[column]);
			selected.Slice(selection, positions.size());
			auto page = EncodeColumnPage(selected, 0, positions.size(), domain.manager.GetBufferAllocator(),
			                             domain.options.max_record_bytes);
			emit(columns[column], page.View());
		}
	}
	if (kind == MutationKind::INSERT) {
		Require(append_page_bytes.size() == input.ColumnCount(), "Missing original append page sizes");
		transaction.Charge(table.definition.columns.size() * sizeof(StoragePageEntry) * 6);
		for (idx_t column = 0; column < table.definition.columns.size(); ++column) {
			const auto found = std::find(columns.begin(), columns.end(), table.definition.columns[column].column_id);
			Require(found != columns.end(), "Append page directory omitted a required column");
			row_group.pages.push_back({uint32_t(column), row_group.page_set_count,
			                           uint32_t(row_group.row_count - count), uint32_t(count),
			                           append_page_bytes[found - columns.begin()]});
		}
		++row_group.page_set_count;
		row_group.bytes = Add(row_group.bytes, append_bytes, UINT64_MAX);
		const auto valid = migration::codec::ValidateGroup(table.definition.columns.size(), row_group);
		Require(valid.ok(), valid.ok() ? "" : valid.error().message.c_str());
		if (row_group.row_count >= policy.group_max_rows || row_group.bytes >= policy.group_max_bytes) {
			row_group.sealed = true;
		}
	}
	transaction.pending.row_groups.insert_or_assign({table_id, tablet, row_group.row_group_id}, row_group);
	transaction.pending.tables.insert_or_assign(table_id, table);
}

void StageData(TransactionCore &transaction, TableId table, TabletId tablet, MutationKind kind, const DataChunk &input,
               std::span<const uint32_t> columns, std::span<const RowTarget> targets, InsertStorage storage) {
	transaction.CheckStatement();
	auto &domain = *transaction.snapshot->domain;
	const auto definition = transaction.Table(table, true).definition;
	Require(std::find(definition.tablets.begin(), definition.tablets.end(), tablet) != definition.tablets.end(),
	        "Unknown storage tablet");
	const auto count = kind == MutationKind::DELETE ? targets.size() : input.size();
	Require(kind == MutationKind::INSERT ? targets.empty() : targets.size() == count, "Invalid mutation targets");
	const auto policy = transaction.Policy(table, tablet, true);
	uint64_t page_bytes = 0;
	vector<uint32_t> page_sizes;
	if (kind == MutationKind::INSERT && count) {
		// Original page admission precedes compression and any range/group partitioning.
		transaction.Charge(input.ColumnCount() * sizeof(uint32_t) * 4);
		page_bytes = OriginalPageBytes(input, policy, page_sizes);
	}
	if (!count) {
		StageGroupData(transaction, table, tablet, 1, kind, input, columns, targets, storage, policy);
		return;
	}
	idx_t offset = 0;
	while (offset < count) {
		RowGroupId id = kind == MutationKind::INSERT ? 1 : targets[offset].location.row_group_id;
		idx_t length = count - offset;
		if (kind == MutationKind::INSERT) {
			const auto bounds = NamespaceRange({KeyDomain::ROW_GROUP_INDEX, domain.catalog, table, tablet});
			rocksdb::Slice lower(bounds.lower), upper(bounds.upper);
			auto reads = transaction.snapshot->Reads();
			reads.iterate_lower_bound = &lower;
			reads.iterate_upper_bound = &upper;
			std::unique_ptr<rocksdb::Iterator> iterator(domain.NewIterator(reads));
			iterator->SeekToLast();
			if (iterator->Valid()) {
				const auto key = iterator->key().ToStringView();
				Require(key.size() == bounds.lower.size() + 8, "Invalid rowgroup key");
				id = ReadNumber(key.substr(bounds.lower.size()));
			}
			CheckRead(iterator->status());
			for (const auto *changes : {&transaction.finished, &transaction.pending}) {
				auto found = changes->row_groups.upper_bound({table, tablet, UINT64_MAX});
				if (found != changes->row_groups.begin()) {
					--found;
					if (std::get<0>(found->first) == table && std::get<1>(found->first) == tablet) {
						id = MaxValue(id, std::get<2>(found->first));
					}
				}
			}
			auto group = transaction.RowGroup(table, tablet, id, true);
			const bool exceeds_rows = count > policy.group_max_rows || group.row_count > policy.group_max_rows - count;
			const bool exceeds_bytes =
			    page_bytes > policy.group_max_bytes || group.bytes > policy.group_max_bytes - page_bytes;
			if (group.sealed || (group.row_count && (exceeds_rows || exceeds_bytes))) {
				group.sealed = true;
				transaction.pending.row_groups.insert_or_assign({table, tablet, id}, group);
				transaction.Charge(256);
				id = domain.Allocate(false);
				group = {id, 0, policy.delta_page_rows};
				transaction.pending.row_groups.emplace(RowGroupCoordinate {table, tablet, id}, group);
			}
			Require(count <= UINT32_MAX - group.row_count, "Original group row capacity exceeded");
		} else {
			length = 1;
			while (length < count - offset && targets[offset + length].location.row_group_id == id) {
				++length;
			}
		}
		DataChunk selected;
		selected.InitializeEmpty(input.GetTypes());
		if (kind != MutationKind::DELETE) {
			selected.Slice(input, offset, offset + length);
		}
		StageGroupData(transaction, table, tablet, id, kind, selected, columns,
		               kind == MutationKind::INSERT ? std::span<const RowTarget>() : targets.subspan(offset, length),
		               storage, policy, page_sizes, page_bytes);
		offset += length;
	}
}

void ReadData(const SnapshotCore &snapshot, const MetadataChanges *overlay, const StorageTableInfo &table,
              TabletId tablet, const StorageRowGroupInfo &row_group, idx_t first, idx_t count,
              std::span<const uint32_t> columns, bool include_targets, StorageReadBatch &output, Reservation &metadata,
              bool physical) {
	const auto &options = snapshot.domain->options;
	Require(!physical || !include_targets, "Physical maintenance reads cannot request SQL targets");
	Require(first <= row_group.row_count && count <= row_group.row_count - first && count <= options.base.max_read_rows,
	        "Storage read range exceeds its row_group or batch budget");
	vector<uint32_t> ids(columns.begin(), columns.end());
	std::set<uint32_t> unique(ids.begin(), ids.end());
	Require(unique.size() == ids.size(), "Storage projection must contain distinct columns");
	if (include_targets && unique.insert(table.definition.primary_key_column).second) {
		ids.push_back(table.definition.primary_key_column);
	}
	vector<LogicalType> types;
	for (auto column : ids) {
		types.push_back(Column(table, column).type);
	}
	auto bytes_per_row = ReadMetadataBytesPerRow(options, table.definition, columns, include_targets);
	Require(count <= metadata.bytes / bytes_per_row, "Storage read metadata exceeds budget");
	metadata.Take(count * bytes_per_row);
	DataChunk staging;
	staging.Initialize(snapshot.domain->manager.GetBufferAllocator(), types, MaxValue<idx_t>(count, 1));
	for (auto &column : staging.data) {
		FlatVector::SetSize(column, count);
		FlatVector::ValidityMutable(column).SetAllInvalid(count);
	}
	vector<Life> lives(count);
	vector<vector<Order>> value_orders(ids.size(), vector<Order>(count));
	vector<vector<RowIncarnation>> value_lives(ids.size(), vector<RowIncarnation>(count));
	StorageReadMetrics metrics;
	auto read_bases = [&](const vector<BaseEntry> &entries) {
		for (const auto &entry : entries) {
			const auto begin = MaxValue(first, entry.scope.first_row);
			const auto end = MinValue(first + count, entry.scope.first_row + entry.scope.row_count);
			if (begin >= end) {
				continue;
			}
			vector<BaseColumnSpec> projection {{0, LogicalType::VARCHAR}};
			vector<idx_t> projected_columns;
			for (idx_t column = 0; column < ids.size(); ++column) {
				if (std::binary_search(entry.columns.begin(), entry.columns.end(), ids[column])) {
					projection.push_back({ids[column], types[column]});
					projected_columns.push_back(column);
				}
			}
			BaseSegmentReader reader(snapshot.domain->fs, snapshot.domain->manager, snapshot.domain->root,
			                         entry.reference, entry.scope, std::move(projection),
			                         snapshot.domain->BaseOptions());
			DataChunk chunk;
			reader.ReadRange(begin, end - begin, chunk);
			++metrics.base_ranges;
			auto identities = chunk.data[0].Values<string_t>();
			vector<vector<ColumnScatterPosition>> positions(projected_columns.size());
			const Order order = entry.covered_input_version
			                        ? Order {entry.covered_input_version, UINT32_MAX, UINT32_MAX, UINT32_MAX}
			                        : Order {entry.commit_version ? entry.commit_version : UINT64_MAX - 1,
			                                 entry.statement_ordinal, entry.piece_ordinal, 0};
			for (idx_t index = 0; index < chunk.size(); ++index) {
				const auto identity = identities[index];
				const auto slot = begin + index - first;
				if (!identity.IsValid()) {
					Require(entry.covered_input_version > 0, "Base lifecycle cannot be NULL");
					if (order > lives[slot].order) {
						lives[slot] = {false, {}, order};
					}
					continue;
				}
				const auto bytes = identity.GetValue();
				Reader input(std::string_view(bytes.GetData(), bytes.GetSize()));
				RowIncarnation incarnation {input.Get(8), input.Get(8)};
				input.End();
				Require(incarnation.creation_transaction > 0 && incarnation.creation_transaction != UINT64_MAX &&
				            incarnation.creation_ordinal != UINT64_MAX,
				        "Invalid Base lifecycle");
				if (order > lives[slot].order) {
					lives[slot] = {true, incarnation, order};
				}
				for (idx_t projected = 0; projected < projected_columns.size(); ++projected) {
					const auto column = projected_columns[projected];
					if (order > value_orders[column][slot]) {
						positions[projected].push_back({index, slot});
						value_orders[column][slot] = order;
						value_lives[column][slot] = incarnation;
					}
				}
			}
			for (idx_t projected = 0; projected < projected_columns.size(); ++projected) {
				ScatterStorageColumn(chunk.data[projected + 1], positions[projected],
				                     staging.data[projected_columns[projected]]);
			}
		}
	};
	const RowGroupCoordinate coordinate {table.table_id, tablet, row_group.row_group_id};
	auto deleted = ReadDeleted(snapshot, overlay, table.table_id, tablet, row_group, metadata);
	read_bases(snapshot.Bases(coordinate));
	if (overlay) {
		auto bases = overlay->bases.find(coordinate);
		if (bases != overlay->bases.end()) {
			read_bases(bases->second);
		}
	}
	for (idx_t range = first / row_group.delta_rows_per_range;
	     count && range <= (first + count - 1) / row_group.delta_rows_per_range; ++range) {
		{
			VisitRange(snapshot, overlay, table, tablet, row_group, 0, range, KeyDomain::DELTA, metrics,
			           [&](const DeltaKey &key, const DeltaRecordView &record, bool private_record) {
				           for (idx_t index = 0; index < record.Count(); ++index) {
					           const auto position = record.Position(index);
					           const auto ordinal = range * row_group.delta_rows_per_range + position.offset;
					           if (ordinal < first || ordinal - first >= count) {
						           continue;
					           }
					           auto &life = lives[ordinal - first];
					           const auto order = RecordOrder(key, position, private_record);
					           if (order > life.order) {
						           life = {true, position.incarnation, order};
					           }
				           }
			           });
		}
		for (idx_t column = 0; column < ids.size(); ++column) {
			auto &orders = value_orders[column];
			DeferredColumnValues deferred(snapshot.domain->manager.GetBufferAllocator(), count, metrics);
			auto scatter = [&](const ColumnPageView &page, std::span<const ColumnScatterPosition> positions) {
				Vector decoded(types[column]);
				DecodeColumnPage(page, snapshot.domain->manager.GetBufferAllocator(), decoded,
				                 options.max_record_bytes);
				Require(decoded.GetType() == types[column], "Delta column type does not match schema");
				ScatterStorageColumn(decoded, positions, staging.data[column]);
				++metrics.delta_decoded_pages;
				metrics.delta_decoded_bytes += page.decoded_length;
				metrics.delta_scattered_values += positions.size();
			};
			VisitRange(snapshot, overlay, table, tablet, row_group, ids[column], range, KeyDomain::DELTA, metrics,
			           [&](const DeltaKey &key, const DeltaRecordView &record, bool private_record) {
				           vector<ColumnScatterPosition> positions;
				           vector<ColumnScatterPosition> overwrites;
				           for (idx_t index = 0; index < record.Count(); ++index) {
					           const auto position = record.Position(index);
					           const auto ordinal = range * row_group.delta_rows_per_range + position.offset;
					           if (ordinal < first || ordinal - first >= count) {
						           continue;
					           }
					           const auto slot = ordinal - first;
					           const auto order = RecordOrder(key, position, private_record);
					           if (lives[slot].active && lives[slot].incarnation == position.incarnation &&
					               order >= orders[slot]) {
						           if (options.delta_defer_overwrites && orders[slot] != Order {}) {
							           overwrites.push_back({index, slot});
						           } else {
							           positions.push_back({index, slot});
						           }
						           orders[slot] = order;
						           value_lives[column][slot] = position.incarnation;
					           }
				           }
				           if (!positions.empty()) {
					           Require(record.Values().has_value(), "User Delta column has no values");
					           scatter(*record.Values(), positions);
				           }
				           if (!overwrites.empty()) {
					           Require(record.Values().has_value(), "User Delta column has no values");
					           deferred.Defer(*record.Values(), overwrites);
				           }
			           });
			deferred.Finish(scatter);
		}
	}
	auto visible = deleted.SelectVisible(uint32_t(first), uint32_t(count));
	Require(visible.ok(), "Invalid bitmap visibility range");
	idx_t next_visible = 0;
	for (idx_t index = 0; index < count; ++index) {
		if (next_visible < visible.value().size() && visible.value()[next_visible] == index) {
			++next_visible;
		} else {
			lives[index].active = false;
		}
	}
	SelectionVector active(count);
	idx_t selected = 0;
	for (idx_t index = 0; index < count; ++index) {
		if (lives[index].active) {
			for (idx_t column = 0; column < ids.size(); ++column) {
				Require(value_lives[column][index] == lives[index].incarnation,
				        "A visible storage row has no value for a projected column");
			}
		}
		if (physical || lives[index].active) {
			active.set_index(selected++, index);
		}
	}
	if (include_targets) {
		const auto pk_index = std::find(ids.begin(), ids.end(), table.definition.primary_key_column) - ids.begin();
		auto primary = Vector::Ref(staging.data[pk_index]);
		primary.Slice(active, selected);
		// Determine a safe physical prefix before allocating any encoded keys.
		// The caller may retry that prefix against the same immutable snapshot.
		if (primary.GetType() == LogicalType::BIGINT) {
			CheckTargetCapacity<int64_t>(primary, active, count, bytes_per_row, metadata.bytes);
		} else {
			CheckTargetCapacity<string_t>(primary, active, count, bytes_per_row, metadata.bytes);
		}
		auto keys = PrimaryKeys(primary, metadata.bytes - metadata.used);
		for (const auto &key : keys) {
			metadata.Take(Add(key.size(), sizeof(string), metadata.bytes));
		}
		for (idx_t index = 0; index < selected; ++index) {
			const auto slot = active.get_index(index);
			output.targets.push_back(
			    {{snapshot.domain->catalog, table.table_id, std::move(keys[index]), lives[slot].incarnation},
			     {tablet, row_group.row_group_id, first + slot}});
		}
	}
	types.resize(columns.size());
	if (physical) {
		types.insert(types.begin(), LogicalType::VARCHAR);
	}
	output.data.Initialize(snapshot.domain->manager.GetBufferAllocator(), types, MaxValue<idx_t>(selected, 1));
	if (physical) {
		auto writer = FlatVector::Writer<string_t>(output.data.data[0], count);
		for (const auto &life : lives) {
			if (!life.active) {
				writer.WriteNull();
				continue;
			}
			string identity;
			UInt(identity, life.incarnation.creation_transaction);
			UInt(identity, life.incarnation.creation_ordinal);
			writer.WriteValue(string_t(identity));
		}
	}
	for (idx_t column = 0; column < columns.size(); ++column) {
		auto &destination = output.data.data[column + (physical ? 1 : 0)];
		VectorOperations::Copy(staging.data[column], destination, active, selected, 0, 0);
		FlatVector::SetSize(destination, selected);
	}
	output.data.SetChildCardinality(selected);
	output.metrics = metrics;
}

void StageCompactionData(TransactionCore &transaction, TableId table_id, TabletId tablet, RowGroupId row_group_id,
                         idx_t first, idx_t count, std::span<const uint32_t> columns) {
	transaction.CheckStatement();
	auto &snapshot = *transaction.snapshot;
	auto &domain = *snapshot.domain;
	auto pure = [](const MetadataChanges &changes) {
		return changes.tables.empty() && changes.row_groups.empty() && changes.catalog.empty() &&
		       changes.catalog_names.empty() && changes.deltas.empty() && changes.primary.empty() &&
		       changes.deleted.empty() && changes.tablet_policies.empty();
	};
	Require(pure(transaction.finished) && pure(transaction.pending), "Compaction cannot mix with user writes");
	const auto table = snapshot.Table(table_id);
	const auto row_group = snapshot.RowGroup(table_id, tablet, row_group_id);
	Require(first < row_group.row_count && count > 0 && count <= row_group.row_count - first &&
	            first % row_group.delta_rows_per_range == 0 &&
	            (first + count == row_group.row_count || count % row_group.delta_rows_per_range == 0),
	        "Compaction must cover complete Delta row ranges");
	Require(snapshot.descriptor.commit_version > 0, "Compaction requires a committed input version");
	const RowGroupCoordinate coordinate {table_id, tablet, row_group_id};
	Require(!transaction.finished.compactions.count(coordinate) && !transaction.pending.compactions.count(coordinate),
	        "A transaction can prepare a row_group compaction once");
	Require(columns.size() <= domain.options.max_transaction_bytes / 128, "Compaction projection exceeds budget");
	transaction.Charge(Add(1024, columns.size() * 128, domain.options.max_transaction_bytes));
	vector<uint32_t> ids(columns.begin(), columns.end());
	std::sort(ids.begin(), ids.end());
	Require(std::adjacent_find(ids.begin(), ids.end()) == ids.end(), "Duplicate compaction column");
	vector<BaseColumnSpec> specs {{0, LogicalType::VARCHAR}};
	for (auto id : ids) {
		specs.push_back({id, Column(table, id).type});
	}
	MetadataChanges::Compaction intent;
	const auto last_range = (first + count - 1) / row_group.delta_rows_per_range;
	auto collect = [&](uint32_t column, KeyDomain key_domain) {
		for (idx_t range = first / row_group.delta_rows_per_range; range <= last_range; ++range) {
			const auto bounds = DeltaRange({key_domain, domain.catalog, table_id, tablet}, row_group_id, column, range);
			rocksdb::Slice lower(bounds.lower), upper(bounds.upper);
			auto reads = snapshot.Reads();
			reads.iterate_lower_bound = &lower;
			reads.iterate_upper_bound = &upper;
			std::unique_ptr<rocksdb::Iterator> iterator(domain.NewIterator(reads));
			for (iterator->SeekToFirst(); iterator->Valid(); iterator->Next()) {
				const auto key = DecodeDeltaKey(iterator->key().ToStringView());
				Require(key.commit_version <= snapshot.descriptor.commit_version,
				        "Compaction Delta exceeds the input snapshot");
				transaction.Charge(256 + iterator->key().size() * 2);
				intent.absorbed.push_back(iterator->key().ToString());
			}
			CheckRead(iterator->status());
		}
	};
	collect(0, KeyDomain::DELTA);
	for (auto id : ids) {
		collect(id, KeyDomain::DELTA);
	}
	auto options = domain.BaseOptions();
	Require(transaction.private_base_bytes < domain.options.max_private_base_bytes, "Private Base budget exhausted");
	options.max_file_bytes =
	    MinValue(options.max_file_bytes, domain.options.max_private_base_bytes - transaction.private_base_bytes);
	BaseSegmentWriter writer(
	    domain.fs, domain.manager, domain.root,
	    {domain.catalog, table_id, domain.Allocate(false), table.schema_version, row_group_id, first}, std::move(specs),
	    options);
	const auto capacity = StorageReadRowCapacity(domain.options, table.definition, ids, false);
	Require(capacity > 0, "Maintenance read cannot fit its metadata budget");
	for (idx_t offset = 0; offset < count;) {
		const auto batch_rows = MinValue(capacity, count - offset);
		Reservation metadata(domain.manager, domain.options.max_metadata_bytes);
		StorageReadBatch batch;
		ReadData(snapshot, nullptr, table, tablet, row_group, first + offset, batch_rows, ids, false, batch, metadata,
		         true);
		writer.Append(batch.data);
		offset += batch_rows;
	}
	auto prepared = writer.Finish();
	transaction.private_base_bytes =
	    Add(transaction.private_base_bytes, prepared.Reference().file_size, domain.options.max_private_base_bytes);
	const auto piece = transaction.next_piece;
	transaction.next_piece = NextOrdinal(transaction.next_piece);
	BaseEntry entry {prepared.Reference(), {row_group_id, count, first}, 0, transaction.statement_ordinal, piece};
	entry.columns = std::move(ids);
	entry.covered_input_version = snapshot.descriptor.commit_version;
	entry.prepared = make_shared_ptr<PreparedBaseFile>(std::move(prepared));
	transaction.pending.bases[coordinate].push_back(std::move(entry));
	transaction.pending.compactions.emplace(coordinate, std::move(intent));
}

} // namespace domain_detail

idx_t StorageReadRowCapacity(const StorageOptions &options, const StorageTableDefinition &table,
                             std::span<const uint32_t> columns, bool include_targets) {
	auto bytes_per_row = domain_detail::ReadMetadataBytesPerRow(options, table, columns, include_targets);
	if (include_targets) {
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
