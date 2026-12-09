#pragma once
#include "native_resources.h"
#include <rocksdb/db.h>

namespace duckdb::rocks_storage::migration {
inline rocksdb::ReadOptions ForegroundReadOptions() {
  rocksdb::ReadOptions options;
  options.rate_limiter_priority = rocksdb::Env::IO_USER;
  return options;
}
inline rocksdb::WriteOptions ForegroundWriteOptions(bool sync) {
  rocksdb::WriteOptions options;
  options.sync = sync;
  options.rate_limiter_priority = rocksdb::Env::IO_USER;
  return options;
}

inline rocksdb::Iterator* NewGovernedIterator(rocksdb::DB* db,
    const std::shared_ptr<NativeResources>& native, const rocksdb::ReadOptions& options,
    rocksdb::ColumnFamilyHandle* cf) {
    auto governed = options;
    if (governed.rate_limiter_priority == rocksdb::Env::IO_TOTAL)
      governed.rate_limiter_priority = rocksdb::Env::IO_USER;
    if (!native) return db->NewIterator(governed, cf);
    if (!native->TryAcquireIterator())
      return rocksdb::NewErrorIterator(
          rocksdb::Status::Busy("node iterator slots exhausted"));
    std::unique_ptr<std::shared_ptr<NativeResources>> owner;
    try {
      owner = std::make_unique<std::shared_ptr<NativeResources>>(native);
      std::unique_ptr<rocksdb::Iterator> it(db->NewIterator(governed, cf));
      it->RegisterCleanup(
          [](void* p, void*) {
            std::unique_ptr<std::shared_ptr<NativeResources>> held(
                static_cast<std::shared_ptr<NativeResources>*>(p));
            (*held)->ReleaseIterator();
          },
          owner.get(), nullptr);
      owner.release();
      return it.release();
    } catch (...) {
      native->ReleaseIterator();
      throw;
    }
}

}
