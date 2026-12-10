#pragma once

#include "manifest_retirement.hpp"
#include "dropped_table_reclamation.hpp"

namespace duckdb {
namespace rocks_storage {
namespace domain_detail {

inline void CheckRetiredBaseReferences(SnapshotCore &snapshot, const RetiredBase &retired) {
	auto &domain = *snapshot.domain;
	const auto table_id = retired.reference.table_id;
	const auto bytes = domain.Get(snapshot.Reads(), Key(KeyDomain::TABLE_METADATA, domain.catalog, table_id));
	if (bytes) {
		TableMetadataCost(*bytes, domain.options.max_metadata_bytes / 4);
		const auto table = DecodeTable(*bytes);
		Require(table.table_id == table_id && table.write_version >= retired.version,
		        "Retired Base table identity or version mismatch");
		Require(std::find(table.definition.tablets.begin(), table.definition.tablets.end(), retired.tablet) !=
		            table.definition.tablets.end(),
		        "Retired Base tablet is not part of the table");
	}
	const auto manifest =
	    domain.Get(snapshot.Reads(), ManifestKey(domain.catalog, table_id, retired.tablet, retired.scope.row_group_id));
	if (!manifest) {
		Require(!domain.Get(snapshot.Reads(),
		                    RowGroupKey(domain.catalog, table_id, retired.tablet, retired.scope.row_group_id)),
		        "Current Base manifest is missing");
		return;
	}
	Require(manifest->size() <= domain.options.max_metadata_bytes / 16, "Reclamation manifest exceeds budget");
	const auto generation = ReadNumber(domain.GetRequired(
	    snapshot.Reads(), ManifestGenerationKey(domain.catalog, table_id, retired.tablet, retired.scope.row_group_id)));
	Require(generation > 0 && generation <= snapshot.descriptor.manifest_version,
	        "Invalid reclamation manifest generation");
	for (const auto &entry : DecodeManifest(*manifest)) {
		Require(entry.reference.catalog_id == domain.catalog && entry.reference.table_id == table_id &&
		            entry.scope.row_group_id == retired.scope.row_group_id &&
		            entry.commit_version <= snapshot.descriptor.commit_version,
		        "Reclamation manifest identity mismatch");
		Require(entry.reference.object_id != retired.reference.object_id,
		        "Retired Base is still referenced by a current manifest");
	}
}

inline idx_t ReclaimFiles(shared_ptr<DomainCore> owner, idx_t max_records) {
	auto &domain = *owner;
	Require(max_records > 0 && max_records <= domain.options.max_metadata_bytes / 1024,
	        "Invalid reclamation batch budget");
	Require(!domain.options.read_only, "Read-only Rocks storage cannot reclaim files");
	std::lock_guard<std::mutex> reclaim_guard(domain.reclamation_gate);
	QueueDroppedTableFiles(owner, max_records);
	auto snapshot = make_shared_ptr<SnapshotCore>(std::move(owner));
	Reservation scratch(domain.manager, domain.options.max_metadata_bytes);
	const auto prefix = RetiredBasePrefix(domain.catalog);
	auto upper_key = prefix;
	++upper_key.back();
	const auto start = domain.next_reclaim_object ? prefix + Number(domain.next_reclaim_object) : prefix;
	rocksdb::Slice lower(prefix), upper(upper_key);
	auto reads = snapshot->Reads();
	reads.iterate_lower_bound = &lower;
	reads.iterate_upper_bound = &upper;
	std::unique_ptr<rocksdb::Iterator> iterator(domain.NewIterator(reads));
	vector<std::pair<ObjectId, string>> candidates;
	idx_t candidate_bytes = 0;
	for (iterator->Seek(start); iterator->Valid() && candidates.size() < max_records; iterator->Next()) {
		Require(iterator->key().size() == prefix.size() + 8, "Invalid retired Base key");
		const auto object = ReadNumber(iterator->key().ToStringView().substr(prefix.size()));
		Require(object > 0 && object != UINT64_MAX, "Invalid retired Base object ID");
		Require(iterator->value().size() <= domain.options.max_metadata_bytes / 16,
		        "Retired Base metadata exceeds budget");
		const auto cost = iterator->value().size() * 3 + 128;
		if (cost > domain.options.max_metadata_bytes / 4 - candidate_bytes) {
			Require(!candidates.empty(), "Retired Base candidate exceeds metadata budget");
			break;
		}
		candidate_bytes += cost;
		candidates.emplace_back(object, iterator->value().ToString());
	}
	CheckRead(iterator->status());
	const bool exhausted = !iterator->Valid();
	iterator.reset();
	idx_t reclaimed = 0;
	for (const auto &candidate : candidates) {
		const auto object = candidate.first;
		const auto retired = DecodeRetiredBase(candidate.second);
		Require(retired.reference.object_id == object && retired.reference.catalog_id == domain.catalog &&
		            retired.version <= snapshot->descriptor.commit_version,
		        "Retired Base key or version mismatch");
		domain.next_reclaim_object = object + 1;
		bool eligible;
		{
			std::lock_guard<std::mutex> guard(domain.gate);
			Require(!domain.recovery, "Storage domain requires recovery");
			eligible = domain.snapshot_horizons.empty() || *domain.snapshot_horizons.begin() >= retired.version;
			std::lock_guard<std::mutex> pin_guard(domain.pins_gate);
			const auto pin = domain.pins.find(object);
			eligible = eligible && (pin == domain.pins.end() || pin->second.expired());
		}
		if (!eligible) {
			continue;
		}
		const auto references = ReadBaseReferences(*snapshot, retired.reference, retired.tablet);
		Require(references && references->count == 0, "Retired Base still has live references or no reference proof");
		CheckRetiredBaseReferences(*snapshot, retired);
		const auto path = domain.fs.JoinPath(domain.root, retired.reference.relative_locator);
		if (domain.fs.FileExists(path)) {
			{
				BaseSegmentReader verify(domain.fs, domain.manager, domain.root, retired.reference, retired.scope, {},
				                         domain.BaseOptions());
			}
			domain.fs.RemoveFile(path);
		}
		domain.fs.DirectorySync(domain.fs.JoinPath(domain.root, "base"));
		rocksdb::WriteBatch cleanup;
		Check(cleanup.Delete(RetiredBaseKey(domain.catalog, object)));
		Check(cleanup.Delete(BaseReferenceKey(domain.catalog, object)));
		{
			std::lock_guard<std::mutex> guard(domain.gate);
			Require(!domain.recovery, "Storage domain requires recovery");
			const auto status = domain.Write(cleanup);
			if (!status.ok()) {
				domain.recovery = true;
				Check(status);
			}
		}
		++reclaimed;
	}
	if (exhausted) {
		domain.next_reclaim_object = 0;
	}
	return reclaimed;
}

} // namespace domain_detail
} // namespace rocks_storage
} // namespace duckdb
