#include "position_set_codec.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
namespace duckdb::rocks_storage::migration {
static_assert(std::endian::native == std::endian::little);
namespace {
template <class T>
T Load(const char* p) {
  T v;
  std::memcpy(&v, p, sizeof(v));
  return v;
}
Error Corrupt() {
  return {ErrorCode::kCorruption, "invalid portable position set"};
}
Error Capacity() {
  return {ErrorCode::kCapacityExceeded,
          "position set operation exceeds configured resources"};
}
}  // namespace
bool CanAdmitPositionSetChain(const PositionSetResourceUsage& u,
                              std::uint64_t bytes, std::uint64_t count,
                              const PositionSetResourceLimits& l) {
  if (l.max_decoded_bytes < 1024 || bytes > l.max_input_bytes ||
      u.containers > (l.max_decoded_bytes / 8) / 8192)
    return false;
  const auto containers = u.containers * 8192;
  if (u.decoded_bytes > l.max_decoded_bytes / 8 - containers ||
      u.decoded_bytes + containers > l.max_decoded_bytes / 8 - 128)
    return false;
  const auto memory = (128 + u.decoded_bytes + containers) * 8;
  if (u.work_units > l.max_work_units ||
      (count && memory > (l.max_work_units - u.work_units) / count))
    return false;
  // Re-encoded partial unions cannot exceed original encoded bytes plus the
  // conversion allowance; reserve output independently of allocator scratch.
  if (u.decoded_bytes > l.max_output_bytes ||
      containers > l.max_output_bytes - u.decoded_bytes ||
      l.max_output_bytes - u.decoded_bytes - containers < 144)
    return false;
  return true;
}
bool AddPositionSetChainInput(PositionSetResourceUsage& u, std::uint64_t& bytes,
                              std::uint64_t& count,
                              const PositionSetResourceUsage& n,
                              std::uint64_t next_bytes,
                              const PositionSetResourceLimits& l) {
  constexpr auto max = std::numeric_limits<std::uint64_t>::max();
  if (count == max || next_bytes > max - bytes ||
      n.decoded_bytes > max - u.decoded_bytes ||
      n.work_units > max - u.work_units || n.containers > max - u.containers)
    return false;
  PositionSetResourceUsage sum{u.decoded_bytes + n.decoded_bytes,
                               u.work_units + n.work_units,
                               u.containers + n.containers};
  if (!CanAdmitPositionSetChain(sum, bytes + next_bytes, count + 1, l))
    return false;
  u = sum;
  bytes += next_bytes;
  ++count;
  return true;
}
bool CanPersistPositionSetChain(const PositionSetResourceUsage& u,
                                std::uint64_t bytes, std::uint64_t count,
                                const PositionSetResourceLimits& l) {
  // Union cannot introduce a new high key. A partial union may convert small
  // arrays/runs into bitsets, so reserve 8192 bytes per original container;
  // portable re-encoding and subsequent decoding require another factor two.
  // Fixed per-input overhead also covers PartialMerge's temporary Slice list.
  constexpr auto max = std::numeric_limits<std::uint64_t>::max();
  if (u.containers > max / 8192 || u.decoded_bytes > max - u.containers * 8192)
    return false;
  auto expanded = u.decoded_bytes + u.containers * 8192;
  if (expanded > max / 2) return false;
  expanded *= 2;
  PositionSetResourceUsage regrouped{expanded, expanded, u.containers};
  return CanAdmitPositionSetChain(regrouped, std::max(bytes, expanded), count,
                                  l);
}
Result<PositionSetResourceUsage> InspectPositionSet(
    std::string_view p, std::uint32_t bound,
    const PositionSetResourceLimits& limits) {
  if (p.size() > limits.max_input_bytes) return Capacity();
  if (p.size() < 4) return Corrupt();
  auto cookie = Load<std::uint32_t>(p.data());
  const bool runs = (cookie & 65535) == 12347;
  if (!runs && cookie != 12346) return Corrupt();
  if (!runs && p.size() < 8) return Corrupt();
  const std::uint32_t n =
      runs ? (cookie >> 16) + 1 : Load<std::uint32_t>(p.data() + 4);
  if (n > 65536) return Corrupt();
  const std::size_t run_at = runs ? 4 : 8;
  const std::size_t keys_at = run_at + (runs ? (n + 7) / 8 : 0);
  const bool offsets = !runs || n >= 4;
  const std::size_t offsets_at = keys_at + n * 4;
  std::size_t at = offsets_at + (offsets ? n * 4 : 0);
  if (at > p.size()) return Corrupt();
  // CRoaring 4.3.5 ra_init_with_capacity: pointer/key/type array; allow
  // conservative fixed overhead for bitmap/container objects and alignment.
  PositionSetResourceUsage usage{128 + std::uint64_t(n) * 64, n, n};
  if (usage.decoded_bytes > limits.max_decoded_bytes ||
      usage.work_units > limits.max_work_units)
    return Capacity();
  std::uint32_t prior_key = 0;
  for (std::uint32_t i = 0; i < n; ++i) {
    const auto key = Load<std::uint16_t>(p.data() + keys_at + i * 4);
    const auto card =
        std::uint32_t(Load<std::uint16_t>(p.data() + keys_at + i * 4 + 2)) + 1;
    if ((i && key <= prior_key) || (std::uint64_t(key) << 16) >= bound)
      return Corrupt();
    prior_key = key;
    if (offsets && Load<std::uint32_t>(p.data() + offsets_at + i * 4) != at)
      return Corrupt();
    const bool run = runs && (static_cast<unsigned char>(p[run_at + i / 8]) &
                              (1u << (i % 8)));
    std::uint64_t count = card;
    std::size_t bytes = card > 4096 ? 8192 : card * 2;
    if (run) {
      if (p.size() - at < 2) return Corrupt();
      count = Load<std::uint16_t>(p.data() + at);
      at += 2;
      bytes = static_cast<std::size_t>(count) * 4;
      if (!count) return Corrupt();
    } else if (card > 4096)
      count = 1024;
    if (bytes > p.size() - at) return Corrupt();
    // run read grows once from capacity zero; array uses exact cardinality;
    // bitset allocates 8192 bytes. Double payload covers realloc transient.
    usage.decoded_bytes += 2 * bytes;
    usage.work_units += count;
    if (usage.decoded_bytes > limits.max_decoded_bytes ||
        usage.work_units > limits.max_work_units)
      return Capacity();
    std::uint32_t last = 0;
    std::uint64_t actual_card = 0;
    if (run) {
      for (std::uint64_t j = 0; j < count; ++j) {
        const auto start = Load<std::uint16_t>(p.data() + at + j * 4);
        const auto end = std::uint32_t(start) +
                         Load<std::uint16_t>(p.data() + at + j * 4 + 2);
        if (end > 65535 || (j && start <= last + 1)) return Corrupt();
        actual_card += end - start + 1;
        last = end;
      }
    } else if (card > 4096) {
      for (std::size_t j = 0; j < 1024; ++j) {
        auto word = Load<std::uint64_t>(p.data() + at + j * 8);
        actual_card += std::popcount(word);
        if (word)
          last =
              static_cast<std::uint32_t>(j * 64 + 63 - std::countl_zero(word));
      }
    } else {
      for (std::uint32_t j = 0; j < card; ++j) {
        auto v = Load<std::uint16_t>(p.data() + at + j * 2);
        if (j && v <= last) return Corrupt();
        last = v;
      }
      actual_card = card;
    }
    if (actual_card != card || (std::uint64_t(key) * 65536 + last) >= bound)
      return Corrupt();
    at += bytes;
  }
  if (at != p.size()) return Corrupt();
  return usage;
}
std::string EncodePositionSet(const roaring::Roaring& positions) {
  auto encoded = positions;
  encoded.runOptimize();
  // Per-container savings may be offset by the portable run-marker header.
  // Keep the original representation when it has the smaller total encoding.
  const auto& selected = encoded.getSizeInBytes() <= positions.getSizeInBytes()
                             ? encoded
                             : positions;
  std::string payload(selected.getSizeInBytes(), '\0');
  selected.write(payload.data());
  return payload;
}
Result<roaring::Roaring> DecodePositionSet(
    std::string_view payload, std::uint32_t row_bound,
    const PositionSetResourceLimits& limits) {
  auto inspected = InspectPositionSet(payload, row_bound, limits);
  if (!inspected.ok()) return inspected.error();
  auto* decoded = roaring::api::roaring_bitmap_portable_deserialize_safe(
      payload.data(), payload.size());
  if (!decoded) return Corrupt();
  roaring::Roaring deleted(decoded);
  const char* reason = nullptr;
  if (!roaring::api::roaring_bitmap_internal_validate(&deleted.roaring,
                                                      &reason))
    return Corrupt();
  return deleted;
}
}  // namespace duckdb::rocks_storage::migration
