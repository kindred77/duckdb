//  Copyright (c) Meta Platforms, Inc. and affiliates.
//  This source code is licensed under both the GPLv2 (found in the
//  COPYING file in the root directory) and Apache 2.0 License
//  (found in the LICENSE.Apache file in the root directory).

#include "db/version_util.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <new>
#include <thread>
#include <utility>
#include <vector>

#include "db/internal_stats.h"
#include "db/table_cache.h"
#include "port/port.h"
#include "test_util/sync_point.h"
#include "util/cast_util.h"

namespace ROCKSDB_NAMESPACE {

Status LoadTableHandlersHelper(
    const std::vector<std::pair<FileMetaData*, int>>& files_meta,
    TableCache* table_cache, const FileOptions& file_options,
    const InternalKeyComparator& internal_comparator,
    InternalStats* internal_stats, int max_threads,
    bool prefetch_index_and_filter_in_cache,
    const MutableCFOptions& mutable_cf_options,
    size_t max_file_size_for_l0_meta_pin, const ReadOptions& read_options,
    std::atomic<bool>* stop) {
  assert(table_cache != nullptr);

  if (files_meta.empty()) {
    return Status::OK();
  }
  struct FirstError {
    std::atomic<bool> present{false};
    Status value;
    void Record(Status status) {
      bool expected = false;
      if (present.compare_exchange_strong(expected, true)) {
        // The winning thread transfers the message without a second fallible
        // allocation. The caller reads value only after every thread joins.
        value = std::move(status);
      }
    }
  } error;

  try {
    std::atomic<size_t> next_file_meta_idx(0);
    std::function<void()> load_handlers_func([&]() {
      try {
        while (true) {
          size_t file_idx = next_file_meta_idx.fetch_add(1);

          if (error.present.load(std::memory_order_relaxed)) {
            break;
          }

          if (file_idx >= files_meta.size()) {
            break;
          }

          if (stop != nullptr && stop->load()) {
            break;
          }

          auto* cache = table_cache->get_cache().get();
          if (cache->GetCapacity() < TableCache::kInfiniteCapacity &&
              cache->GetUsage() >= cache->GetCapacity()) {
            break;
          }

          auto* file_meta = files_meta[file_idx].first;
          int level = files_meta[file_idx].second;

          TEST_SYNC_POINT_CALLBACK(
              "VersionBuilder::Rep::LoadTableHandlers::BeforeFindTable",
              file_meta);

          TableCache::TypedHandle* handle = nullptr;
          TableReader* table_reader = nullptr;
          const bool prefetch_index_and_filter_for_file =
              prefetch_index_and_filter_in_cache &&
              !file_meta->skip_index_and_filter_blocks_prefetch;
          Status status = table_cache->FindTable(
              read_options, file_options, internal_comparator, *file_meta,
              &handle, mutable_cf_options, &table_reader, false /* no_io */,
              internal_stats->GetFileReadHist(level), false /* skip_filters */,
              level, prefetch_index_and_filter_for_file,
              max_file_size_for_l0_meta_pin, file_meta->temperature,
              true /* pin_table_handle */);

          TEST_SYNC_POINT_CALLBACK(
              "VersionBuilder::Rep::LoadTableHandlers::AfterFindTable",
              &status);

          if (!status.ok()) {
            error.Record(std::move(status));
          }
        }
      } catch (const std::bad_alloc&) {
        error.Record(Status::MemoryLimit());
      } catch (...) {
        error.Record(Status::Aborted());
      }
    });

    // The requested width is a ceiling. Empty/one-file sets need no helpers,
    // and a failed launch must join the already-created group before return.
    const size_t workers = std::min(
        files_meta.size(), lossless_cast<size_t>(std::max(1, max_threads)));
    std::vector<port::Thread> threads;
    try {
      if (workers > 1) {
        threads.reserve(workers - 1);
      }
      for (size_t i = 1; i < workers; ++i) {
        // One immutable callable, borrowed only until the joined group retires.
        threads.emplace_back(std::ref(load_handlers_func));
      }
      load_handlers_func();
    } catch (const std::bad_alloc&) {
      error.Record(Status::MemoryLimit());
    } catch (...) {
      error.Record(Status::Aborted());
    }
    for (port::Thread& thread : threads) {
      thread.join();
    }
  } catch (const std::bad_alloc&) {
    error.Record(Status::MemoryLimit());
  } catch (...) {
    error.Record(Status::Aborted());
  }
  return std::move(error.value);
}

}  // namespace ROCKSDB_NAMESPACE
