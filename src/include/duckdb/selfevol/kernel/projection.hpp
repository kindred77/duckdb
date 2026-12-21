#pragma once

#include "duckdb/common/types/value.hpp"
#include <optional>

namespace duckdb {
class DataChunk;
class Vector;
struct SelectionVector;
namespace selfevol {
class Program;

//! Only computed values cross this boundary. Reference columns remain owned by the host.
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
