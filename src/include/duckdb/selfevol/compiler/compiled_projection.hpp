#pragma once
#include "duckdb/selfevol/runtime/projection_experiment.hpp"

namespace duckdb {
namespace selfevol {
shared_ptr<const ProjectionKernel> CompileProjection(Program program);
} // namespace selfevol
} // namespace duckdb
