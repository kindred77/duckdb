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
