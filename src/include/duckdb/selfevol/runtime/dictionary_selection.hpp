#pragma once
#include "duckdb/selfevol/kernel/sparse_selection.hpp"
namespace duckdb {
class Vector;
class TableFilterCache;
struct ExpressionFilterExecutor;
namespace selfevol {

struct FilterWork;
DUCKDB_API unique_ptr<TableFilterCache> ObserveScanCache(ExpressionFilterExecutor &executor, Vector &values,
                                                         idx_t count, shared_ptr<FilterWork> work);
unique_ptr<TableFilterCache> CreateScanCache(ExpressionFilterExecutor &executor, Vector &values, idx_t count);

} // namespace selfevol
} // namespace duckdb
