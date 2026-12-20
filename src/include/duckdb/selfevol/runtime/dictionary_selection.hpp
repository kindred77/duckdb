#pragma once

#include "duckdb/common/types/selection_vector.hpp"
#include <array>

namespace duckdb {
class Vector;
class TableFilterCache;
struct ExpressionFilterExecutor;
namespace selfevol {

//! Dictionary positions are local to a cache, never part of a compiled version.
struct SparseSelection {
	static constexpr idx_t CAPACITY = 4;
	std::array<sel_t, CAPACITY> keys {};
	DUCKDB_API static bool Available();
	DUCKDB_API idx_t Select(const SelectionVector &values, SelectionVector &result, idx_t count) const;
};
struct FilterWork;
DUCKDB_API unique_ptr<TableFilterCache> ObserveScanCache(ExpressionFilterExecutor &executor, Vector &values,
                                                         idx_t count, shared_ptr<FilterWork> work);
unique_ptr<TableFilterCache> CreateScanCache(ExpressionFilterExecutor &executor, Vector &values, idx_t count);

} // namespace selfevol
} // namespace duckdb
