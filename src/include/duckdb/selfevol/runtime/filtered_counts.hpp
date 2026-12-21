#pragma once

#include "duckdb/common/bit_utils.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"

namespace duckdb {
namespace selfevol {

//! Up to eight COUNT(*) FILTER predicates share a byte per row. Check all columns before writing.
inline bool TryUpdateFilteredCounts(const Vector &addresses, const DataChunk &payload,
                                    const vector<idx_t> &count_filters, const unsafe_vector<idx_t> &filter,
                                    idx_t count) {
	if (filter.size() > 8 || count_filters.empty() || count_filters.size() != filter.size() || !count ||
	    count > STANDARD_VECTOR_SIZE || addresses.GetType() != LogicalType::POINTER || addresses.size() < count ||
	    payload.size() != count) {
		return false;
	}
	uint8_t masks[STANDARD_VECTOR_SIZE] = {};
	for (idx_t k = 0; k < filter.size(); k++) {
		auto col = count_filters[k];
		if (filter[k] != k || col >= payload.ColumnCount() || payload.data[col].GetType() != LogicalType::BOOLEAN ||
		    payload.data[col].size() != count) {
			return false;
		}
		auto values = payload.data[col].Values<bool>();
		if (values.CanHaveNull()) {
			for (idx_t j = 0; j < count; j++) {
				masks[j] |= uint8_t((values[j].IsValid() && values[j].GetValue()) << k);
			}
		} else {
			for (idx_t j = 0; j < count; j++) {
				masks[j] |= uint8_t(values[j].GetValue() << k);
			}
		}
	}
	auto addr = addresses.Values<uintptr_t>();
	if (addr.CanHaveNull()) {
		for (idx_t j = 0; j < count; j++) {
			if (!addr[j].IsValid()) {
				return false;
			}
		}
	}
	// Commit begins here. Group addresses belong to the host hash table.
	for (idx_t j = 0; j < count; j++) {
		auto bits = uint32_t(masks[j]);
		while (bits) {
			auto k = CountZeros<uint64_t>::Trailing(bits);
			auto slot = reinterpret_cast<data_ptr_t>(addr[j].GetValue()) + k * sizeof(uint64_t);
			Store<uint64_t>(Load<uint64_t>(slot) + 1, slot);
			bits &= bits - 1;
		}
	}
	return true;
}

} // namespace selfevol
} // namespace duckdb
