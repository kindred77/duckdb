#pragma once

#include "duckdb/common/bit_utils.hpp"
#include "duckdb/common/types.hpp"

namespace duckdb {

// Only the rank order matters. The full keys break ties inside every selected bucket.
struct TopNBucket {
	static constexpr idx_t TINY_COUNT = 256;
	static constexpr idx_t HALF_COUNT = 26 * 64;
	static constexpr idx_t INTEGER_COUNT = 2 * HALF_COUNT;

	static bool Supports(const LogicalType &type) {
		return type == LogicalType::TINYINT || type == LogicalType::INTEGER;
	}

	static idx_t Rank(int8_t value) {
		return idx_t(int32_t(value) + 128);
	}

	static idx_t Rank(int32_t value) {
		// Keep seven significant bits. Each doubling adds 64 ranks per sign.
		const auto magnitude = value < 0 ? uint32_t(-(value + 1)) : uint32_t(value);
		const auto shift = magnitude < 128 ? 0 : 25 - CountZeros<uint32_t>::Leading(magnitude);
		const auto prefix = 64 * shift + (magnitude >> shift);
		return value < 0 ? HALF_COUNT - 1 - prefix : HALF_COUNT + prefix;
	}
};
} // namespace duckdb
