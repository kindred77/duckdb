#pragma once
#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include <atomic>

namespace duckdb {
namespace selfevol {
namespace test_hooks {
DUCKDB_API void PrepareCBOInputs(ClientContext &context, bool enable, bool normalize = false);
DUCKDB_API void EnableResidualBatch(ClientContext &context, shared_ptr<std::atomic<idx_t>> rows);
DUCKDB_API void EnableFusion(ClientContext &context, FusionMode mode);
} // namespace test_hooks
} // namespace selfevol
} // namespace duckdb
