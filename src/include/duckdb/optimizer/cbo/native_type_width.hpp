#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/vector.hpp"
#include <functional>

namespace duckdb {

//! The caller keeps the type tree alive until the current width has been emitted.
struct NativeTypeWidthWalk {
	double Run(const LogicalType &root, bool &variable, const std::function<void()> &checkpoint, idx_t depth = 0);

	double VectorBytes(const LogicalType &root, const std::function<void()> &checkpoint);

private:
	double Measure(const LogicalType &root, bool &variable, const std::function<void()> &checkpoint, idx_t depth,
	               bool vector_storage);

	struct Frame {
		reference<const LogicalType> type;
		idx_t child;
		double width;
	};
	vector<Frame> parents;
};

} // namespace duckdb
