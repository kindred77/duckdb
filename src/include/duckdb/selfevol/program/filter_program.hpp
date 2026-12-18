#pragma once
#include "duckdb/planner/expression.hpp"
#include "duckdb/selfevol/program/program.hpp"

namespace duckdb {
namespace selfevol {
enum class FilterRejection : uint8_t {
	NONE,
	ROOT,
	TERM_COUNT,
	COMPARISON,
	ARITY,
	TYPE,
	OPERAND,
	IMPLEMENTATION,
	PROGRAM
};

class FilterBinding {
public:
	DUCKDB_API static std::optional<FilterBinding> Lower(const Expression &expr);
	static std::optional<FilterBinding> Lower(const Expression &expr, FilterRejection &reason);
	const Program &Graph() const {
		return *graph;
	}
	bool IsSmallIntSet() const {
		return small_int_set;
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
	bool small_int_set = false;
	vector<idx_t> columns;
	vector<int32_t> constants;
};
} // namespace selfevol
} // namespace duckdb
