#pragma once
#include "duckdb/optimizer/cbo/cost/cost_preparation.hpp"

namespace duckdb {
namespace cbo {
struct RecursiveKeyMatch {
	vector<idx_t> distinct_idx;
	bool partial;
	idx_t residuals;
};
optional<RecursiveKeyMatch> MatchRecursiveKeys(const CostMetadata &metadata, GroupExpressionId expression,
                                               NativeCandidateWork &work);
} // namespace cbo
} // namespace duckdb
