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

//! The plan, its owning pointer and any expected producer bindings must stay valid and unchanged until completion.
class SiblingOutputMatcher {
public:
	SiblingOutputMatcher(ClientContext &context, unique_ptr<LogicalOperator> &root,
	                     optional_ptr<const vector<ColumnBinding>> expected_producer = nullptr);
	~SiblingOutputMatcher();
	//! No result means suspended. An empty mapping means the branches cannot share outputs.
	optional<vector<idx_t>> Resume(const std::function<bool()> &checkpoint);
	//! One mapping per child to the first child's slots. Identity mappings are empty, no match returns an empty list.
	optional<vector<vector<idx_t>>> ResumeAll(const std::function<bool()> &checkpoint);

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
