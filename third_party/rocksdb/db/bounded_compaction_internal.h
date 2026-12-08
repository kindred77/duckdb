// YihuDB: shared implementation for public value planning and atomic native
// CompactFiles. All functions require impl's DB mutex held by the caller.
#pragma once
#include "rocksdb/bounded_compaction.h"
#include <limits>

namespace ROCKSDB_NAMESPACE {
class DBImpl;
class ColumnFamilyData;
class Version;

// Shared checked accumulator used by the native metadata preflight. Exposed
// only in this internal header so boundary tests need not allocate huge keys.
inline bool AddBoundedCompactionMetadataBytes(uint64_t* total, uint64_t size,
                                             uint64_t copies = 1) {
  if (copies && size > (std::numeric_limits<uint64_t>::max() - *total) / copies)
    return false;
  *total += size * copies;
  return true;
}

Status EstimateBoundedCompactionMetadataBytesLocked(
    DBImpl* impl, ColumnFamilyData* cfd, Version* version, uint64_t* bytes);
Status PlanBoundedCompactionLocked(
    DBImpl* impl, ColumnFamilyData* cfd, Version* version,
    uint64_t after_seed, uint64_t initial_max, uint64_t max_input_bytes,
    BoundedCompactionPlan* plan, BoundedCompactionPurpose purpose);
}  // namespace ROCKSDB_NAMESPACE
