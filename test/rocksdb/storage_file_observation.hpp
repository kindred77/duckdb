#pragma once

#include "catch.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"

namespace duckdb {
namespace rocks_storage {
namespace test_support {

struct StorageFileSizes {
	uint64_t sst_files = 0, sst_bytes = 0, wal_files = 0, wal_bytes = 0, base_files = 0, base_bytes = 0;
};

inline StorageFileSizes ObserveStorageFiles(FileSystem &fs, const string &root) {
	StorageFileSizes result;
	for (const auto &directory : {string("delta"), string("base")}) {
		const auto path = fs.JoinPath(root, directory);
		if (directory == "base" && !fs.DirectoryExists(path)) {
			continue;
		}
		REQUIRE(fs.ListFiles(path, [&](OpenFileInfo &info) {
			if (FileSystem::IsDirectory(info)) {
				return;
			}
			idx_t bytes = 0;
			REQUIRE(info.extended_info);
			REQUIRE(info.extended_info->TryGetOption<idx_t>("file_size", bytes));
			if (StringUtil::EndsWith(info.path, ".sst")) {
				++result.sst_files;
				result.sst_bytes += bytes;
			} else if (StringUtil::EndsWith(info.path, ".log")) {
				++result.wal_files;
				result.wal_bytes += bytes;
			} else if (StringUtil::EndsWith(info.path, ".yhb")) {
				++result.base_files;
				result.base_bytes += bytes;
			}
		}));
	}
	return result;
}

} // namespace test_support
} // namespace rocks_storage
} // namespace duckdb
