//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/common_subplan_optimizer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/logical_operator.hpp"

namespace duckdb {

class Binder;
class Optimizer;
class LogicalOperator;

//! The resolved plan and its owning pointer must stay unchanged until matching finishes.
class SiblingOutputMatcher {
public:
	SiblingOutputMatcher(ClientContext &context, unique_ptr<LogicalOperator> &root);
	~SiblingOutputMatcher();
	//! No result means suspended. An empty mapping means the branches cannot share outputs.
	optional<vector<idx_t>> Resume(const std::function<bool()> &checkpoint);

private:
	struct State;
	unique_ptr<State> state;
};

//! The CommonSubplanOptimizer optimizer detects common subplans, and converts them to refs of a materialized CTE
class CommonSubplanOptimizer {
public:
	explicit CommonSubplanOptimizer(Optimizer &optimizer);

public:
	unique_ptr<LogicalOperator> Optimize(unique_ptr<LogicalOperator> op);

	//! Map right outputs to left slots on a resolved plan copy. Empty means no type-preserving bijection.
	static vector<idx_t> MatchSiblingOutputs(ClientContext &context, unique_ptr<LogicalOperator> &root);
	//! Restore a consumer's output order directly above its CTE reference.
	static unique_ptr<LogicalOperator> ProjectCTERef(Binder &binder, unique_ptr<LogicalOperator> ref,
	                                                 const vector<idx_t> &slots);

private:
	//! The optimizer
	Optimizer &optimizer;
};

} // namespace duckdb
