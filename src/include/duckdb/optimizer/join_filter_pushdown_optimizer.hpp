//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/join_filter_pushdown_optimizer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/execution/operator/join/join_filter_pushdown.hpp"

namespace duckdb {
class Optimizer;
class ClientContext;
class LogicalTopN;
class LogicalCTERef;
class LogicalAggregate;
class FilterTargetCacheState;

//! Scan-target availability for grouping keys in the current logical plan.
class JoinFilterTargetCache {
public:
	JoinFilterTargetCache();
	~JoinFilterTargetCache();

	bool HasTargets(LogicalAggregate &aggregate);
	void Invalidate(const LogicalOperator &op);

private:
	unique_ptr<FilterTargetCacheState> state;
};

enum class EqualityPropagation { DISABLED, ENABLED };

//! The JoinFilterPushdownOptimizer links comparison joins to data sources to enable dynamic execution-time filter
//! pushdown
class JoinFilterPushdownOptimizer : public LogicalOperatorVisitor {
public:
	//! Selected joins and scans with the scan estimate before local filters reduce the output.
	using SelectedTargets = reference_map_t<LogicalOperator, idx_t>;

	explicit JoinFilterPushdownOptimizer(Optimizer &optimizer, optional_ptr<const SelectedTargets> selected = nullptr);

public:
	void Optimize(LogicalOperator &op);
	void VisitOperator(LogicalOperator &op) override;
	//! Find scan targets independently for each column, allowing both NULL-retaining and NULL-rejecting filters.
	//! Equality propagation can return multiple equivalent columns per scan; single-column callers leave it disabled.
	//! Only the join filter pushdown continues into secure views (cross_secure_views): the other callers act on what
	//! they find, e.g. a target's estimated cardinality, which must not depend on a view's contents
	static void GetPushdownFilterTargets(LogicalOperator &op, const vector<JoinFilterPushdownColumn> &columns,
	                                     vector<PushdownFilterTarget> &targets,
	                                     EqualityPropagation equality_propagation = EqualityPropagation::DISABLED,
	                                     bool cross_secure_views = false);

	//! Only verified TopN/aggregate/TopKey pairs may cross their own pruning occurrences.
	static void GetTopNFilterTargets(ClientContext &context, LogicalTopN &op,
	                                 const vector<JoinFilterPushdownColumn> &columns,
	                                 vector<PushdownFilterTarget> &targets);

	static void GetCTEFilterTargets(LogicalOperator &op, const vector<JoinFilterPushdownColumn> &columns,
	                                reference_map_t<LogicalCTERef, vector<JoinFilterPushdownColumn>> &targets);

	static bool IsFiltering(const unique_ptr<LogicalOperator> &op);

private:
	class CTEFilterCollector;
	void GenerateCTEFilters(LogicalOperator &op);
	void GenerateJoinFilters(LogicalComparisonJoin &join);
	static bool CanGenerateJoinFilters(const LogicalComparisonJoin &join);

private:
	Optimizer &optimizer;
	//! Only these selected joins and scans can exchange filters without changing frozen programs.
	optional_ptr<const SelectedTargets> selected;
	bool Eligible(LogicalOperator &op) const {
		return !selected || selected->count(op);
	}
	bool use_scan_statistics = false;
	reference_map_t<LogicalComparisonJoin, vector<JoinFilterPushdownFilter>> cte_filters;
};
} // namespace duckdb
