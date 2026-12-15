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

class Optimizer;
class LogicalOperator;

//! The CommonSubplanOptimizer optimizer detects common subplans, and converts them to refs of a materialized CTE
class CommonSubplanOptimizer {
public:
	explicit CommonSubplanOptimizer(Optimizer &optimizer);

public:
	unique_ptr<LogicalOperator> Optimize(unique_ptr<LogicalOperator> op);

	//! Compare both children of a resolved plan copy before costing. A match alone does not authorize sharing.
	static bool MatchSiblingOutputs(ClientContext &context, unique_ptr<LogicalOperator> &root);

private:
	//! The optimizer
	Optimizer &optimizer;
};

} // namespace duckdb
