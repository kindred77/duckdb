//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/window_self_join.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/optimizer.hpp"

#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/planner/bound_parameter_map.hpp"

namespace duckdb {
class LogicalWindow;

class WindowSelfJoinOptimizer {
public:
	static bool CanOptimize(const LogicalOperator &op);

	explicit WindowSelfJoinOptimizer(Optimizer &optimizer);

	unique_ptr<LogicalOperator> Optimize(unique_ptr<LogicalOperator> op);
	bool TryShareWindowInput(unique_ptr<LogicalOperator> &plan);

private:
	bool CanRewriteWindow(LogicalWindow &window) const;
	unique_ptr<LogicalOperator> CreateJoin(LogicalWindow &window, unique_ptr<LogicalOperator> copy_child,
	                                       optional_ptr<ColumnBindingReplacer> replacer);
	bool CanOptimize(const BoundWindowExpression &w_expr, const BoundWindowExpression &w_expr0) const;
	unique_ptr<LogicalOperator> OptimizeInternal(unique_ptr<LogicalOperator> op, ColumnBindingReplacer &replacer);

	Optimizer &optimizer;
	//! The parameters of the enclosing PREPARE, which copied parameter expressions must keep pointing to
	optional_ptr<bound_parameter_map_t> parameter_data;
};

} // namespace duckdb
