#pragma once

#include "storage_domain_internal.hpp"

namespace duckdb {
namespace rocks_storage {
namespace domain_detail {

inline string RetiredBasePrefix(CatalogId catalog) {
	return Key(KeyDomain::CATALOG, catalog) + 'R';
}
inline string RetiredBaseKey(CatalogId catalog, ObjectId object) {
	return RetiredBasePrefix(catalog) + Number(object);
}
inline string DroppedTablePrefix(CatalogId catalog) {
	return Key(KeyDomain::CATALOG, catalog) + 'D';
}
inline string DroppedTableKey(CatalogId catalog, TableId table) {
	return DroppedTablePrefix(catalog) + Number(table);
}
inline string EncodeDroppedTable(CommitVersion version) {
	string bytes("YHDT\0\1", 6);
	UInt(bytes, version);
	return bytes;
}
inline CommitVersion DecodeDroppedTable(std::string_view bytes) {
	Reader reader(bytes);
	reader.ReadHeader("YHDT", 1);
	const auto version = reader.Get(8);
	reader.End();
	Require(version > 0 && version != UINT64_MAX, "Invalid dropped table version");
	return version;
}
struct RetiredBase {
	BaseFileRef reference;
	TabletId tablet;
	BaseReadScope scope;
	CommitVersion version;
};
inline string EncodeRetiredBase(const RetiredBase &entry) {
	string bytes("YHRT\0\2", 6);
	UInt(bytes, entry.version);
	UInt(bytes, entry.tablet);
	for (auto value : {entry.scope.row_group_id, uint64_t(entry.scope.row_count), uint64_t(entry.scope.first_row)}) {
		UInt(bytes, value);
	}
	const auto reference = EncodeBaseFileRef(entry.reference);
	UInt(bytes, reference.size(), 4);
	bytes.append(reference);
	return bytes;
}
inline RetiredBase DecodeRetiredBase(std::string_view bytes) {
	Reader reader(bytes);
	reader.ReadHeader("YHRT", 2);
	const auto version = reader.Get(8);
	const auto tablet = reader.Get(8);
	const BaseReadScope scope {reader.Get(8), reader.Get(8), reader.Get(8)};
	const auto reference = DecodeBaseFileRef(reader.Take(reader.Get(4)));
	reader.End();
	Require(version > 0 && version != UINT64_MAX && tablet > 0 && tablet != UINT64_MAX && scope.row_group_id > 0 &&
	            scope.row_group_id != UINT64_MAX && scope.row_count <= UINT64_MAX - scope.first_row,
	        "Invalid retired Base identity");
	return {reference, tablet, scope, version};
}

inline string BaseReferencePrefix(CatalogId catalog) {
	return Key(KeyDomain::CATALOG, catalog) + 'F';
}
inline string BaseReferenceKey(CatalogId catalog, ObjectId object) {
	return BaseReferencePrefix(catalog) + Number(object);
}

inline string LevelBaseFilePrefix(CatalogId catalog, TableId table, TabletId tablet,
                                  BaseFileLevel level = BaseFileLevel::L0) {
	return Key(KeyDomain::CATALOG, catalog) + (level == BaseFileLevel::L0 ? 'L' : 'l') + Number(table) + Number(tablet);
}
inline string LevelBaseFileKey(const BaseFileRef &file, TabletId tablet, BaseFileLevel level = BaseFileLevel::L0) {
	return LevelBaseFilePrefix(file.catalog_id, file.table_id, tablet, level) + Number(file.object_id);
}
inline string LevelBaseUsageKey(CatalogId catalog, TableId table, TabletId tablet,
                                BaseFileLevel level = BaseFileLevel::L0) {
	return Key(KeyDomain::CATALOG, catalog) + (level == BaseFileLevel::L0 ? 'U' : 'u') + Number(table) + Number(tablet);
}
inline string LevelCompactionPrefix(CatalogId catalog, BaseFileLevel level = BaseFileLevel::L0) {
	return Key(KeyDomain::CATALOG, catalog) + (level == BaseFileLevel::L0 ? 'Q' : 'q');
}
inline string LevelCompactionKey(CatalogId catalog, TableId table, TabletId tablet,
                                 BaseFileLevel level = BaseFileLevel::L0) {
	return LevelCompactionPrefix(catalog, level) + Number(table) + Number(tablet);
}
inline string EncodeBaseFileUsage(const BaseFileUsage &usage) {
	Require(usage.files && usage.files <= usage.bytes / 112 && usage.bytes <= uint64_t(INT64_MAX),
	        "Invalid L0 physical file usage");
	string bytes("YHLU\0\1", 6);
	UInt(bytes, usage.files);
	UInt(bytes, usage.bytes);
	return bytes;
}
inline BaseFileUsage DecodeBaseFileUsage(std::string_view bytes) {
	Reader reader(bytes);
	reader.ReadHeader("YHLU", 1);
	BaseFileUsage value {reader.Get(8), reader.Get(8)};
	reader.End();
	EncodeBaseFileUsage(value);
	return value;
}
inline BaseFileUsage ReadLevelBaseUsage(const SnapshotCore &snapshot, TableId table, TabletId tablet,
                                        BaseFileLevel level = BaseFileLevel::L0) {
	auto &domain = *snapshot.domain;
	rocksdb::PinnableSlice bytes;
	const auto status = domain.db->Get(snapshot.Reads(), domain.db->DefaultColumnFamily(),
	                                   LevelBaseUsageKey(domain.catalog, table, tablet, level), &bytes);
	BaseFileUsage result;
	if (status.IsNotFound()) {
		const auto prefix = LevelBaseFilePrefix(domain.catalog, table, tablet, level);
		const auto end = LevelBaseFilePrefix(domain.catalog, table, tablet + 1, level);
		rocksdb::Slice lower(prefix), upper(end);
		auto reads = snapshot.Reads();
		reads.fill_cache = false;
		reads.iterate_lower_bound = &lower;
		reads.iterate_upper_bound = &upper;
		std::unique_ptr<rocksdb::Iterator> scan(domain.NewIterator(reads));
		scan->SeekToFirst();
		CheckRead(scan->status());
		Require(!scan->Valid(), "Base level file usage is missing");
	} else {
		CheckRead(status);
		Require(bytes.size() == 22, "Invalid Base level file usage length");
		result = DecodeBaseFileUsage(bytes.ToStringView());
	}
	rocksdb::PinnableSlice candidate;
	const auto queued = domain.db->Get(snapshot.Reads(), domain.db->DefaultColumnFamily(),
	                                   LevelCompactionKey(domain.catalog, table, tablet, level), &candidate);
	if (!queued.IsNotFound()) {
		CheckRead(queued);
	}
	Require((result.files >= 2) == !queued.IsNotFound(), "Base level scope candidate disagrees with file usage");
	Require(queued.IsNotFound() || candidate.ToStringView() == std::string_view("YHLC\0\1", 6),
	        "Invalid Base level scope candidate");
	return result;
}

struct BaseReferences {
	BaseFileRef reference;
	TabletId tablet;
	uint64_t count;
	BaseFileLevel level = BaseFileLevel::L0;
	uint64_t commit_ms = 0;
};

inline string EncodeBaseReferences(const BaseReferences &value) {
	Require(value.tablet > 0 && value.tablet != UINT64_MAX && value.count != UINT64_MAX,
	        "Invalid Base file reference state");
	Require((value.level == BaseFileLevel::L0 || value.level == BaseFileLevel::L1) &&
	            value.commit_ms <= uint64_t(INT64_MAX),
	        "Invalid Base file level or publication time");
	string bytes("YHBU\0\2", 6);
	UInt(bytes, value.tablet);
	UInt(bytes, value.count);
	UInt(bytes, uint8_t(value.level), 1);
	UInt(bytes, value.commit_ms);
	const auto reference = EncodeBaseFileRef(value.reference);
	UInt(bytes, reference.size(), 4);
	bytes.append(reference);
	return bytes;
}

inline BaseReferences DecodeBaseReferences(std::string_view bytes) {
	Reader reader(bytes);
	reader.ReadHeader("YHBU", 2);
	const auto tablet = reader.Get(8);
	const auto count = reader.Get(8);
	const auto level = reader.Get(1);
	const auto commit_ms = reader.Get(8);
	Require(level <= uint8_t(BaseFileLevel::L1) && commit_ms > 0 && commit_ms <= uint64_t(INT64_MAX),
	        "Invalid committed Base file level or publication time");
	auto reference = DecodeBaseFileRef(reader.Take(reader.Get(4)));
	reader.End();
	Require(tablet > 0 && tablet != UINT64_MAX && count != UINT64_MAX, "Invalid Base file reference state");
	return {std::move(reference), tablet, count, BaseFileLevel(level), commit_ms};
}

inline void ValidateLevelReferenceState(const SnapshotCore &snapshot, const BaseReferences &value) {
	auto &domain = *snapshot.domain;
	rocksdb::PinnableSlice index;
	const auto status = domain.db->Get(snapshot.Reads(), domain.db->DefaultColumnFamily(),
	                                   LevelBaseFileKey(value.reference, value.tablet, value.level), &index);
	if (!status.IsNotFound()) {
		CheckRead(status);
	}
	const bool live = value.count > 0;
	Require(live == !status.IsNotFound(), "Base level file index disagrees with reference state");
	if (live) {
		Require(index.ToStringView() == std::string_view("YHLI\0\1", 6), "Invalid Base level file index");
		const auto usage = ReadLevelBaseUsage(snapshot, value.reference.table_id, value.tablet, value.level);
		Require(usage.files > 0 && usage.bytes >= value.reference.file_size, "Base level file usage is inconsistent");
	}
}

inline std::optional<BaseReferences> ReadBaseReferences(const SnapshotCore &snapshot, const BaseFileRef &reference,
                                                        TabletId tablet) {
	rocksdb::PinnableSlice bytes;
	auto &domain = *snapshot.domain;
	const auto status = domain.db->Get(snapshot.Reads(), domain.db->DefaultColumnFamily(),
	                                   BaseReferenceKey(domain.catalog, reference.object_id), &bytes);
	if (status.IsNotFound()) {
		return std::nullopt;
	}
	CheckRead(status);
	Require(bytes.size() == 35 + EncodeBaseFileRef(reference).size(), "Invalid Base file reference record length");
	auto value = DecodeBaseReferences(bytes.ToStringView());
	Require(value.reference == reference && value.tablet == tablet && reference.catalog_id == domain.catalog,
	        "Base file reference identity mismatch");
	ValidateLevelReferenceState(snapshot, value);
	return value;
}

class BaseReferenceUpdates {
public:
	struct Change {
		BaseReferences value;
		uint64_t original_count;
		bool created;
		std::optional<RetiredBase> retired;
	};

	BaseReferenceUpdates(const SnapshotCore &snapshot, idx_t limit)
	    : snapshot(snapshot), limit(limit), memory(snapshot.domain->manager, 0) {
	}

	void Add(const BaseEntry &base, TabletId tablet) {
		if (base.pending) {
			return;
		}
		auto &change = Get(base, tablet, bool(base.prepared));
		change.value.count = domain_detail::Add(change.value.count, 1, UINT64_MAX - 1);
	}
	void Remove(const BaseEntry &base, TabletId tablet, CommitVersion version = 0) {
		if (base.pending) {
			return;
		}
		auto &change = Get(base, tablet, false);
		Require(change.value.count > 0, "Base file reference count underflow");
		--change.value.count;
		change.retired = RetiredBase {base.reference, tablet, base.scope, version};
	}
	template <class BATCH>
	void WriteLevelUpdates(BATCH &batch) const {
		std::map<std::tuple<TableId, TabletId, BaseFileLevel>, BaseFileUsage> scopes;
		Reservation scratch(snapshot.domain->manager, 0);
		for (const auto &entry : changes) {
			const auto &change = entry.second;
			if (bool(change.original_count) == bool(change.value.count)) {
				continue;
			}
			const auto scope =
			    std::make_tuple(change.value.reference.table_id, change.value.tablet, change.value.level);
			if (!scopes.count(scope)) {
				scratch.Resize(domain_detail::Add(scratch.bytes, 512, limit));
				scopes.emplace(
				    scope, ReadLevelBaseUsage(snapshot, std::get<0>(scope), std::get<1>(scope), std::get<2>(scope)));
			}
			auto &usage = scopes.at(scope);
			if (change.value.count) {
				usage.files = domain_detail::Add(usage.files, 1, INT64_MAX);
				usage.bytes = domain_detail::Add(usage.bytes, change.value.reference.file_size, INT64_MAX);
				batch.PutRecord(LevelBaseFileKey(change.value.reference, change.value.tablet, change.value.level),
				                std::string_view("YHLI\0\1", 6));
			} else {
				Require(usage.files && usage.bytes >= change.value.reference.file_size,
				        "Base level file usage underflow");
				--usage.files;
				usage.bytes -= change.value.reference.file_size;
				batch.DeleteRecord(LevelBaseFileKey(change.value.reference, change.value.tablet, change.value.level));
			}
		}
		for (const auto &entry : scopes) {
			const auto table = std::get<0>(entry.first), tablet = std::get<1>(entry.first);
			const auto level = std::get<2>(entry.first);
			const auto &usage = entry.second;
			if (!usage.files) {
				Require(!usage.bytes, "Empty Base level file usage retains bytes");
				batch.DeleteRecord(LevelBaseUsageKey(snapshot.domain->catalog, table, tablet, level));
			} else {
				batch.PutRecord(LevelBaseUsageKey(snapshot.domain->catalog, table, tablet, level),
				                EncodeBaseFileUsage(usage));
			}
			if (usage.files >= 2) {
				batch.PutRecord(LevelCompactionKey(snapshot.domain->catalog, table, tablet, level),
				                std::string_view("YHLC\0\1", 6));
			} else {
				batch.DeleteRecord(LevelCompactionKey(snapshot.domain->catalog, table, tablet, level));
			}
		}
	}
	const std::map<ObjectId, Change> &Changes() const {
		return changes;
	}

private:
	Change &Get(const BaseEntry &base, TabletId tablet, bool allow_new) {
		auto found = changes.find(base.reference.object_id);
		if (found != changes.end()) {
			Require(found->second.value.reference == base.reference && found->second.value.tablet == tablet,
			        "Shared Base file reference identity mismatch");
			Require(!allow_new || found->second.value.level == base.prepared->Level(),
			        "Shared Base file level mismatch");
			return found->second;
		}
		memory.Resize(domain_detail::Add(memory.bytes, 1024, limit));
		auto value = ReadBaseReferences(snapshot, base.reference, tablet);
		Require(value.has_value() || allow_new, "Base file reference state is missing");
		Require(!value || value->count > 0, "Retired Base file cannot be published again");
		Require(!value || !allow_new || value->level == base.prepared->Level(), "Base file level mismatch");
		BaseReferences initial = value ? *value : BaseReferences {base.reference, tablet, 0, base.prepared->Level(), 0};
		const auto count = initial.count;
		return changes.emplace(base.reference.object_id, Change {std::move(initial), count, !value, std::nullopt})
		    .first->second;
	}

	const SnapshotCore &snapshot;
	idx_t limit;
	Reservation memory;
	std::map<ObjectId, Change> changes;
};

template <class RETIRE>
inline void RetireCoveredBases(vector<BaseEntry> &bases, idx_t old_count, RETIRE retire) {
	vector<bool> keep(bases.size(), true);
	vector<std::pair<idx_t, idx_t>> intervals;
	intervals.reserve(bases.size());
	for (idx_t index = 0; index < old_count; ++index) {
		const auto &entry = bases[index];
		bool covered = true;
		for (idx_t column_index = 0; column_index <= entry.columns.size(); ++column_index) {
			const auto column = column_index ? entry.columns[column_index - 1] : 0;
			intervals.clear();
			for (const auto &replacement : bases) {
				const auto publication = replacement.commit_version ? replacement.commit_version : UINT64_MAX;
				if (publication <= entry.commit_version ||
				    (column && !std::binary_search(replacement.columns.begin(), replacement.columns.end(), column))) {
					continue;
				}
				const auto first = MaxValue(entry.scope.first_row, replacement.scope.first_row);
				const auto end = MinValue(entry.scope.first_row + entry.scope.row_count,
				                          replacement.scope.first_row + replacement.scope.row_count);
				if (first < end) {
					intervals.emplace_back(first, end);
				}
			}
			std::sort(intervals.begin(), intervals.end());
			auto end = entry.scope.first_row;
			for (const auto &interval : intervals) {
				if (interval.first > end) {
					break;
				}
				end = MaxValue(end, interval.second);
			}
			if (end != entry.scope.first_row + entry.scope.row_count) {
				covered = false;
				break;
			}
		}
		if (covered) {
			retire(entry);
			keep[index] = false;
		}
	}
	idx_t target = 0;
	for (idx_t index = 0; index < bases.size(); ++index) {
		if (keep[index]) {
			if (target != index) {
				bases[target] = std::move(bases[index]);
			}
			++target;
		}
	}
	bases.resize(target);
}

} // namespace domain_detail
} // namespace rocks_storage
} // namespace duckdb
