#pragma once
#include "duckdb/common/common.hpp"
#include "duckdb/selfevol/kernel/filter.hpp"

namespace duckdb {
struct ExpressionFilterState;
namespace selfevol {
void InstallScanSelection(ExpressionFilterState &state, unique_ptr<FilterKernel> code);
} // namespace selfevol
} // namespace duckdb
