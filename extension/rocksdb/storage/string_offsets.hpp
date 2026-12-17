#pragma once

#include "duckdb/common/helper.hpp"

namespace duckdb {
namespace rocks_storage {

// Callers check the table length and both endpoints before checking the interior.
inline bool StringOffsetsOrdered(const_data_ptr_t offsets, idx_t count) {
	uint32_t invalid = 0;
	for (idx_t i = 0; i < count; ++i) {
		const auto entry = offsets + i * sizeof(uint32_t);
		invalid |= LoadLE<uint32_t>(entry) > LoadLE<uint32_t>(entry + sizeof(uint32_t));
	}
	return !invalid;
}

} // namespace rocks_storage
} // namespace duckdb
