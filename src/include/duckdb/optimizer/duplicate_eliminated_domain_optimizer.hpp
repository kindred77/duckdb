//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/duplicate_eliminated_domain_optimizer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/optimizer/duplicate_eliminated_domain/domain_analysis.hpp"

namespace duckdb {
class Optimizer;
class LogicalAggregate;
class LogicalMaterializedCTE;

//! Choose key domains and result recovery for aggregate and existence consumers.
class DuplicateEliminatedDomainOptimizer : public LayoutPreservingRewriter {
public:
	explicit DuplicateEliminatedDomainOptimizer(Optimizer &optimizer);

public:
	struct Eligibility {
		//! Return the consumer scope inherited by the children.
		bool ObserveOperator(const LogicalOperator &op, bool under_consumer);
		//! Return false when an expression rules out domain restriction.
		bool CheckExpression(const Expression &expr);
		bool CanOptimize() const {
			return !implicit_bounds && (grouped_input || (groups && shared_input));
		}

	private:
		bool groups = false;
		bool grouped_input = false;
		bool shared_input = false;
		bool implicit_bounds = false;
	};
	void Optimize(unique_ptr<LogicalOperator> &op);

private:
	bool OptimizeConsumer(unique_ptr<LogicalOperator> &op, BindingReplacementGraph &replacements);
	bool TryOptimizeExistence(unique_ptr<LogicalOperator> &op);
	bool EnterOperator(LogicalOperator &op) override;
	void EnterChild(LogicalOperator &op, idx_t child_index) override;
	void RewriteOperator(unique_ptr<LogicalOperator> &op, BindingReplacementGraph &replacements) override;
	bool TryOptimizeDomain(unique_ptr<LogicalOperator> &op, idx_t aggregate_side, idx_t condition_index,
	                       BindingReplacementGraph &replacements);
	bool TryOptimizeRuntimeDomain(unique_ptr<LogicalOperator> &op, LogicalAggregate &aggregate, idx_t aggregate_side,
	                              idx_t demand_index, ExpressionType comparison, BindingReplacementGraph &replacements);
	bool TryPullUpOuterDomainJoin(unique_ptr<LogicalOperator> &op, BindingReplacementGraph &replacements);

private:
	Optimizer &optimizer;
	DomainAnalysis analysis;
};
} // namespace duckdb
