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

// Only a denied node slot returns null. RocksDB errors remain on the iterator.
inline std::unique_ptr<rocksdb::Iterator>
TryNewGovernedIterator(rocksdb::DB &db, const std::shared_ptr<NativeResources> &native, rocksdb::ReadOptions reads) {
	if (reads.rate_limiter_priority == rocksdb::Env::IO_TOTAL) {
		reads.rate_limiter_priority = rocksdb::Env::IO_USER;
	}
	if (!native) {
		return std::unique_ptr<rocksdb::Iterator>(db.NewIterator(reads, db.DefaultColumnFamily()));
	}
	if (!native->TryAcquireIterator()) {
		return nullptr;
	}
	try {
		auto owner = std::make_unique<std::shared_ptr<NativeResources>>(native);
		std::unique_ptr<rocksdb::Iterator> it(db.NewIterator(reads, db.DefaultColumnFamily()));
		it->RegisterCleanup(
		    [](void *p, void *) {
			    std::unique_ptr<std::shared_ptr<NativeResources>> held(
			        static_cast<std::shared_ptr<NativeResources> *>(p));
			    (*held)->ReleaseIterator();
		    },
		    owner.get(), nullptr);
		owner.release();
		return it;
	} catch (...) {
		native->ReleaseIterator();
		throw;
	}
}
}
