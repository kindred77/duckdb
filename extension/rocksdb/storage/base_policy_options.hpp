#pragma once

#include "duckdb/rocksdb/storage_domain.hpp"
#include <array>

namespace duckdb {
namespace rocks_storage {
namespace domain_detail {

struct BasePolicyOption {
	const char *name;
	uint64_t BaseStoragePolicy::*value;
	std::optional<uint64_t> BaseStorageOverrides::*override;
};

// Order is the presence-mask bit order in the persisted table policy.
static constexpr std::array<BasePolicyOption, 10> BASE_POLICY_OPTIONS {{
    {"base_l0_target_bytes", &BaseStoragePolicy::l0_target_bytes, &BaseStorageOverrides::l0_target_bytes},
    {"base_l0_max_bytes", &BaseStoragePolicy::l0_max_bytes, &BaseStorageOverrides::l0_max_bytes},
    {"base_l1_target_bytes", &BaseStoragePolicy::l1_target_bytes, &BaseStorageOverrides::l1_target_bytes},
    {"base_l1_max_bytes", &BaseStoragePolicy::l1_max_bytes, &BaseStorageOverrides::l1_max_bytes},
    {"base_flush_wait_ms", &BaseStoragePolicy::flush_wait_ms, &BaseStorageOverrides::flush_wait_ms},
    {"base_l0_merge_wait_ms", &BaseStoragePolicy::l0_merge_wait_ms, &BaseStorageOverrides::l0_merge_wait_ms},
    {"base_l0_merge_min_bytes", &BaseStoragePolicy::l0_merge_min_bytes, &BaseStorageOverrides::l0_merge_min_bytes},
    {"base_fragmentation_percent", &BaseStoragePolicy::fragmentation_percent,
     &BaseStorageOverrides::fragmentation_percent},
    {"base_fragmentation_min_bytes", &BaseStoragePolicy::fragmentation_min_bytes,
     &BaseStorageOverrides::fragmentation_min_bytes},
    {"base_max_files", &BaseStoragePolicy::max_files, &BaseStorageOverrides::max_files},
}};

} // namespace domain_detail
} // namespace rocks_storage
} // namespace duckdb
