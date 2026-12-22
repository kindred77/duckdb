#pragma once
#include <array>
#include "duckdb/selfevol/kernel/jit_page_budget.hpp"
#include "duckdb/selfevol/kernel/projection.hpp"
#include "duckdb/selfevol/program/projection_program.hpp"

namespace duckdb {
namespace selfevol {
class CompiledProjection : public ProjectionKernel {
public:
	virtual bool Measure(const DataChunk &input, const vector<idx_t> &slots, Vector &result,
	                     ProjectionDiagnostic &diagnostic) const = 0;
};

shared_ptr<const CompiledProjection> CompileProjection(Program program, shared_ptr<JitPageBudget> pages = nullptr);
} // namespace selfevol
} // namespace duckdb
