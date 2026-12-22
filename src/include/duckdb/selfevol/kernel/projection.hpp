#pragma once

#include "duckdb/common/types/value.hpp"
#include <array>
#include <optional>

namespace duckdb {
class DataChunk;
class Vector;
struct SelectionVector;
namespace selfevol {
class Program;

//! Only computed values cross this boundary. Reference columns remain owned by the host.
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

class ProjectionKernel {
public:
	virtual ~ProjectionKernel() = default;
	virtual const Program &Graph() const = 0;
	virtual std::optional<idx_t> TryResidual(const DataChunk &, const vector<idx_t> &, const vector<Value> &,
	                                         SelectionVector &) const {
		return std::nullopt;
	}
	//! A refusal must leave the output untouched.
	virtual bool MapPayload(const Vector &, const Vector &, Vector &) const {
		return false;
	}
	virtual bool TryProjectBatch(const DataChunk &input, const vector<idx_t> &slots, const vector<Value> &constants,
	                             const vector<reference<Vector>> &outputs) const {
		return constants.empty() && outputs.size() == 1 && TryProject(input, slots, outputs[0].get());
	}
	virtual bool TryProject(const DataChunk &input, const vector<idx_t> &slots, Vector &result) const = 0;
};

} // namespace selfevol
} // namespace duckdb
