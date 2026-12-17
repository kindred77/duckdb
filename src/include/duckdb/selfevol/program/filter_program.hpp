#pragma once

#include "duckdb/planner/expression.hpp"
#include <optional>

namespace duckdb {
namespace selfevol {

//! A single filter region. Load IDs index inputs, comparison results feed one
//! ordered AND.
struct FilterInput {
	bool constant;
	idx_t slot;
};
struct IntegerComparison {
	ExpressionType type;
	idx_t left;
	idx_t right;
};

class FilterProgram {
public:
	static std::optional<FilterProgram> Lower(const Expression &expr);
	const vector<IntegerComparison> &Terms() const {
		return terms;
	}
	const vector<FilterInput> &Inputs() const {
		return inputs;
	}
	const vector<idx_t> &Columns() const {
		return columns;
	}
	const vector<int32_t> &Constants() const {
		return constants;
	}

private:
	FilterProgram() = default;
	idx_t AddInput(const Expression &expr);
	vector<FilterInput> inputs;
	vector<IntegerComparison> terms;
	vector<idx_t> columns;
	vector<int32_t> constants;
};

} // namespace selfevol
} // namespace duckdb
