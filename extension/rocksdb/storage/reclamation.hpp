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
		const auto table = domain.DecodeCatalogTable(*bytes);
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
		Require(entry.Catalog() == domain.catalog && entry.Table() == table_id &&
		            entry.scope.row_group_id == retired.scope.row_group_id &&
		            entry.commit_version <= snapshot.descriptor.commit_version,
		        "Reclamation manifest identity mismatch");
		Require(entry.Object() != retired.reference.object_id,
		        "Retired Base is still referenced by a current manifest");
	}
}

struct ReclamationCandidates {
	vector<std::pair<ObjectId, string>> items;
	bool exhausted;
};
inline ReclamationCandidates ReadReclamationCandidates(SnapshotCore &snapshot, const string &prefix, ObjectId after,
                                                       idx_t limit) {
	auto &domain = *snapshot.domain;
	auto upper_key = prefix;
	++upper_key.back();
	const auto start = after ? prefix + Number(after) : prefix;
	rocksdb::Slice lower(prefix), upper(upper_key);
	auto reads = snapshot.Reads();
	reads.iterate_lower_bound = &lower;
	reads.iterate_upper_bound = &upper;
	auto iterator = domain.NewIterator(reads);
	ReclamationCandidates result;
	idx_t bytes = 0;
	for (iterator->Seek(start); iterator->Valid() && result.items.size() < limit; iterator->Next()) {
		Require(iterator->key().size() == prefix.size() + 8, "Invalid Base reclamation key");
		const auto object = ReadNumber(iterator->key().ToStringView().substr(prefix.size()));
		Require(object > 0 && object != UINT64_MAX, "Invalid Base reclamation object ID");
		Require(iterator->value().size() <= domain.options.max_metadata_bytes / 16,
		        "Base reclamation metadata exceeds budget");
		const auto cost = iterator->value().size() * 3 + 128;
		if (cost > domain.options.max_metadata_bytes / 4 - bytes) {
			Require(!result.items.empty(), "Base reclamation candidate exceeds metadata budget");
			break;
		}
		bytes += cost;
		result.items.emplace_back(object, iterator->value().ToString());
	}
	CheckRead(iterator->status());
	result.exhausted = !iterator->Valid();
	return result;
}

inline idx_t ReclaimRetiredFiles(SnapshotCore &snapshot, idx_t &remaining) {
	auto &domain = *snapshot.domain;
	auto selection =
	    ReadReclamationCandidates(snapshot, RetiredBasePrefix(domain.catalog), domain.next_reclaim_object, remaining);
	remaining -= selection.items.size();
	idx_t reclaimed = 0;
	for (const auto &candidate : selection.items) {
		const auto object = candidate.first;
		const auto retired = DecodeRetiredBase(candidate.second);
		Require(retired.reference.object_id == object && retired.reference.catalog_id == domain.catalog &&
		            retired.version <= snapshot.descriptor.commit_version,
		        "Retired Base key or version mismatch");
		domain.next_reclaim_object = object + 1;
		bool eligible;
		{
			std::lock_guard<std::mutex> guard(domain.gate);
			Require(!domain.recovery, "Storage domain requires recovery");
			std::lock_guard<std::mutex> pin_guard(domain.pins_gate);
			eligible = domain.snapshot_horizons.empty() || *domain.snapshot_horizons.begin() >= retired.version;
			const auto pin = domain.pins.find(object);
			eligible = eligible && (pin == domain.pins.end() || pin->second.expired());
		}
		if (!eligible) {
			continue;
		}
		const auto references = ReadBaseReferences(snapshot, retired.reference, retired.tablet);
		Require(references && references->count == 0, "Retired Base still has live references or no reference proof");
		CheckRetiredBaseReferences(snapshot, retired);
		const auto path = domain.fs.JoinPath(domain.root, retired.reference.relative_locator);
		auto file = domain.fs.OpenFile(path, FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_NULL_IF_NOT_EXISTS);
		if (file) {
			file.reset();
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
			domain.ChangeBaseFileCount(cleanup, retired.reference.table_id, retired.tablet, false);
			const auto status = domain.Write(cleanup);
			if (!status.ok()) {
				domain.recovery = true;
				Check(status);
			}
			if (!domain.CurrentBaseFileCount(retired.reference.table_id, retired.tablet)) {
				domain.BaseFileCreationMustWait(retired.reference.table_id, retired.tablet, 0);
			}
		}
		++reclaimed;
	}
	if (selection.exhausted) {
		domain.next_reclaim_object = 0;
	}
	return reclaimed;
}

inline idx_t ReclaimUnpublishedFiles(SnapshotCore &snapshot, idx_t &remaining) {
	auto &domain = *snapshot.domain;
	auto selection = ReadReclamationCandidates(snapshot, Key(KeyDomain::CATALOG, domain.catalog) + 'I',
	                                           domain.next_unpublished_object, remaining);
	remaining -= selection.items.size();
	idx_t reclaimed = 0;
	for (const auto &candidate : selection.items) {
		const auto object = candidate.first;
		const auto record = DecodeUnpublishedBase(candidate.second);
		Require(record.reference.catalog_id == domain.catalog && record.reference.object_id == object,
		        "Unpublished Base key or catalog identity mismatch");
		domain.next_unpublished_object = object + 1;
		{
			std::lock_guard<std::mutex> guard(domain.gate);
			Require(!domain.recovery, "Storage domain requires recovery");
			const auto latest = domain.Get({}, UnpublishedBaseKey(domain.catalog, object));
			if (!latest || *latest != candidate.second) {
				continue;
			}
			const auto outcome = domain.ResolveCommit(record.transaction);
			if (outcome.state == CommitState::UNKNOWN) {
				continue;
			}
			Require(record.discarded == (outcome.state == CommitState::COMMITTED),
			        "Unpublished Base disposition contradicts its original receipt");
			// Creation plus the original atomic receipt/disposition proves this object was never published.
			Require(!domain.Get({}, BaseReferenceKey(domain.catalog, object)) &&
			            !domain.Get({}, RetiredBaseKey(domain.catalog, object)),
			        "Unpublished Base has published reference or retirement state");
			std::lock_guard<std::mutex> pin_guard(domain.pins_gate);
			const auto pin = domain.pins.find(object);
			if (pin != domain.pins.end() && !pin->second.expired()) {
				continue;
			}
		}
		const auto base = domain.fs.JoinPath(domain.root, "base");
		bool present;
		try {
			present = ValidateUnpublishedBaseFile(domain.fs, domain.manager, domain.root, record.reference,
			                                      record.header, domain.BaseOptions());
		} catch (const IOException &) {
			// An existing namespace cannot turn another IO error into a missing-file proof.
			if (!domain.fs.CreateDirectoryExtended(base, {})) {
				throw;
			}
			domain.fs.DirectorySync(domain.root);
			present = ValidateUnpublishedBaseFile(domain.fs, domain.manager, domain.root, record.reference,
			                                      record.header, domain.BaseOptions());
		}
		const auto path = domain.fs.JoinPath(domain.root, record.reference.relative_locator);
		if (present) {
			domain.fs.RemoveFile(path);
		} else {
			domain.fs.CreateDirectoryExtended(base, {});
		}
		domain.fs.DirectorySync(base);
		if (!present) {
			// A prior failed repair may have left an unsynced parent entry across domain reopen.
			domain.fs.DirectorySync(domain.root);
		}
		rocksdb::WriteBatch cleanup;
		Check(cleanup.Delete(UnpublishedBaseKey(domain.catalog, object)));
		{
			std::lock_guard<std::mutex> guard(domain.gate);
			Require(!domain.recovery, "Storage domain requires recovery");
			domain.ChangeBaseFileCount(cleanup, record.reference.table_id, record.tablet, false);
			Check(domain.Write(cleanup));
			if (!domain.CurrentBaseFileCount(record.reference.table_id, record.tablet)) {
				domain.BaseFileCreationMustWait(record.reference.table_id, record.tablet, 0);
			}
		}
		++reclaimed;
	}
	if (selection.exhausted) {
		domain.next_unpublished_object = 0;
	}
	return reclaimed;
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
	idx_t remaining = max_records, reclaimed = 0;
	const auto unpublished_first = domain.reclaim_unpublished_first;
	domain.reclaim_unpublished_first = !unpublished_first;
	for (const bool unpublished : {unpublished_first, !unpublished_first}) {
		if (!remaining) {
			break;
		}
		reclaimed +=
		    unpublished ? ReclaimUnpublishedFiles(*snapshot, remaining) : ReclaimRetiredFiles(*snapshot, remaining);
	}
	return reclaimed;
}

} // namespace domain_detail
} // namespace rocks_storage
} // namespace duckdb
