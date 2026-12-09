#pragma once

#include "rocksdb/env.h"

#include <memory>

namespace duckdb {
namespace rocks_storage {
namespace migration {
class NativeResources;
}

// Local backend configuration; never part of persistent identities or a distributed plan.
struct NativeDeltaOptions {
	std::shared_ptr<rocksdb::Env> env;
	std::shared_ptr<migration::NativeResources> native_resources;
};

} // namespace rocks_storage
} // namespace duckdb
