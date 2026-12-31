#pragma once

#include "duckdb/optimizer/cbo/cost/cost_model.hpp"

namespace duckdb {
namespace cbo {

// Count rows and chunks large enough for clustered aggregation before runtime backoff.
CostBatchWork ClusteredBatchWork(const CostPipelineLayout::BatchRun &run, double rows);

} // namespace cbo
} // namespace duckdb
