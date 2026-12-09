#pragma once

#include "storage_domain_internal.hpp"
#include "duckdb/common/string_util.hpp"

namespace duckdb {
namespace rocks_storage {
namespace domain_detail {

inline string CatalogNamePrefix(CatalogId catalog, ObjectId parent) {
	return TaggedKey(KeyDomain::CATALOG, catalog, 'N', parent);
}

inline idx_t CatalogNameKeyBytes(ObjectId parent, const Identifier &name, idx_t limit) {
	Require(parent != UINT64_MAX && name.IsSet() && !name.empty(), "Invalid catalog parent or name");
	Require(name.GetIdentifierName().find('\0') == string::npos, "Catalog name contains a zero byte");
	return Add(40, name.size(), limit);
}

inline string CatalogNameKey(CatalogId catalog, ObjectId parent, const Identifier &name, idx_t limit) {
	const auto bytes = CatalogNameKeyBytes(parent, name, limit);
	auto key = CatalogNamePrefix(catalog, parent);
	key.reserve(bytes);
	for (auto byte : name.GetIdentifierName()) {
		key.push_back(StringUtil::CharacterToLower(byte));
	}
	return key;
}

inline ObjectId CatalogNameObject(std::string_view value) {
	const auto object = ReadNumber(value);
	Require(object > 0, "Invalid catalog name object ID");
	return object;
}

inline std::optional<ObjectId> LookupCatalogNameKey(const SnapshotCore &snapshot, const MetadataChanges *finished,
                                                    const MetadataChanges *pending, const string &key) {
	for (auto changes : {pending, finished}) {
		if (changes) {
			const auto found = changes->catalog_names.find(key);
			if (found != changes->catalog_names.end()) {
				return found->second;
			}
		}
	}
	const auto value = snapshot.domain->Get(snapshot.Reads(), key);
	return value ? std::optional<ObjectId>(CatalogNameObject(*value)) : std::nullopt;
}

inline bool CatalogRecordExists(const TransactionCore &core, ObjectId object) {
	for (auto changes : {&core.pending, &core.finished}) {
		const auto found = changes->catalog.find(object);
		if (found != changes->catalog.end()) {
			return found->second.has_value();
		}
	}
	rocksdb::PinnableSlice value;
	auto &domain = *core.snapshot->domain;
	const auto status = domain.db->Get(core.snapshot->Reads(), domain.db->DefaultColumnFamily(),
	                                   TaggedKey(KeyDomain::CATALOG, domain.catalog, 'C', object), &value);
	if (status.IsNotFound()) {
		return false;
	}
	CheckRead(status);
	Require(value.size() <= domain.options.max_metadata_bytes, "Catalog object record exceeds metadata budget");
	return true;
}

inline vector<ObjectId> ListCatalogObjects(const SnapshotCore &snapshot, const MetadataChanges *overlay,
                                           ObjectId parent) {
	Require(parent != UINT64_MAX, "Invalid catalog parent ID");
	auto &domain = *snapshot.domain;
	Reservation scratch(domain.manager, domain.options.max_metadata_bytes);
	const auto lower_key = CatalogNamePrefix(domain.catalog, parent);
	const auto upper_key = CatalogNamePrefix(domain.catalog, parent + 1);
	rocksdb::Slice lower(lower_key), upper(upper_key);
	auto reads = snapshot.Reads();
	reads.iterate_lower_bound = &lower;
	reads.iterate_upper_bound = &upper;
	std::unique_ptr<rocksdb::Iterator> iterator(domain.NewIterator(reads));
	iterator->SeekToFirst();
	const std::map<string, std::optional<ObjectId>> empty;
	const auto &changes = overlay ? overlay->catalog_names : empty;
	auto next = changes.lower_bound(lower_key);
	const auto end = changes.lower_bound(upper_key);
	vector<ObjectId> result;
	auto append = [&](std::optional<ObjectId> object) {
		if (object) {
			scratch.Take(sizeof(ObjectId) * 4);
			result.push_back(*object);
		}
	};
	while (iterator->Valid() || next != end) {
		const auto native_key = iterator->Valid() ? iterator->key().ToStringView() : std::string_view();
		if (next != end && (!iterator->Valid() || std::string_view(next->first) <= native_key)) {
			append(next->second);
			if (iterator->Valid() && native_key == next->first) {
				iterator->Next();
			}
			++next;
		} else {
			Require(native_key.size() > lower_key.size() && native_key.size() <= scratch.bytes,
			        "Invalid catalog name key length");
			for (auto byte : native_key.substr(lower_key.size())) {
				Require(byte != '\0' && StringUtil::CharacterToLower(byte) == byte, "Noncanonical catalog name key");
			}
			append(CatalogNameObject(iterator->value().ToStringView()));
			iterator->Next();
		}
	}
	CheckRead(iterator->status());
	return result;
}

} // namespace domain_detail
} // namespace rocks_storage
} // namespace duckdb
