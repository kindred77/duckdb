//  Copyright (c) 2011-present, Facebook, Inc.  All rights reserved.
//  This source code is licensed under both the GPLv2 (found in the
//  COPYING file in the root directory) and Apache 2.0 License
//  (found in the LICENSE.Apache file in the root directory).
//
// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.
#include "cache/cache_reservation_manager.h"

#include <cassert>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>

#include "rocksdb/cache.h"
#include "rocksdb/slice.h"
#include "rocksdb/status.h"
#include "table/block_based/reader_common.h"
#include "util/coding.h"

namespace ROCKSDB_NAMESPACE {

template <CacheEntryRole R>
CacheReservationManagerImpl<R>::CacheReservationHandle::CacheReservationHandle(
    std::size_t incremental_memory_used,
    std::shared_ptr<CacheReservationManagerImpl> cache_res_mgr)
    : incremental_memory_used_(incremental_memory_used) {
  assert(cache_res_mgr);
  cache_res_mgr_ = cache_res_mgr;
}

template <CacheEntryRole R>
CacheReservationManagerImpl<
    R>::CacheReservationHandle::~CacheReservationHandle() {
  if (incremental_memory_used_ != 0) {
    Status s =
        cache_res_mgr_->ReleaseCacheReservation(incremental_memory_used_);
    s.PermitUncheckedError();
  }
}

template <CacheEntryRole R>
CacheReservationManagerImpl<R>::CacheReservationManagerImpl(
    std::shared_ptr<Cache> cache, bool delayed_decrease)
    : cache_(cache),
      delayed_decrease_(delayed_decrease),
      cache_allocated_size_(0),
      memory_used_(0) {
  assert(cache != nullptr);
}

template <CacheEntryRole R>
CacheReservationManagerImpl<R>::~CacheReservationManagerImpl() {
  for (auto* handle : dummy_handles_) {
    cache_.ReleaseAndEraseIfLastRef(handle);
  }
}

template <CacheEntryRole R>
Status CacheReservationManagerImpl<R>::UpdateCacheReservation(
    std::size_t new_mem_used) {
  const std::size_t previous_memory_used = memory_used_;
  memory_used_ = new_mem_used;
  std::size_t cur_cache_allocated_size =
      cache_allocated_size_.load(std::memory_order_relaxed);
  if (new_mem_used == cur_cache_allocated_size) {
    return Status::OK();
  } else if (new_mem_used > cur_cache_allocated_size) {
    try {
      return IncreaseCacheReservation(new_mem_used);
    } catch (...) {
      // Increase restores every newly acquired pin on exception. Restore the
      // matching logical usage as well, while preserving non-OK Status usage.
      memory_used_ = previous_memory_used;
      throw;
    }
  } else {
    // In delayed decrease mode, we don't decrease cache reservation
    // untill the memory usage is less than 3/4 of what we reserve
    // in the cache.
    // We do this because
    // (1) Dummy entry insertion is expensive in block cache
    // (2) Delayed releasing previously inserted dummy entries can save such
    // expensive dummy entry insertion on memory increase in the near future,
    // which is likely to happen when the memory usage is greater than or equal
    // to 3/4 of what we reserve
    if (delayed_decrease_ && new_mem_used >= cur_cache_allocated_size / 4 * 3) {
      return Status::OK();
    } else {
      Status s = DecreaseCacheReservation(new_mem_used);
      return s;
    }
  }
}

template <CacheEntryRole R>
Status CacheReservationManagerImpl<R>::TryReserveMemory(
    std::size_t incremental_memory_used) {
  if (incremental_memory_used == 0) {
    return Status::OK();
  }
  const std::size_t previous_memory_used = memory_used_;
  if (incremental_memory_used >
      std::numeric_limits<std::size_t>::max() - previous_memory_used) {
    return Status::InvalidArgument("cache reservation usage overflow");
  }
  const std::size_t original_count = dummy_handles_.size();
  const std::size_t original_allocated =
      cache_allocated_size_.load(std::memory_order_relaxed);
  // Existing Update records observed usage even on a non-OK Status. Admission
  // instead restores only its own growth, without trimming older slack.
  Status s =
      UpdateCacheReservation(previous_memory_used + incremental_memory_used);
  if (!s.ok()) {
    RestoreReservation(original_count, original_allocated);
    memory_used_ = previous_memory_used;
  }
  return s;
}

template <CacheEntryRole R>
Status CacheReservationManagerImpl<R>::MakeCacheReservation(
    std::size_t incremental_memory_used,
    std::unique_ptr<CacheReservationManager::CacheReservationHandle>* handle) {
  assert(handle);
  const std::size_t previous_memory_used = GetTotalMemoryUsed();
  if (incremental_memory_used >
      std::numeric_limits<std::size_t>::max() - previous_memory_used) {
    return Status::InvalidArgument("cache reservation usage overflow");
  }
  // Allocate the return owner before charging. An unarmed owner is a no-op
  // during unwinding, so no successful charge can lack a return carrier.
  std::unique_ptr<CacheReservationHandle> pending(new CacheReservationHandle(
      0, std::enable_shared_from_this<
             CacheReservationManagerImpl<R>>::shared_from_this()));
  Status s =
      UpdateCacheReservation(previous_memory_used + incremental_memory_used);
  pending->incremental_memory_used_ = incremental_memory_used;
  *handle = std::move(pending);
  return s;
}

template <CacheEntryRole R>
Status CacheReservationManagerImpl<R>::ReleaseCacheReservation(
    std::size_t incremental_memory_used) {
  assert(GetTotalMemoryUsed() >= incremental_memory_used);
  std::size_t updated_total_mem_used =
      GetTotalMemoryUsed() - incremental_memory_used;
  Status s = UpdateCacheReservation(updated_total_mem_used);
  return s;
}

template <CacheEntryRole R>
Status CacheReservationManagerImpl<R>::IncreaseCacheReservation(
    std::size_t new_mem_used) {
  Status return_status = Status::OK();
  const std::size_t original_count = dummy_handles_.size();
  const std::size_t original_allocated =
      cache_allocated_size_.load(std::memory_order_relaxed);
  try {
    while (new_mem_used >
           cache_allocated_size_.load(std::memory_order_relaxed)) {
      // Keep vector growth geometric, but do it before obtaining the pin.
      // Reserving all requested slots upfront would allocate for an arbitrarily
      // large request even when the cache will reject its first few entries.
      if (dummy_handles_.size() == dummy_handles_.capacity()) {
        const std::size_t capacity = dummy_handles_.capacity();
        const std::size_t maximum = dummy_handles_.max_size();
        const std::size_t next =
            capacity == 0 ? 1
                          : (capacity > maximum / 2 ? maximum : capacity * 2);
        if (next == capacity) {
          return Status::InvalidArgument("cache reservation handle capacity");
        }
        dummy_handles_.reserve(next);
      }
      Cache::Handle* handle = nullptr;
      return_status =
          cache_.Insert(GetNextCacheKey(), kSizeDummyEntry, &handle);
      if (!return_status.ok()) {
        return return_status;
      }
      dummy_handles_.push_back(handle);  // Capacity is already available.
      cache_allocated_size_ += kSizeDummyEntry;
    }
  } catch (...) {
    // Remove only this growth attempt's pins, including a partial multi-entry
    // increase. Older reservations and delayed-decrease slack stay intact.
    RestoreReservation(original_count, original_allocated);
    throw;
  }
  return return_status;
}

template <CacheEntryRole R>
void CacheReservationManagerImpl<R>::RestoreReservation(
    std::size_t handle_count, std::size_t allocated) {
  while (dummy_handles_.size() > handle_count) {
    cache_.ReleaseAndEraseIfLastRef(dummy_handles_.back());
    dummy_handles_.pop_back();
  }
  cache_allocated_size_.store(allocated, std::memory_order_relaxed);
}

template <CacheEntryRole R>
Status CacheReservationManagerImpl<R>::DecreaseCacheReservation(
    std::size_t new_mem_used) {
  Status return_status = Status::OK();

  // Decrease to the smallest multiple of kSizeDummyEntry that is greater than
  // or equal to new_mem_used. Guard the subtraction first to avoid unsigned
  // underflow, without adding a chunk to a potentially very large usage.
  while (cache_allocated_size_.load(std::memory_order_relaxed) >=
             kSizeDummyEntry &&
         new_mem_used <= cache_allocated_size_.load(std::memory_order_relaxed) -
                             kSizeDummyEntry) {
    assert(!dummy_handles_.empty());
    auto* handle = dummy_handles_.back();
    cache_.ReleaseAndEraseIfLastRef(handle);
    dummy_handles_.pop_back();
    cache_allocated_size_ -= kSizeDummyEntry;
  }
  return return_status;
}

template <CacheEntryRole R>
std::size_t CacheReservationManagerImpl<R>::GetTotalReservedCacheSize() {
  return cache_allocated_size_.load(std::memory_order_relaxed);
}

template <CacheEntryRole R>
std::size_t CacheReservationManagerImpl<R>::GetTotalMemoryUsed() {
  return memory_used_;
}

template <CacheEntryRole R>
Slice CacheReservationManagerImpl<R>::GetNextCacheKey() {
  // Calling this function will have the side-effect of changing the
  // underlying cache_key_ that is shared among other keys generated from this
  // fucntion. Therefore please make sure the previous keys are saved/copied
  // before calling this function.
  cache_key_ = CacheKey::CreateUniqueForCacheLifetime(cache_.get());
  return cache_key_.AsSlice();
}

template <CacheEntryRole R>
const Cache::CacheItemHelper*
CacheReservationManagerImpl<R>::TEST_GetCacheItemHelperForRole() {
  return CacheInterface::GetHelper();
}

template class CacheReservationManagerImpl<
    CacheEntryRole::kBlockBasedTableReader>;
template class CacheReservationManagerImpl<
    CacheEntryRole::kCompressionDictionaryBuildingBuffer>;
template class CacheReservationManagerImpl<CacheEntryRole::kFilterConstruction>;
template class CacheReservationManagerImpl<CacheEntryRole::kMisc>;
template class CacheReservationManagerImpl<CacheEntryRole::kWriteBuffer>;
template class CacheReservationManagerImpl<CacheEntryRole::kFileMetadata>;
template class CacheReservationManagerImpl<CacheEntryRole::kBlobCache>;
}  // namespace ROCKSDB_NAMESPACE
