#pragma once
#include <roaring/roaring.hh>
#include <string_view>

#include "migration_result.hpp"
namespace duckdb::rocks_storage::migration {
// Deterministic per-operation limits, not a shared admission pool. Callers must
// use the same configuration when accepting writes and reading persisted data.
struct PositionSetResourceLimits {
  std::uint64_t max_input_bytes = 1ull << 30;
  std::uint64_t max_decoded_bytes = 1ull << 30;
  std::uint64_t max_work_units = 1ull << 34;
  std::uint64_t max_output_bytes = 1ull << 30;
};
struct PositionSetResourceUsage {
  std::uint64_t decoded_bytes = 0;
  std::uint64_t work_units = 0;
  std::uint64_t containers = 0;
};
// Shared writer/callback admission. Aggregate includes every baseline/operand.
// Monotonic upper bound also covers partial merges of any contiguous subset.
bool CanAdmitPositionSetChain(const PositionSetResourceUsage& aggregate,
                              std::uint64_t input_bytes,
                              std::uint64_t input_count,
                              const PositionSetResourceLimits& limits = {});
bool AddPositionSetChainInput(PositionSetResourceUsage& aggregate,
                              std::uint64_t& input_bytes,
                              std::uint64_t& input_count,
                              const PositionSetResourceUsage& next,
                              std::uint64_t next_bytes,
                              const PositionSetResourceLimits& limits = {});
// Stronger admission for a chain that RocksDB may partially merge/re-encode.
// Writer materializes a full baseline instead when this returns false.
bool CanPersistPositionSetChain(const PositionSetResourceUsage& aggregate,
                                std::uint64_t input_bytes,
                                std::uint64_t input_count,
                                const PositionSetResourceLimits& limits = {});
// Does not allocate container storage or call CRoaring's deserializer.
Result<PositionSetResourceUsage> InspectPositionSet(
    std::string_view payload, std::uint32_t row_bound,
    const PositionSetResourceLimits& limits = {});
std::string EncodePositionSet(const roaring::Roaring& positions);
Result<roaring::Roaring> DecodePositionSet(
    std::string_view payload, std::uint32_t row_bound,
    const PositionSetResourceLimits& limits = {});
}  // namespace duckdb::rocks_storage::migration
