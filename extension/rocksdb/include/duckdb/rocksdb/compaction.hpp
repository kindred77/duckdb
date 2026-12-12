#pragma once

#include <cstdint>
#include <stop_token>
#include <optional>

namespace duckdb::rocks_storage {

enum class CompactionMode { kAutomatic, kRewriteRows };
struct CompactionOptions {
  CompactionMode mode = CompactionMode::kAutomatic;
  std::uint64_t max_input_bytes = 2ULL << 30;
  std::uint32_t max_groups = 1;
  std::uint32_t rewrite_batch_rows = 1024;
  std::uint64_t max_write_batch_bytes = 128ULL * 1024 * 1024;
  std::uint64_t max_workspace_bytes = 1ULL << 30;
  std::uint64_t max_output_bytes = 2ULL << 30;
  std::uint32_t max_groups_examined = 64;
  // Unset preserves the original caller's shared discovery/inspection bound.
  std::optional<std::uint32_t> max_file_groups_examined;
  std::uint32_t after_group_id = 0;
  std::uint32_t through_group_id = UINT32_MAX;
  std::stop_token stop_token;
};
struct CompactionStats {
  std::uint64_t groups_compacted = 0;
  std::uint64_t groups_retired = 0;
  std::uint64_t column_folds = 0;
  std::uint64_t row_rewrites = 0;
  std::uint64_t input_rows = 0;
  std::uint64_t output_rows = 0;
  std::uint64_t groups_examined = 0;
  std::uint32_t next_group_id = 0;
  bool has_more = false;
  std::uint32_t through_group_id = 0;
  std::uint64_t input_bytes = 0;
};

} // namespace duckdb::rocks_storage
