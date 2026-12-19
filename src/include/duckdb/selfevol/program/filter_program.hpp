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
		return set_type == LogicalTypeId::SMALLINT;
	}
	bool IsBigIntSet() const {
		return set_type == LogicalTypeId::BIGINT;
	}
	const vector<int64_t> &BigIntKeys() const {
		return bigint_keys;
	}
	const vector<idx_t> &Columns() const {
		return columns;
	}
	const vector<int32_t> &Constants() const {
		return constants;
	}

private:
	static std::optional<FilterBinding> LowerFixed(const Expression &expr, FilterRejection &reason);
	FilterBinding() = default;
	shared_ptr<const Program> graph;
	LogicalTypeId set_type = LogicalTypeId::INVALID;
	vector<int64_t> bigint_keys;
	vector<idx_t> columns;
	vector<int32_t> constants;
};
} // namespace selfevol
} // namespace duckdb
