#pragma once
#include <cstdint>

namespace duckdb::rocks_storage::migration {
struct NativeResourceOptions {
  std::uint64_t cache_bytes = 64ULL << 20;
  std::uint64_t write_buffer_bytes = 64ULL << 20;  // soft flush/stall threshold
  std::uint64_t write_headroom_bytes =
      128ULL << 20;  // admitted native-write expansion (aggregate in concurrent mode)
  std::uint64_t maintenance_write_headroom_bytes = 1ULL << 30; // on-demand host expansion cap
  std::uint64_t iterator_reserved_bytes = 16ULL
                                          << 20;  // estimate, not hard byte cap
  std::uint32_t max_iterators = 64;
  std::uint32_t merge_lanes = 1;  // each lane provisions the v4 1GiB capability
  std::uint64_t io_bytes_per_second = 128ULL << 20;
  std::uint64_t pending_tablet_soft_bytes = 512ULL << 20;
  std::uint64_t pending_tablet_hard_bytes = 1ULL << 30;
  std::uint64_t pending_tablet_resume_bytes = 256ULL << 20;
  std::uint64_t pending_node_soft_bytes = 4ULL << 30;
  std::uint64_t pending_node_hard_bytes = 8ULL << 30;
  std::uint64_t pending_node_resume_bytes = 2ULL << 30;
  std::uint32_t memory_soft_percent = 70;
  std::uint32_t memory_hard_percent = 90;
  std::uint32_t memory_resume_percent = 50;
  std::uint32_t disk_soft_free_percent = 20;
  std::uint32_t disk_hard_free_percent = 10;
  std::uint32_t disk_resume_free_percent = 25;
  // Fixed node Env pools; each DB's limits must fit the corresponding pool.
  std::uint32_t background_flush_threads = 1;
  std::uint32_t background_compaction_threads = 1;
  std::uint32_t max_background_flushes_per_db = 1;
  std::uint32_t max_background_compactions_per_db = 1;
};
}
