//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/column_lifetime_analyzer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/vector.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"

namespace duckdb {

class Optimizer;
class BoundColumnRefExpression;
class ClientContext;
class LogicalComparisonJoin;

//! The ColumnLifetimeAnalyzer optimizer traverses the logical operator tree and ensures that columns are removed from
//! the plan when no longer required
class ColumnLifetimeAnalyzer : public LogicalOperatorVisitor {
public:
	explicit ColumnLifetimeAnalyzer(Optimizer &optimizer_p, LogicalOperator &root_p, bool is_root = false,
	                                bool allow_empty_filter_output_p = false)
	    : optimizer(optimizer_p), root(root_p), everything_referenced(is_root),
	      allow_empty_filter_output(allow_empty_filter_output_p) {
	}

	void VisitOperator(LogicalOperator &op) override;

public:
	struct UnusedColumns {
		column_binding_set_t bindings;
		bool has_required = false;

		bool AllUnused() const {
			return !has_required && !bindings.empty();
		}
	};

	static void ClearProjectionMaps(LogicalOperator &op);
	static void ExtractColumnBindings(const Expression &expr, vector<ColumnBinding> &bindings);
	static void ExtractUnusedColumnBindings(const vector<ColumnBinding> &bindings, const column_binding_set_t &required,
	                                        UnusedColumns &unused, const std::function<void()> &checkpoint = {},
	                                        optional_ptr<idx_t> position = nullptr);
	static void GenerateProjectionMap(const vector<ColumnBinding> &bindings, const UnusedColumns &unused,
	                                  vector<ProjectionIndex> &map, const std::function<void()> &checkpoint = {},
	                                  optional_ptr<idx_t> position = nullptr);
	static bool CanProjectJoin(const LogicalComparisonJoin &join, ClientContext &context);

protected:
	unique_ptr<Expression> VisitReplace(BoundColumnRefExpression &expr, unique_ptr<Expression> *expr_ptr) override;
	unique_ptr<Expression> VisitReplace(BoundReferenceExpression &expr, unique_ptr<Expression> *expr_ptr) override;

private:
	Optimizer &optimizer;
	LogicalOperator &root;
	//! Whether or not all the columns are referenced. This happens in the case of the root expression (because the
	//! output implicitly refers all the columns below it)
	bool everything_referenced;
	bool allow_empty_filter_output;
	//! The set of column references
	column_binding_set_t column_references;

private:
	void StandardVisitOperator(LogicalOperator &op);
	void Verify(LogicalOperator &op);
	void AddVerificationProjection(unique_ptr<LogicalOperator> &child, vector<ProjectionIndex> &projection_map);
};
} // namespace duckdb
