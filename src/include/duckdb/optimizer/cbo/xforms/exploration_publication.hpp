#pragma once

#include "duckdb/optimizer/cbo/operators/published.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"

namespace duckdb {
namespace cbo {

//! Only the host can approve an in-process rewrite. Physical publications carry no such authority.
struct ExplorationPublication {
	string provider;
	idx_t generation;
	idx_t evidence;
	NativeRuleDefinition rule;

	using Review = std::function<bool(const ExplorationPublication &)>;
	static void Replace(ClientContext &context, vector<ExplorationPublication> proposals, const Review &review);
};

} // namespace cbo
} // namespace duckdb
