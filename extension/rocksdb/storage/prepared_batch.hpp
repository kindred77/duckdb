#pragma once

#include "storage_domain_internal.hpp"
#include "manifest_retirement.hpp"

namespace duckdb {
namespace rocks_storage {
namespace domain_detail {

enum class PublicationField : uint8_t { COMMIT, SCHEMA, MANIFEST, COMMIT_MILLIS, PENDING_BYTES, PENDING_TABLE_BYTES };

// Native Iterate locates fields in the native encoding; only our fixed-width
// application fields change. Tags, sequence header and native framing stay intact.
class PreparedWriteBatch final : public rocksdb::WriteBatch {
public:
	struct PendingGrowth {
		TableId table;
		TabletId tablet;
		uint64_t bytes;
	};
	PreparedWriteBatch(Reservation &buffer, Reservation &metadata, idx_t stamp_count, idx_t limit,
	                   idx_t payload_limit = 0, idx_t pending_scope_count = 0)
	    : rocksdb::WriteBatch(0, Add(limit, payload_limit, UINT64_MAX)), buffer(buffer), metadata(metadata),
	      metadata_limit(limit), payload_limit(payload_limit) {
		Require(GetDataSize() <= metadata_limit, "Prepared batch header exceeds metadata budget");
		buffer.Resize(rep_.capacity() + 1);
		Require(metadata.used <= metadata.bytes && stamp_count <= (metadata.bytes - metadata.used) / sizeof(Stamp),
		        "Prepared stamps exceed reservation");
		const auto spare = metadata.bytes - metadata.used - stamp_count * sizeof(Stamp);
		Require(pending_scope_count <= spare / sizeof(PendingGrowth), "Pending admission scopes exceed reservation");
		stamps.reserve(stamp_count);
		Require(stamps.capacity() <= metadata.bytes / sizeof(Stamp), "Prepared stamp capacity exceeds reservation");
		pending_growths.reserve(pending_scope_count);
		Require(pending_growths.capacity() == pending_scope_count, "Unexpected pending admission capacity");
		metadata.Take(pending_growths.capacity() * sizeof(PendingGrowth));
	}
	void PutRecord(const string &key, std::string_view value) {
		ReserveRecord(key.size(), value.size());
		Check(Put(key, rocksdb::Slice(value.data(), value.size())));
	}
	void TryReservePrimaryKeys(idx_t count, idx_t pending = 0) {
		Require(!frozen, "Cannot append to a prepared batch");
		// Estimate only the namespace, encoded location and framing. Key suffixes vary.
		constexpr idx_t per_key = STORAGE_NAMESPACE_BYTES + 8 + 16;
		const auto limit = Add(metadata_limit, payload_bytes, UINT64_MAX);
		if (count && count <= (limit - GetDataSize()) / per_key) {
			const auto keys = GetDataSize() + count * per_key;
			if (pending <= payload_limit - payload_bytes && pending <= UINT64_MAX - keys) {
				TryReserveRecords(keys + pending);
			}
		}
	}
	void PutDeltas(const MetadataChanges &changes) {
		Require(!frozen, "Cannot append to a prepared batch");
		if (!changes.deltas.empty()) {
			TryReserveDeltas(changes);
		}
		const auto before = GetDataSize();
		for (const auto &entry : changes.deltas) {
			const auto start = GetDataSize();
			PutRecord(entry.first, entry.second->record.View());
			if (entry.second->may_retain_committed) {
				possible_history_put_bytes += GetDataSize() - start;
			}
			retained_committed_delta_cells_min += entry.second->retained_committed_min;
		}
		delta_put_count += changes.deltas.size();
		delta_put_bytes += GetDataSize() - before;
	}
	void PutPayloadRecord(const string &key, std::string_view value) {
		ReserveRecord(key.size(), value.size(), true);
		const auto before = GetDataSize();
		Check(Put(key, rocksdb::Slice(value.data(), value.size())));
		payload_bytes = Add(payload_bytes, GetDataSize() - before, payload_limit);
	}
	void DeleteRecord(const string &key) {
		ReserveRecord(key.size(), 0);
		Check(Delete(key));
	}
	void MergeRecord(const string &key, std::string_view value) {
		ReserveRecord(key.size(), value.size());
		Check(Merge(key, rocksdb::Slice(value.data(), value.size())));
	}
	void DeleteRangeRecords(const KeyRange &range) {
		ReserveRecord(range.lower.size(), range.upper.size());
		Check(DeleteRange(range.lower, range.upper));
	}
	void AddStamp(bool key, idx_t relative_offset, PublicationField field) {
		Require(!frozen && Count() > 0 && stamps.size() < stamps.capacity(), "Invalid prepared stamp count");
		stamps.push_back({Count() - 1, key, relative_offset, field});
	}
	void Freeze() {
		Require(!frozen && GetProtectionBytesPerKey() == 0,
		        "Prepared batch must use canonical unprotected native records");
		class Collector final : public rocksdb::WriteBatch::Handler {
		public:
			explicit Collector(PreparedWriteBatch &batch) : batch(batch) {
			}
			rocksdb::Status PutCF(uint32_t cf, const rocksdb::Slice &key, const rocksdb::Slice &value) override {
				return Visit(cf, key, value);
			}
			rocksdb::Status DeleteCF(uint32_t cf, const rocksdb::Slice &key) override {
				return Visit(cf, key, {});
			}
			rocksdb::Status MergeCF(uint32_t cf, const rocksdb::Slice &key, const rocksdb::Slice &value) override {
				return Visit(cf, key, value);
			}
			rocksdb::Status DeleteRangeCF(uint32_t cf, const rocksdb::Slice &begin,
			                              const rocksdb::Slice &end) override {
				return Visit(cf, begin, end);
			}
			rocksdb::Status Visit(uint32_t cf, const rocksdb::Slice &key, const rocksdb::Slice &value) {
				Require(cf == 0, "Prepared storage batch has an unexpected column family");
				while (next_stamp < batch.stamps.size() && batch.stamps[next_stamp].record == record) {
					auto &stamp = batch.stamps[next_stamp++];
					const auto &part = stamp.key ? key : value;
					Require(stamp.offset <= part.size() && 8 <= part.size() - stamp.offset,
					        "Publication stamp is out of bounds");
					const auto start = uintptr_t(part.data());
					const auto base = uintptr_t(batch.rep_.data());
					Require(start >= base && start - base <= batch.rep_.size() &&
					            part.size() <= batch.rep_.size() - (start - base),
					        "Native batch slice is not owned");
					stamp.offset += start - base;
				}
				++record;
				return rocksdb::Status::OK();
			}
			PreparedWriteBatch &batch;
			idx_t record = 0;
			idx_t next_stamp = 0;
		};
		Collector collector(*this);
		Check(Iterate(&collector));
		Require(collector.record == Count() && collector.next_stamp == stamps.size(),
		        "Incomplete prepared publication stamps");
		frozen = true;
	}
	void PublishVersions(const SnapshotDescriptor &descriptor, uint64_t commit_ms = 0,
	                     std::optional<uint64_t> pending_bytes = std::nullopt,
	                     std::optional<uint64_t> pending_table_bytes = std::nullopt) {
		Require(frozen, "Storage batch was not prepared");
		for (const auto &stamp : stamps) {
			uint64_t value;
			switch (stamp.field) {
			case PublicationField::COMMIT:
				value = descriptor.commit_version;
				break;
			case PublicationField::SCHEMA:
				value = descriptor.schema_version;
				break;
			case PublicationField::MANIFEST:
				value = descriptor.manifest_version;
				break;
			case PublicationField::PENDING_BYTES:
				Require(pending_bytes && *pending_bytes <= uint64_t(INT64_MAX),
				        "Missing or invalid pending byte publication total");
				value = *pending_bytes;
				break;
			case PublicationField::PENDING_TABLE_BYTES:
				Require(pending_table_bytes && *pending_table_bytes <= uint64_t(INT64_MAX),
				        "Missing or invalid pending table publication total");
				value = *pending_table_bytes;
				break;
			case PublicationField::COMMIT_MILLIS:
				Require(commit_ms > 0 && commit_ms <= uint64_t(INT64_MAX), "Invalid storage publication time");
				value = commit_ms;
				break;
			default:
				throw InternalException("Unknown publication field");
			}
			detail::StoreStorageUInt<detail::StorageByteOrder::BIG>(
			    reinterpret_cast<data_ptr_t>(rep_.data() + stamp.offset), value, 8);
		}
	}
	void AddPendingGrowth(TableId table, TabletId tablet, uint64_t before, uint64_t after) {
		Require(!frozen, "Cannot change frozen pending admission");
		if (tablet && after > before) {
			Require(pending_growths.size() < pending_growths.capacity(), "Pending admission scope count exceeded");
			pending_growths.push_back({table, tablet, after - before});
		}
	}
	std::span<const PendingGrowth> PendingGrowths() const {
		return pending_growths;
	}
	void SetPendingBytesChange(uint64_t added, uint64_t removed) {
		Require(!frozen, "Cannot change frozen pending byte accounting");
		pending_added = added;
		pending_removed = removed;
	}
	bool HasPendingBytesChange() const {
		return pending_added != pending_removed;
	}
	uint64_t PendingBytesAdded() const {
		return pending_added;
	}
	uint64_t PendingBytesRemoved() const {
		return pending_removed;
	}
	idx_t PayloadBytes() const {
		Require(frozen, "Native payload admission requires a frozen prepared batch");
		return payload_bytes;
	}
	PreparedCommitMetrics Metrics() const {
		return {Count(), GetDataSize(), rep_.capacity() + 1, buffer.bytes + metadata.bytes, delta_put_count,
		        delta_put_bytes, retained_committed_delta_cells_min, possible_history_put_bytes};
	}
	struct Stamp {
		uint32_t record;
		bool key;
		idx_t offset;
		PublicationField field;
	};

private:
	void TryReserveDeltas(const MetadataChanges &changes) {
		// Leave room for the snapshot and commit receipt. Each Put still checks its own framing.
		const auto limit = Add(metadata_limit, payload_bytes, UINT64_MAX);
		auto needed = GetDataSize();
		for (const auto &entry : changes.deltas) {
			for (auto size : {idx_t(entry.first.size()), entry.second->record.byte_count, idx_t(16)}) {
				if (size > limit - needed) {
					return;
				}
				needed += size;
			}
		}
		TryReserveRecords(needed + MinValue<idx_t>(128, limit - needed));
	}
	void TryReserveRecords(idx_t needed) {
		if (needed > rep_.capacity() && needed <= (UINT64_MAX - 128) / 2 && buffer.TryGrow(2 * needed + 128)) {
			GrowBuffer(needed);
		}
	}
	void GrowBuffer(idx_t needed) {
		rep_.reserve(needed);
		Require(rep_.capacity() < buffer.bytes, "Native batch growth exceeds reservation");
		buffer.Resize(rep_.capacity() + 1);
	}
	void ReserveRecord(idx_t key_bytes, idx_t value_bytes, bool payload = false) {
		Require(!frozen, "Cannot append to a prepared batch");
		const auto used = payload ? payload_bytes : GetDataSize() - payload_bytes;
		const auto allowance = payload ? payload_limit : metadata_limit;
		Require(used <= allowance, "Prepared batch exceeds its record budget");
		const auto limit = Add(GetDataSize(), allowance - used, UINT64_MAX);
		// Native encoding and its local savepoint enforce the exact framed record size.
		SetMaxBytes(limit);
		const auto upper = Add(limit, 32, UINT64_MAX);
		const auto needed = Add(GetDataSize(), Add(Add(key_bytes, value_bytes, upper), 16, upper), upper);
		if (needed > rep_.capacity()) {
			buffer.Resize(Add(needed, Add(needed, 128, UINT64_MAX), UINT64_MAX));
			GrowBuffer(needed);
		}
	}
	Reservation &buffer;
	Reservation &metadata;
	idx_t metadata_limit;
	idx_t payload_limit;
	idx_t payload_bytes = 0;
	idx_t delta_put_count = 0;
	idx_t delta_put_bytes = 0;
	idx_t retained_committed_delta_cells_min = 0;
	idx_t possible_history_put_bytes = 0;
	vector<Stamp> stamps;
	vector<PendingGrowth> pending_growths;
	bool frozen = false;
	uint64_t pending_added = 0, pending_removed = 0;
};

inline rocksdb::Status DomainCore::Write(PreparedWriteBatch &batch) {
	return Write(batch, [] {});
}

template <class BEFORE_WRITE>
rocksdb::Status DomainCore::Write(PreparedWriteBatch &batch, BEFORE_WRITE before_write, bool maintenance) {
	return Write(static_cast<rocksdb::WriteBatch &>(batch), std::move(before_write), batch.PayloadBytes(), maintenance);
}

inline void WriteBaseReferenceUpdates(PreparedWriteBatch &batch, const BaseReferenceUpdates &references) {
	for (const auto &entry : references.Changes()) {
		const auto &change = entry.second;
		if (!change.created && change.value.count == change.original_count) {
			continue;
		}
		const auto catalog = change.value.reference.catalog_id;
		batch.PutRecord(BaseReferenceKey(catalog, entry.first), EncodeBaseReferences(change.value));
		if (change.created) {
			batch.AddStamp(false, 23, PublicationField::COMMIT_MILLIS);
		}
		if (change.value.count == 0) {
			Require(change.retired.has_value(), "Zero Base references require a retirement proof");
			batch.PutRecord(RetiredBaseKey(catalog, entry.first), EncodeRetiredBase(*change.retired));
			if (change.retired->version == 0) {
				batch.AddStamp(false, 6, PublicationField::COMMIT);
			}
		}
	}
	references.WriteLevelUpdates(batch);
}

inline idx_t PublicationStampCount(const TransactionCore &core) {
	Reservation scratch(core.snapshot->domain->manager, 0);
	const auto limit = core.snapshot->domain->options.max_metadata_bytes / sizeof(PreparedWriteBatch::Stamp);
	auto count = Add(core.maintenance_guard ? 6 : 5, core.finished.tables.size() * 2, limit);
	count = Add(count, core.operation_request ? 1 : 0, limit);
	for (const auto &entry : core.finished.compactions) {
		if (entry.second.retired) {
			count = Add(count, core.snapshot->Bases(entry.first, scratch).size(), limit);
		}
	}
	for (const auto &entry : core.finished.bases) {
		if (core.IsDropped(std::get<0>(entry.first))) {
			continue;
		}
		count = Add(count, entry.second.size() + 1, limit);
		for (const auto &base : entry.second) {
			if (base.pending || base.prepared) {
				count = Add(count, 1, limit);
			}
		}
		if (core.finished.compactions.count(entry.first) || core.finished.base_replacements.count(entry.first)) {
			count = Add(count, core.snapshot->Bases(entry.first, scratch).size(), limit);
		}
	}
	return count;
}

class PendingByteUpdates {
public:
	PendingByteUpdates(TransactionCore &core) : core(core), memory(core.snapshot->domain->manager, 0) {
	}
	void Update(TableId table, TabletId tablet, uint64_t before, uint64_t after) {
		if (before == after) {
			return;
		}
		for (auto scope : {std::make_pair(table, TabletId(0)), std::make_pair(table, tablet)}) {
			auto &value = Get(scope);
			Require(value >= before, "Pending tablet byte counter underflow");
			value = Add(value - before, after, INT64_MAX);
		}
		if (after > before) {
			added = Add(added, after - before, INT64_MAX);
		} else {
			removed = Add(removed, before - after, INT64_MAX);
		}
	}
	void Drop(TableId table) {
		removed = Add(removed, Read({table, 0}), INT64_MAX);
	}
	void Write(PreparedWriteBatch &batch) {
		const auto catalog = core.snapshot->domain->catalog;
		for (const auto &entry : values) {
			batch.PutRecord(PendingBytesKey(catalog, entry.first.first, entry.first.second),
			                Number(entry.second.after));
			if (core.maintenance_guard && !entry.first.second) {
				batch.AddStamp(false, 0, PublicationField::PENDING_TABLE_BYTES);
			}
			batch.AddPendingGrowth(entry.first.first, entry.first.second, entry.second.before, entry.second.after);
		}
		batch.SetPendingBytesChange(added, removed);
		if (added != removed) {
			batch.PutRecord(PendingBytesKey(catalog), Number(0));
			batch.AddStamp(false, 0, PublicationField::PENDING_BYTES);
		}
	}

private:
	uint64_t Read(const std::pair<TableId, TabletId> &scope) const {
		const auto &snapshot = *core.snapshot;
		const auto value = snapshot.domain->Get(snapshot.Reads(),
		                                        PendingBytesKey(snapshot.domain->catalog, scope.first, scope.second));
		if (value) {
			return DecodePendingBytes(*value);
		}
		rocksdb::PinnableSlice table;
		const auto status =
		    snapshot.domain->db->Get(snapshot.Reads(), snapshot.domain->db->DefaultColumnFamily(),
		                             Key(KeyDomain::TABLE_METADATA, snapshot.domain->catalog, scope.first), &table);
		if (!status.IsNotFound()) {
			CheckRead(status);
			throw InvalidInputException("Required pending byte counter is missing");
		}
		return 0;
	}
	uint64_t &Get(const std::pair<TableId, TabletId> &scope) {
		auto entry = values.find(scope);
		if (entry == values.end()) {
			memory.Resize(Add(memory.bytes, 256, core.snapshot->domain->options.max_metadata_bytes));
			const auto before = Read(scope);
			entry = values.emplace(scope, Change {before, before}).first;
		}
		return entry->second.after;
	}
	struct Change {
		uint64_t before, after;
	};
	TransactionCore &core;
	Reservation memory;
	std::map<std::pair<TableId, TabletId>, Change> values;
	uint64_t added = 0, removed = 0;
};

inline void BuildPreparedBatch(TransactionCore &core, PreparedWriteBatch &batch) {
	auto &domain = *core.snapshot->domain;
	Reservation scratch(domain.manager, 0);
	BaseReferenceUpdates references(*core.snapshot, domain.options.max_metadata_bytes);
	PendingByteUpdates pending_bytes(core);
	auto reserve_scratch = [&](idx_t bytes) {
		Require(bytes <= core.Budget(), "Prepared serialization scratch exceeds budget");
		scratch.Resize(MaxValue(scratch.bytes, bytes));
	};
	for (const auto &entry : core.finished.tables) {
		const auto key = Key(KeyDomain::TABLE_METADATA, domain.catalog, entry.first);
		if (entry.second) {
			reserve_scratch(512 + entry.second->definition.columns.size() * 128 +
			                entry.second->definition.tablets.size() * 32);
			batch.PutRecord(key, EncodeTable(*entry.second));

			if (core.finished.schema_changed) {
				batch.AddStamp(false, 14, PublicationField::SCHEMA);
			}
			batch.AddStamp(false, 22, PublicationField::COMMIT);
			if (entry.second->write_version == 0) {
				batch.PutRecord(PendingBytesKey(domain.catalog, entry.first), Number(0));
				for (const auto tablet : entry.second->definition.tablets) {
					batch.PutRecord(PendingBytesKey(domain.catalog, entry.first, tablet), Number(0));
				}
			}
		} else {
			batch.DeleteRecord(key);
			batch.PutRecord(DroppedTableKey(domain.catalog, entry.first), EncodeDroppedTable(0));
			batch.AddStamp(false, 6, PublicationField::COMMIT);
		}
	}
	for (const auto &entry : core.finished.row_groups) {
		batch.PutRecord(
		    RowGroupKey(domain.catalog, std::get<0>(entry.first), std::get<1>(entry.first), std::get<2>(entry.first)),
		    EncodeRowGroup(entry.second));
	}
	for (const auto &entry : core.finished.tablet_heads) {
		if (!core.IsDropped(entry.first.first)) {
			batch.PutRecord(Key(KeyDomain::TABLET_METADATA, domain.catalog, entry.first.first, entry.first.second),
			                EncodeTabletMetadata(entry.second));
		}
	}
	for (const auto &entry : core.finished.catalog) {
		const auto key = TaggedKey(KeyDomain::CATALOG, domain.catalog, 'C', entry.first);
		if (entry.second) {
			batch.PutRecord(key, *entry.second);
		} else {
			batch.DeleteRecord(key);
		}
	}
	for (const auto &entry : core.finished.catalog_names) {
		if (entry.second) {
			batch.PutRecord(entry.first, Number(*entry.second));
		} else {
			batch.DeleteRecord(entry.first);
		}
	}

	for (const auto &entry : core.finished.synopses) {
		batch.PutRecord(entry.first, *entry.second);
	}
	batch.PutDeltas(core.finished);
	for (const auto &entry : core.finished.deleted) {
		using namespace migration;
		const auto table = std::get<0>(entry.first);
		const auto tablet = std::get<1>(entry.first);
		const auto group_id = BitmapGroup(std::get<2>(entry.first));
		if (core.IsDropped(table)) {
			continue;
		}
		const auto group = core.RowGroup(table, tablet, group_id);
		Reservation bitmap_metadata(domain.manager, domain.options.max_metadata_bytes);
		auto current = ReadDeleted(*core.snapshot, &core.finished, table, tablet, group, bitmap_metadata);
		auto operand = ReadDeleted(*core.snapshot, &core.finished, table, tablet, group, bitmap_metadata, false);
		const auto portable_bytes =
		    Add(current.PortableSizeUpperBound(), operand.PortableSizeUpperBound(), bitmap_metadata.bytes);
		bitmap_metadata.Take(Add(bitmap_metadata.used * 2, portable_bytes * 2, bitmap_metadata.bytes));
		auto encoded = codec::EncodeDeleteBitmap(operand);
		codec::MergeDebt debt;
		const auto bytes = domain.Get(core.snapshot->Reads(), BitmapKey(domain.catalog, table, tablet, group_id, true));
		if (bytes) {
			auto decoded = codec::DecodeMergeDebt(*bytes, group_id);
			Require(decoded.ok(), "Invalid persisted bitmap merge debt");
			debt = decoded.value();
		}
		const auto policy = core.Head(table, tablet);
		auto next = debt;
		auto operand_usage =
		    InspectPositionSet(std::string_view(encoded.data() + 16, encoded.size() - 16), uint32_t(group.row_count));
		Require(operand_usage.ok() || operand_usage.error().code == ErrorCode::kCapacityExceeded,
		        "Invalid delete bitmap operand");
		const bool chain_fits = operand_usage.ok() && debt.chain_inputs != 0 &&
		                        AddPositionSetChainInput(next.chain_usage, next.chain_bytes, next.chain_inputs,
		                                                 operand_usage.value(), encoded.size()) &&
		                        CanPersistPositionSetChain(next.chain_usage, next.chain_bytes, next.chain_inputs);
		if (!chain_fits || debt.operands >= policy.bitmap_merge_max_operands ||
		    encoded.size() > policy.bitmap_merge_max_bytes ||
		    debt.bytes > policy.bitmap_merge_max_bytes - encoded.size()) {
			auto baseline = codec::EncodeDeleteBitmap(current);
			auto usage = InspectPositionSet(std::string_view(baseline.data() + 16, baseline.size() - 16),
			                                uint32_t(group.row_count));
			Require(usage.ok(), "Delete bitmap baseline exceeds original capability");
			batch.PutRecord(BitmapKey(domain.catalog, table, tablet, group_id), baseline);
			debt = {};
			debt.chain_inputs = 1;
			debt.chain_bytes = baseline.size();
			debt.chain_usage = usage.value();
		} else {
			batch.MergeRecord(BitmapKey(domain.catalog, table, tablet, group_id), encoded);
			debt = next;
			++debt.operands;
			debt.bytes += encoded.size();
		}
		batch.PutRecord(BitmapKey(domain.catalog, table, tablet, group_id, true),
		                codec::EncodeMergeDebt(group_id, debt));
	}
	if (!core.finished.compactions.empty()) {
		batch.TryReservePrimaryKeys(core.finished.primary.size());
	} else if (!core.finished.primary.empty() && !core.finished.bases.empty()) {
		batch.TryReservePrimaryKeys(core.finished.primary.size(), core.PrivateBaseBytes() - core.private_base_bytes);
	}
	for (const auto &entry : core.finished.primary) {
		if (entry.second) {
			reserve_scratch(512);
			batch.PutRecord(entry.first, migration::codec::EncodeRowLocation(*entry.second));
		} else {
			batch.DeleteRecord(entry.first);
		}
	}
	for (const auto &entry : core.finished.compactions) {
		const auto table = std::get<0>(entry.first);
		const auto tablet = std::get<1>(entry.first);
		const auto group = std::get<2>(entry.first);
		if (!entry.second.base_only) {
			batch.DeleteRangeRecords(DeltaGroupRange(domain.catalog, table, tablet, group));
		}
		if (entry.second.retired) {
			batch.DeleteRangeRecords(SynopsisGroupRange(domain.catalog, table, tablet, group));
			batch.DeleteRecord(RowGroupKey(domain.catalog, table, tablet, group));
			batch.DeleteRecord(BitmapKey(domain.catalog, table, tablet, group));
			batch.DeleteRecord(BitmapKey(domain.catalog, table, tablet, group, true));
			batch.DeleteRecord(ManifestKey(domain.catalog, table, tablet, group));
			batch.DeleteRecord(ManifestGenerationKey(domain.catalog, table, tablet, group));
			const auto previous = core.snapshot->Bases(entry.first, scratch);
			pending_bytes.Update(table, tablet, PendingBytes(previous), 0);
			for (const auto &base : previous) {
				references.Remove(base, tablet);
				if (base.pending) {
					batch.DeleteRangeRecords(PendingBaseRange(domain.catalog, table, tablet, group, base.Object()));
				}
			}
		} else {
			batch.PutRecord(RowGroupKey(domain.catalog, table, tablet, group), EncodeRowGroup(entry.second.group));
		}
	}

	for (const auto &entry : core.finished.bases) {
		if (core.IsDropped(std::get<0>(entry.first))) {
			continue;
		}
		auto previous = core.snapshot->Bases(entry.first, scratch);
		for (const auto &base : previous) {
			references.Remove(base, std::get<1>(entry.first));
		}
		const auto old_count = previous.size();
		const auto old_pending_bytes = PendingBytes(previous);
		reserve_scratch(Add(BaseScratchBytes(previous, core.Budget()), BaseScratchBytes(entry.second, core.Budget()),
		                    core.Budget()));
		vector<BaseEntry> bases = std::move(previous);
		for (const auto &base : entry.second) {
			if (!base.pending) {
				Require(!base.pending_data, "External Base cannot own private pending pages");
				continue;
			}
			Require(base.pending_data && base.pending_data->PageCount() == base.pending->pages.size(),
			        "New pending Base is missing its private pages");
			for (idx_t page = 0; page < base.pending->pages.size(); ++page) {
				const auto bytes = base.pending_data->Page(page);
				Require(bytes.size() == base.pending->pages[page].bytes,
				        "Private pending page length differs from its directory");
				batch.PutPayloadRecord(PendingBaseKey(domain.catalog, std::get<0>(entry.first),
				                                      std::get<1>(entry.first), std::get<2>(entry.first), base.Object(),
				                                      base.pending->pages[page].column_id),
				                       bytes);
			}
		}
		for (auto base : entry.second) {
			base.commit_version = 0;
			if (base.pending) {
				base.pending->commit_ms = 0;
			}
			bases.push_back(std::move(base));
		}
		if (core.finished.compactions.count(entry.first) || core.finished.base_replacements.count(entry.first)) {
			RetireCoveredBases(bases, old_count, [&](const BaseEntry &base) {
				if (base.pending) {
					batch.DeleteRangeRecords(PendingBaseRange(domain.catalog, std::get<0>(entry.first),
					                                          std::get<1>(entry.first), std::get<2>(entry.first),
					                                          base.Object()));
				}
			});
		}
		pending_bytes.Update(std::get<0>(entry.first), std::get<1>(entry.first), old_pending_bytes,
		                     PendingBytes(bases));
		for (const auto &base : bases) {
			references.Add(base, std::get<1>(entry.first));
		}
		const auto bytes = EncodeManifest(bases);
		Require(bytes.size() <= domain.options.max_metadata_bytes, "Base manifest exceeds metadata budget");
		const auto limit = domain.options.max_metadata_bytes;
		Require(bytes.size() <= limit / 9, "Decoded Base manifest exceeds metadata budget");
		Add(Add(TableMetadataCost(EncodeTable(core.Table(std::get<0>(entry.first))), limit), 256, limit),
		    bytes.size() * 9, limit);
		batch.PutRecord(
		    ManifestKey(domain.catalog, std::get<0>(entry.first), std::get<1>(entry.first), std::get<2>(entry.first)),
		    bytes);
		idx_t offset = 10;
		for (idx_t index = 0; index < bases.size(); ++index) {
			const auto source_bytes = EncodeBaseSource(bases[index]).size();
			if (bases[index].pending && bases[index].commit_version == 0) {
				batch.AddStamp(false, offset + 5 + source_bytes - 8, PublicationField::COMMIT_MILLIS);
			}
			offset += 5 + source_bytes + 24;
			if (bases[index].commit_version == 0) {
				batch.AddStamp(false, offset, PublicationField::COMMIT);
			}
			offset += 20 + bases[index].columns.size() * 4;
		}
		batch.PutRecord(ManifestGenerationKey(domain.catalog, std::get<0>(entry.first), std::get<1>(entry.first),
		                                      std::get<2>(entry.first)),
		                Number(0));
		batch.AddStamp(false, 0, PublicationField::MANIFEST);
	}
	for (const auto &entry : core.unpublished_bases) {
		const auto found = references.Changes().find(entry.first);
		if (found != references.Changes().end() && found->second.value.count > 0) {
			batch.DeleteRecord(UnpublishedBaseKey(domain.catalog, entry.first));
		} else {
			auto discarded = entry.second;
			discarded.discarded = true;
			batch.PutRecord(UnpublishedBaseKey(domain.catalog, entry.first), EncodeUnpublishedBase(discarded));
		}
	}
	WriteBaseReferenceUpdates(batch, references);
	for (const auto &entry : core.finished.tables) {
		if (entry.second) {
			continue;
		}
		pending_bytes.Drop(entry.first);
		batch.DeleteRangeRecords(
		    {PendingBytesKey(domain.catalog, entry.first), PendingBytesKey(domain.catalog) + Number(entry.first + 1)});
		for (auto kind : {KeyDomain::TABLET_METADATA, KeyDomain::PRIMARY_KEY, KeyDomain::DELTA, KeyDomain::DELETE,
		                  KeyDomain::ROW_GROUP_INDEX, KeyDomain::PENDING_BASE}) {
			batch.DeleteRangeRecords(TableDomainRange(kind, domain.catalog, entry.first));
		}
	}
	pending_bytes.Write(batch);
	batch.PutRecord(Key(KeyDomain::CATALOG, domain.catalog), EncodeSnapshot(core.snapshot->descriptor));
	batch.AddStamp(false, 14, PublicationField::SCHEMA);
	batch.AddStamp(false, 22, PublicationField::MANIFEST);
	batch.AddStamp(false, 30, PublicationField::COMMIT);
	batch.PutRecord(TaggedKey(KeyDomain::COMMIT_RECEIPT, domain.catalog, 'R', core.id), Number(1));
	batch.AddStamp(false, 0, PublicationField::COMMIT);
	if (core.operation_request) {
		batch.PutRecord(OperationReceiptKey(domain.catalog, core.operation_request->operation_id),
		                EncodeOperationReceipt(
		                    {core.operation_request->request_digest, {CommitState::COMMITTED, core.id, 1}, true}));
		batch.AddStamp(false, 40, PublicationField::COMMIT);
	}
	batch.Freeze();
}

} // namespace domain_detail
} // namespace rocks_storage
} // namespace duckdb
