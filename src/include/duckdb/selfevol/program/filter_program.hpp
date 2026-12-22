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
	DUCKDB_API static unique_ptr<Expression> DirectPredicate();
	DUCKDB_API static std::optional<FilterBinding> Lower(const Expression &expr);
	DUCKDB_API static std::optional<FilterBinding> LowerRow(const Expression &expr);
	DUCKDB_API static unique_ptr<Expression> ContainsPredicate(const string &key);
	DUCKDB_API static std::optional<FilterBinding> LowerScan(const Expression &expr);
	const vector<Value> &ScanKeys() const {
		return scan_keys;
	}
	DUCKDB_API static bool PruningOnly(const Expression &expr);
	DUCKDB_API static bool MatchText(const Vector &input, const string &str, bool contains, vector<int8_t> &matches);
	DUCKDB_API bool SearchText(const Vector &input, idx_t key, vector<int8_t> &matches) const;
	static std::optional<FilterBinding> Lower(const Expression &expr, FilterRejection &reason);
	const Program &Graph() const {
		return *graph;
	}
	DUCKDB_API bool PadSmallSet(const Program &target);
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
	static std::optional<FilterBinding> LowerTyped(const Expression &expr, bool row);
	static std::optional<FilterBinding> LowerFixed(const Expression &expr, FilterRejection &reason);
	FilterBinding() = default;
	shared_ptr<const Program> graph;
	LogicalTypeId set_type = LogicalTypeId::INVALID;
	vector<int64_t> bigint_keys;
	vector<Value> scan_keys;
	vector<idx_t> columns;
	vector<int32_t> constants;
};
} // namespace selfevol
} // namespace duckdb
