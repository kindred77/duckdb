#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {
class LogicalProjection;

//! The reader supplies the input type only for a reference to the same position.
template <class INPUT_TYPE>
bool CanOmitNativeProjection(const vector<LogicalType> &output_types, idx_t input_count, INPUT_TYPE read_input_type) {
	if (output_types.size() != input_count) {
		return false;
	}
	for (idx_t i = 0; i < input_count; i++) {
		auto input_type = read_input_type(i);
		if (!input_type || !output_types[i].EqualsIncludingCollation(*input_type)) {
			return false;
		}
	}
	return true;
}

//! Whether a bound projection is omitted by native physical construction.
bool CanOmitNativeProjection(const LogicalProjection &projection, const vector<LogicalType> &input_types);
} // namespace duckdb
