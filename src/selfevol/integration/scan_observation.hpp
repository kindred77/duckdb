#pragma once
#include "duckdb/common/common.hpp"

namespace duckdb {
struct ExpressionFilterState;
namespace selfevol {
struct FilterWork;
void ObserveScanSelection(ExpressionFilterState &state, shared_ptr<FilterWork> work, bool dictionary);
} // namespace selfevol
} // namespace duckdb
