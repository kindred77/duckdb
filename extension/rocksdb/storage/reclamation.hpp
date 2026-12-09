#pragma once

#include "manifest_retirement.hpp"
#include "dropped_table_reclamation.hpp"

namespace duckdb {
namespace rocks_storage {
namespace domain_detail {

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
	idx_t reclaimed = 0;
	idx_t visited = 0;
	for (iterator->Seek(start); iterator->Valid() && visited < max_records; iterator->Next(), ++visited) {
		Require(iterator->key().size() == prefix.size() + 8, "Invalid retired Base key");
		const auto object = ReadNumber(iterator->key().ToStringView().substr(prefix.size()));
		Require(object > 0 && object != UINT64_MAX, "Invalid retired Base object ID");
		Require(iterator->value().size() <= domain.options.max_metadata_bytes / 16,
		        "Retired Base metadata exceeds budget");
		const auto retired = DecodeRetiredBase(iterator->value().ToStringView());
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
		const auto manifest = domain.Get(snapshot->Reads(), ManifestKey(domain.catalog, retired.reference.table_id,
		                                                                retired.tablet, retired.scope.row_group_id));
		if (manifest) {
			Require(manifest->size() <= domain.options.max_metadata_bytes / 16, "Reclamation manifest exceeds budget");
			for (const auto &entry : DecodeManifest(*manifest)) {
				Require(entry.reference.catalog_id == domain.catalog &&
				            entry.reference.table_id == retired.reference.table_id &&
				            entry.scope.row_group_id == retired.scope.row_group_id &&
				            entry.commit_version <= snapshot->descriptor.commit_version,
				        "Reclamation manifest identity mismatch");
				Require(entry.reference.object_id != object,
				        "Retired Base is still referenced by the current manifest");
				auto file = domain.fs.OpenFile(domain.fs.JoinPath(domain.root, entry.reference.relative_locator),
				                               FileFlags::FILE_FLAGS_READ);
				Require(file->GetFileSize() == int64_t(entry.reference.file_size),
				        "Current Base is missing or truncated");
			}
		} else {
			Require(!domain.Get(snapshot->Reads(),
			                    Key(KeyDomain::TABLE_METADATA, domain.catalog, retired.reference.table_id)),
			        "Current Base manifest is missing");
		}
		const auto path = domain.fs.JoinPath(domain.root, retired.reference.relative_locator);
		if (domain.fs.FileExists(path)) {
			{
				BaseSegmentReader verify(domain.fs, domain.manager, domain.root, retired.reference, retired.scope,
				                         {{0, LogicalType::VARCHAR}}, domain.BaseOptions());
			}
			domain.fs.RemoveFile(path);
		}
		domain.fs.DirectorySync(domain.fs.JoinPath(domain.root, "base"));
		rocksdb::WriteBatch cleanup;
		Check(cleanup.Delete(RetiredBaseKey(domain.catalog, object)));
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
	CheckRead(iterator->status());
	if (!iterator->Valid()) {
		domain.next_reclaim_object = 0;
	}
	return reclaimed;
}

} // namespace domain_detail
} // namespace rocks_storage
} // namespace duckdb
