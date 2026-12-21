#pragma once
#include <array>
#include "duckdb/selfevol/kernel/jit_page_budget.hpp"
#include "duckdb/selfevol/kernel/projection.hpp"
#include "duckdb/selfevol/program/projection_program.hpp"

namespace duckdb {
namespace selfevol {
struct ProjectionCalibration {
	double native_ns = 0;
	double fixed_ns = 0;
};

struct ProjectionDiagnostic {
	//! Flat and indexed inputs, each with and without a validity mask.
	std::array<ProjectionCalibration, 4> calibration {};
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
