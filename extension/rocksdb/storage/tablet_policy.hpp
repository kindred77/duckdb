#pragma once

#include "bitmap_codec.h"
#include "duckdb/common/exception.hpp"

namespace duckdb::rocks_storage::domain_detail {

// The original tablet-head limits, separated from cursor/publication state by the catalog adapter.
struct TabletStoragePolicy {
	uint32_t group_max_rows = 65536;
	uint64_t group_max_bytes = 64ULL * 1024 * 1024;
	uint64_t page_max_bytes = 4ULL * 1024 * 1024;
	uint32_t bitmap_merge_max_operands = 32;
	uint64_t bitmap_merge_max_bytes = 65536;
	uint32_t delta_page_rows = 4096;
};

inline string EncodeTabletPolicy(const TabletStoragePolicy &policy) {
	string bytes("YTP1", 4);
	bytes.resize(44, '\0');
	migration::codec::PutLE32(bytes.data() + 4, migration::codec::kFormatVersion);
	migration::codec::PutLE32(bytes.data() + 8, policy.group_max_rows);
	migration::codec::PutLE64(bytes.data() + 12, policy.group_max_bytes);
	migration::codec::PutLE64(bytes.data() + 20, policy.page_max_bytes);
	migration::codec::PutLE32(bytes.data() + 28, policy.bitmap_merge_max_operands);
	migration::codec::PutLE64(bytes.data() + 32, policy.bitmap_merge_max_bytes);
	migration::codec::PutLE32(bytes.data() + 40, policy.delta_page_rows);
	return bytes;
}

inline TabletStoragePolicy DecodeTabletPolicy(std::string_view bytes) {
	if (bytes.size() != 44 || bytes.substr(0, 4) != "YTP1" ||
	    migration::codec::GetLE32(bytes.data() + 4) != migration::codec::kFormatVersion) {
		throw InvalidInputException("Invalid persisted tablet policy");
	}
	TabletStoragePolicy result {
	    migration::codec::GetLE32(bytes.data() + 8),  migration::codec::GetLE64(bytes.data() + 12),
	    migration::codec::GetLE64(bytes.data() + 20), migration::codec::GetLE32(bytes.data() + 28),
	    migration::codec::GetLE64(bytes.data() + 32), migration::codec::GetLE32(bytes.data() + 40)};
	if (!result.group_max_rows || !result.group_max_bytes || !result.page_max_bytes || !result.delta_page_rows) {
		throw InvalidInputException("Invalid persisted tablet limits");
	}
	return result;
}

} // namespace duckdb::rocks_storage::domain_detail
