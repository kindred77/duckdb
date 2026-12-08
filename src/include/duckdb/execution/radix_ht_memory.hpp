//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/radix_ht_memory.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/typedefs.hpp"

namespace duckdb {

//! Native radix aggregate memory policy without execution or reservation state.
struct RadixHTMemoryConfig {
	RadixHTMemoryConfig(idx_t row_width, bool all_constant, bool state_export, idx_t threads, idx_t memory_limit,
	                    idx_t block_alloc_size);

	idx_t SinkCapacity() const;
	static idx_t InitialSinkRadixBits(idx_t threads);
	idx_t PartitioningBytesPerPartition() const;
	idx_t ExternalRadixBits(idx_t reservation, bool dynamic) const;
	idx_t MaximumSinkRadixBits() const;
	idx_t MinimumReservation(idx_t radix_bits, idx_t sink_capacity) const;
	idx_t MinimumReservation(idx_t radix_bits, idx_t sink_capacity, idx_t tuple_count) const;
	idx_t RequiredSinkReservation(idx_t minimum_reservation) const;

	const idx_t row_width;
	const bool all_constant;
	const bool state_export;
	const idx_t threads;
	const idx_t memory_limit;
	const idx_t block_alloc_size;

	static constexpr idx_t MAXIMUM_INITIAL_SINK_RADIX_BITS = 4;
	static constexpr idx_t MAXIMUM_FINAL_SINK_RADIX_BITS = 8;
	static constexpr idx_t GROW_STRATEGY_THREAD_THRESHOLD = 2;

private:
	static constexpr idx_t ROW_WIDTH_THRESHOLD_ONE = 32;
	static constexpr idx_t ROW_WIDTH_THRESHOLD_TWO = 64;
};

} // namespace duckdb
