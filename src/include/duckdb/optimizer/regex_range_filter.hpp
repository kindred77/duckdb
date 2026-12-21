//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/regex_range_filter.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/rule.hpp"

namespace duckdb {

class Optimizer;

class RegexRangeFilter {
public:
	explicit RegexRangeFilter(ClientContext &context) : context(context) {
	}
	static bool HasCandidate(const LogicalOperator &op);
	//! Retain the exact match above its necessary byte range.
	unique_ptr<LogicalOperator> Rewrite(unique_ptr<LogicalOperator> op);

private:
	ClientContext &context;
};

} // namespace duckdb
