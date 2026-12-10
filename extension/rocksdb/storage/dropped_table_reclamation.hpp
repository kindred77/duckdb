#pragma once

#include "prepared_batch.hpp"

namespace duckdb {
namespace rocks_storage {
namespace domain_detail {

inline void QueueDroppedTableFiles(const shared_ptr<DomainCore> &owner, idx_t max_records) {
	auto &domain = *owner;
	auto snapshot = make_shared_ptr<SnapshotCore>(owner);
	BaseReferenceUpdates references(*snapshot, domain.options.max_metadata_bytes);
	Reservation scratch(domain.manager, domain.options.max_metadata_bytes);
	Reservation buffer(domain.manager, 0);
	Reservation batch_metadata(domain.manager, 128);
	PreparedWriteBatch batch(buffer, batch_metadata, 0, domain.options.max_transaction_bytes);
	const auto prefix = DroppedTablePrefix(domain.catalog);
	auto upper_key = prefix;
	++upper_key.back();
	rocksdb::Slice lower(prefix), upper(upper_key);
	auto reads = snapshot->Reads();
	reads.iterate_lower_bound = &lower;
	reads.iterate_upper_bound = &upper;
	std::unique_ptr<rocksdb::Iterator> tables(domain.NewIterator(reads));
	const auto start = domain.next_dropped_table ? prefix + Number(domain.next_dropped_table) : prefix;
	idx_t remaining = max_records;
	auto next_table = domain.next_dropped_table;
	for (tables->Seek(start); tables->Valid() && remaining; tables->Next()) {
		Require(tables->key().size() == prefix.size() + 8, "Invalid dropped table key");
		const auto table = ReadNumber(tables->key().ToStringView().substr(prefix.size()));
		Require(table > 0 && table != UINT64_MAX, "Invalid dropped table ID");
		const auto version = DecodeDroppedTable(tables->value().ToStringView());
		Require(version <= snapshot->descriptor.commit_version, "Dropped table exceeds the snapshot version");
		Require(!domain.Get(snapshot->Reads(), Key(KeyDomain::TABLE_METADATA, domain.catalog, table)),
		        "Dropped table is still live");
		const auto range = TableDomainRange(KeyDomain::MANIFEST, domain.catalog, table);
		rocksdb::Slice manifest_lower(range.lower), manifest_upper(range.upper);
		auto manifest_reads = snapshot->Reads();
		manifest_reads.iterate_lower_bound = &manifest_lower;
		manifest_reads.iterate_upper_bound = &manifest_upper;
		std::unique_ptr<rocksdb::Iterator> manifests(domain.NewIterator(manifest_reads));
		const auto namespace_bytes = Key(KeyDomain::MANIFEST, domain.catalog, table, 1).size();
		const auto before = remaining;
		bool partial = false;
		for (manifests->SeekToFirst(); manifests->Valid() && remaining; manifests->Next()) {
			const auto key = manifests->key().ToStringView();
			Require(key.size() == namespace_bytes + 8 || key.size() == namespace_bytes + 9,
			        "Invalid dropped manifest key");
			const auto coordinate = DecodeNamespace(key.substr(0, namespace_bytes));
			const auto row_group = ReadNumber(key.substr(namespace_bytes, 8));
			Require(coordinate.domain == KeyDomain::MANIFEST && coordinate.catalog_id == domain.catalog &&
			            coordinate.table_id == table && row_group > 0 && row_group != UINT64_MAX,
			        "Dropped manifest identity mismatch");
			const auto manifest_key = ManifestKey(domain.catalog, table, coordinate.tablet_id, row_group);
			if (key.size() == namespace_bytes + 9) {
				Require(key == ManifestGenerationKey(domain.catalog, table, coordinate.tablet_id, row_group),
				        "Unknown dropped manifest record");
				const auto generation = ReadNumber(manifests->value().ToStringView());
				Require(generation > 0 && generation <= snapshot->descriptor.manifest_version,
				        "Invalid dropped manifest generation");
				batch.DeleteRecord(string(key));
				--remaining;
				continue;
			}
			Require(manifests->value().size() <= domain.options.max_metadata_bytes / 9,
			        "Dropped manifest exceeds metadata budget");
			auto entries = DecodeManifest(manifests->value().ToStringView());
			const auto take = MinValue<idx_t>(entries.size(), remaining);
			for (idx_t index = 0; index < take; ++index) {
				const auto &entry = entries[index];
				Require(entry.reference.catalog_id == domain.catalog && entry.reference.table_id == table &&
				            entry.scope.row_group_id == row_group && entry.commit_version < version,
				        "Dropped Base identity or version mismatch");
				references.Remove(entry, coordinate.tablet_id, version);
			}
			remaining -= MaxValue<idx_t>(take, 1);
			if (take == entries.size()) {
				batch.DeleteRecord(manifest_key);
			} else {
				entries.erase(entries.begin(), entries.begin() + take);
				batch.PutRecord(manifest_key, EncodeManifest(entries));
				partial = true;
				break;
			}
		}
		CheckRead(manifests->status());
		if (!partial && !manifests->Valid()) {
			batch.DeleteRecord(DroppedTableKey(domain.catalog, table));
			if (before == remaining) {
				--remaining;
			}
		}
		next_table = table + 1;
	}
	CheckRead(tables->status());
	if (!tables->Valid()) {
		next_table = 0;
	}
	if (batch.Count()) {
		WriteBaseReferenceUpdates(batch, references);
		batch.Freeze();
		std::lock_guard<std::mutex> guard(domain.gate);
		Require(!domain.recovery, "Storage domain requires recovery");
		const auto status = domain.Write(batch);
		if (!status.ok()) {
			domain.recovery = true;
			Check(status);
		}
	}
	domain.next_dropped_table = next_table;
}

} // namespace domain_detail
} // namespace rocks_storage
} // namespace duckdb
