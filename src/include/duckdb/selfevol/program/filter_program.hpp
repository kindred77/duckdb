#pragma once
#include "duckdb/planner/expression.hpp"
#include "duckdb/selfevol/program/program.hpp"

namespace duckdb {
namespace selfevol {
class FilterBinding {
public:
	DUCKDB_API static std::optional<FilterBinding> Lower(const Expression &expr);
	const Program &Graph() const {
		return *graph;
	}
	const vector<idx_t> &Columns() const {
		return columns;
	}
	const vector<int32_t> &Constants() const {
		return constants;
	}

private:
	FilterBinding() = default;
	shared_ptr<const Program> graph;
	vector<idx_t> columns;
	vector<int32_t> constants;
};
} // namespace selfevol
} // namespace duckdb
