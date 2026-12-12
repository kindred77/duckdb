#pragma once

#include "base_policy_options.hpp"
#include "duckdb/main/config.hpp"

namespace duckdb {
namespace rocks_storage {
namespace domain_detail {

struct NodeBasePolicy {
	BaseStoragePolicy storage;
	uint32_t maintenance_max_groups = 4096;
	uint32_t maintenance_max_file_groups = 4096;
};

inline NodeBasePolicy DecodeNodeBasePolicy(const Value &value) {
	if (value.IsNull()) {
		throw InvalidInputException("Rocks node Base policy cannot be NULL");
	}
	const auto &entries = MapValue::GetChildren(value);
	if (entries.size() > BASE_POLICY_OPTIONS.size() + 2) {
		throw InvalidInputException("Too many Rocks Base options");
	}
	BaseStorageOverrides overrides;
	NodeBasePolicy result;
	bool groups_seen = false, file_groups_seen = false;
	for (const auto &entry : entries) {
		const auto &fields = StructValue::GetChildren(entry);
		if (fields[0].IsNull() || fields[1].IsNull()) {
			throw InvalidInputException("Rocks node Base policy keys and values cannot be NULL");
		}
		const auto &name = StringValue::Get(fields[0]);
		const bool groups = StringUtil::CIEquals(name, "base_maintenance_max_groups");
		const bool file_groups = StringUtil::CIEquals(name, "base_maintenance_max_file_groups");
		if (groups || file_groups) {
			auto &seen = groups ? groups_seen : file_groups_seen;
			if (seen) {
				throw InvalidInputException("Duplicate Rocks Base option \"%s\"", name);
			}
			const auto count = fields[1].GetValue<uint64_t>();
			if (!count || count > UINT32_MAX) {
				throw InvalidInputException("Rocks Base maintenance RG limit must be between 1 and 4294967295");
			}
			(groups ? result.maintenance_max_groups : result.maintenance_max_file_groups) = uint32_t(count);
			seen = true;
			continue;
		}
		const auto &option = FindBasePolicyOption(name);
		auto &target = overrides.*option.override;
		if (target) {
			throw InvalidInputException("Duplicate Rocks Base option \"%s\"", name);
		}
		target = fields[1].GetValue<uint64_t>();
	}
	result.storage = ResolveBaseStoragePolicy({}, overrides);
	return result;
}

inline void ValidateNodeBasePolicy(ClientContext &, SetScope scope, Value &value) {
	if (scope != SetScope::GLOBAL && scope != SetScope::AUTOMATIC) {
		throw InvalidInputException("Rocks node Base policy must be a global setting");
	}
	DecodeNodeBasePolicy(value);
}

inline NodeBasePolicy ReadNodeBaseConfiguration(const DBConfig &config) {
	Value value;
	if (!config.TryGetCurrentSetting("rocksdb_base_policy", value)) {
		return {};
	}
	return DecodeNodeBasePolicy(value);
}

inline BaseStoragePolicy ReadNodeBasePolicy(const DBConfig &config) {
	return ReadNodeBaseConfiguration(config).storage;
}

} // namespace domain_detail
} // namespace rocks_storage
} // namespace duckdb
