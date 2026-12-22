#pragma once
#include "duckdb/common/types/selection_vector.hpp"
#include <array>
namespace duckdb {
namespace selfevol {
//! Dictionary positions are local to a cache, never part of a compiled version.
struct SparseSelection {
	static constexpr idx_t CAPACITY = 4;
	std::array<sel_t, CAPACITY> keys {};
	DUCKDB_API static bool Available();
	DUCKDB_API idx_t Select(const SelectionVector &values, SelectionVector &result, idx_t count) const;
};
} // namespace selfevol
} // namespace duckdb
