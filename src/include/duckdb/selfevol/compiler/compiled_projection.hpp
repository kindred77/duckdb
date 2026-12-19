#pragma once
#include "duckdb/selfevol/compiler/jit_page_budget.hpp"
#include "duckdb/selfevol/runtime/projection_experiment.hpp"

namespace duckdb {
namespace selfevol {
shared_ptr<const ProjectionKernel> CompileProjection(Program program, shared_ptr<JitPageBudget> pages = nullptr);
} // namespace selfevol
} // namespace duckdb
