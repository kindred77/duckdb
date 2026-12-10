#pragma once

#include "base_policy_options.hpp"
#include "duckdb/main/config.hpp"

namespace duckdb {
namespace rocks_storage {
namespace domain_detail {

inline BaseStoragePolicy DecodeNodeBasePolicy(const Value &value) {
	if (value.IsNull()) {
		throw InvalidInputException("Rocks node Base policy cannot be NULL");
	}
	const auto &entries = MapValue::GetChildren(value);
	if (entries.size() > BASE_POLICY_OPTIONS.size()) {
		throw InvalidInputException("Too many Rocks Base options");
	}
	BaseStorageOverrides overrides;
	for (const auto &entry : entries) {
		const auto &fields = StructValue::GetChildren(entry);
		if (fields[0].IsNull() || fields[1].IsNull()) {
			throw InvalidInputException("Rocks node Base policy keys and values cannot be NULL");
		}
		const auto &name = StringValue::Get(fields[0]);
		const auto &option = FindBasePolicyOption(name);
		auto &target = overrides.*option.override;
		if (target) {
			throw InvalidInputException("Duplicate Rocks Base option \"%s\"", name);
		}
		target = fields[1].GetValue<uint64_t>();
	}
	return ResolveBaseStoragePolicy({}, overrides);
}

inline void ValidateNodeBasePolicy(ClientContext &, SetScope scope, Value &value) {
	if (scope != SetScope::GLOBAL && scope != SetScope::AUTOMATIC) {
		throw InvalidInputException("Rocks node Base policy must be a global setting");
	}
	DecodeNodeBasePolicy(value);
}

inline BaseStoragePolicy ReadNodeBasePolicy(const DBConfig &config) {
	Value value;
	if (!config.TryGetCurrentSetting("rocksdb_base_policy", value)) {
		return {};
	}
	return DecodeNodeBasePolicy(value);
}

} // namespace domain_detail
} // namespace rocks_storage
} // namespace duckdb
