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

inline vector<RetiredBase> RetireCoveredBases(vector<BaseEntry> &bases, idx_t old_count, TabletId tablet) {
	vector<RetiredBase> retired;
	vector<bool> keep(bases.size(), true);
	vector<std::pair<idx_t, idx_t>> intervals;
	intervals.reserve(bases.size());
	for (idx_t index = 0; index < old_count; ++index) {
		const auto &entry = bases[index];
		const auto input = entry.covered_input_version ? entry.covered_input_version : entry.commit_version;
		bool covered = true;
		for (idx_t column_index = 0; column_index <= entry.columns.size(); ++column_index) {
			const auto column = column_index ? entry.columns[column_index - 1] : 0;
			intervals.clear();
			for (const auto &replacement : bases) {
				const auto publication = replacement.commit_version ? replacement.commit_version : UINT64_MAX;
				if (publication <= entry.commit_version || replacement.covered_input_version < input ||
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
			retired.push_back({entry.reference, tablet, entry.scope, 0});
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
	return retired;
}

} // namespace domain_detail
} // namespace rocks_storage
} // namespace duckdb
