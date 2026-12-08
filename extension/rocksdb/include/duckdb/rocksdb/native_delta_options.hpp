#pragma once

#include "rocksdb/env.h"

#include <memory>

namespace duckdb {
namespace rocks_storage {

// Local backend configuration; never part of persistent identities or a distributed plan.
struct NativeDeltaOptions {
	std::shared_ptr<rocksdb::Env> env;
};

} // namespace rocks_storage
} // namespace duckdb
