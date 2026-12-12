//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/disk_space.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/constants.hpp"
#include "duckdb/common/optional.hpp"

namespace duckdb {

struct DiskSpaceInfo {
	//! Capacity as reported by the OS for this caller, including any quota semantics.
	idx_t capacity_bytes;
	//! Bytes the calling user may allocate.
	idx_t available_bytes;
	//! All free bytes, including space unavailable to the calling user.
	idx_t free_bytes;
	//! Node-local filesystem identity; empty when it cannot be determined.
	string volume_id;
};

//! Query one local directory, retaining the OS caller/quota semantics. Unavailable information returns nullopt.
DUCKDB_API optional<DiskSpaceInfo> GetLocalDiskSpace(const string &path);

} // namespace duckdb
