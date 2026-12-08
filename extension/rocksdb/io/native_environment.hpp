#pragma once

#include "duckdb/common/file_system.hpp"
#include "rocksdb/env.h"

namespace duckdb {
namespace rocks_storage {
namespace domain_detail {

std::shared_ptr<rocksdb::Env> DurableNativeEnvironment(FileSystem &host, const std::shared_ptr<rocksdb::Env> &source);

} // namespace domain_detail
} // namespace rocks_storage
} // namespace duckdb
