//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/common_aggregate_optimizer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"

namespace duckdb {
//! The CommonAggregateOptimizer optimizer eliminates duplicate aggregates from aggregate nodes
class CommonAggregateOptimizer : public LogicalOperatorVisitor {
public:
	explicit CommonAggregateOptimizer(std::function<void()> checkpoint = {});
	void VisitOperator(LogicalOperator &op) override;
	bool WasChanged() const;

	//! Resume on the same private projection chain over one aggregate and a frozen input.
	struct UnaryProgress {
		struct State;
		shared_ptr<State> state;
	};
	void VisitUnary(LogicalOperator &op, UnaryProgress &progress);

private:
	void Checkpoint() const;
	void StandardVisitOperator(LogicalOperator &op);
	unique_ptr<Expression> VisitReplace(BoundColumnRefExpression &expr, unique_ptr<Expression> *expr_ptr) override;
	struct Extraction;
	void ExtractCommonAggregates(LogicalAggregate &aggr, Extraction &state,
	                             column_binding_map_t<ColumnBinding> &bindings);

private:
	std::function<void()> checkpoint;
	bool changed = false;
	column_binding_map_t<ColumnBinding> aggregate_map;
};
} // namespace duckdb
