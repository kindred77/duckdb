//  Copyright (c) Meta Platforms, Inc. and affiliates.
//  This source code is licensed under both the GPLv2 (found in the
//  COPYING file in the root directory) and Apache 2.0 License
//  (found in the LICENSE.Apache file in the root directory).
#pragma once

#include <array>
#include <memory>

#include "rocksdb/env.h"

namespace ROCKSDB_NAMESPACE {

class MemoryAllocator;

// Own fixed Schedule pools while retaining target for file, clock and other
// Env operations. SetBackgroundThreads/IncBackgroundThreadsIfNeeded cannot
// resize these pools. The backend cannot be reconfigured. A zero limit
// disables that priority: Schedule throws
// std::invalid_argument before enqueueing work for a disabled/invalid priority.
// StartThread/WaitForJoin remain target operations, outside these pool limits.
//
// All limits must be nonnegative. Construction failures preserve *result and
// join any workers already started. Clients must close DBs and complete any
// cross-pool dependencies before destruction, outside this Env's workers.
// Destruction joins its own workers; it is not a cross-pool graph scheduler.
Status NewFixedThreadPoolEnv(const std::shared_ptr<Env>& target,
                             const std::array<int, Env::TOTAL>& limits,
                             std::unique_ptr<Env>* result);

// Share allocator across all priorities for actual queue-state, job-block and
// deque requests. It must be thread-safe, return suitably aligned storage or
// throw std::bad_alloc, and never reenter these pools. Deallocate must not throw.
// Allocation failure occurs before ownership handoff and propagates to the
// caller; it does not silently discard work or invoke the unschedule callback.
// This excludes worker stacks/metadata, Env/Impl objects and user-owned argument
// or std::function capture storage. Detached cancellation slots retain the
// allocator even after the Env is retired. Null preserves ordinary allocation.
Status NewFixedThreadPoolEnv(const std::shared_ptr<Env>& target,
                             const std::array<int, Env::TOTAL>& limits,
                             const std::shared_ptr<MemoryAllocator>& allocator,
                             std::unique_ptr<Env>* result);

}  // namespace ROCKSDB_NAMESPACE
