#pragma once
#include "duckdb/selfevol/compiler/jit_page_budget.hpp"
#include "duckdb/selfevol/runtime/projection_experiment.hpp"

namespace duckdb {
namespace selfevol {
struct ProjectionDiagnostic {
	uint64_t adapt_ns = 0;
	uint64_t validity_ns = 0;
	uint64_t compute_store_ns = 0;
};

class CompiledProjection : public ProjectionKernel {
public:
	virtual bool Measure(const DataChunk &input, const vector<idx_t> &slots, Vector &result,
	                     ProjectionDiagnostic &diagnostic) const = 0;
};

shared_ptr<const CompiledProjection> CompileProjection(Program program, shared_ptr<JitPageBudget> pages = nullptr);
} // namespace selfevol
} // namespace duckdb
