#pragma once
#include "duckdb/optimizer/cbo/cost_preparation.hpp"

namespace duckdb {
namespace cbo {
struct RecursiveKeyMatch {
	bool partial;
	idx_t residuals;
};
optional<RecursiveKeyMatch> MatchRecursiveKeys(const CostMetadata &metadata, GroupExpressionId expression,
                                               NativeCandidateWork &work);
} // namespace cbo
} // namespace duckdb
