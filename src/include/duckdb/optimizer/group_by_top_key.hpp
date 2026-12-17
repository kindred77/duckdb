//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/group_by_top_key.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/bound_query_node.hpp"
#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include <functional>

namespace duckdb {

class LogicalAggregate;
class LogicalTopKeyFilter;
class Optimizer;
class Binder;

struct NativeTopKeyPair {
	optional_ptr<const LogicalTopKeyFilter> filter;
	vector<idx_t> filter_path;
	//! Selectivity and key-type preference only; scan placement still requires validation.
	bool dynamic_filter_candidate = false;
};

//! Bounds the input of a grouped aggregate whose Top-N orders by a prefix of the group keys:
//!
//!   TOP_N(n, ORDER BY k1 [, k2 ..] [, agg ..])        TOP_N(..)
//!     PROJECTION*                                       PROJECTION*
//!       AGGREGATE(k1 .. km; aggs)              ==>        AGGREGATE(k1 .. km; aggs)
//!         <input>                                           TOP_KEY_FILTER(n, keys: k1 [, k2 ..])
//!                                                             <input>      (+ a dynamic filter on k1 in the scans)
//!
//! The filter keeps the n smallest distinct key tuples seen so far and removes rows that sort after the largest of
//! them. That bound is never smaller than the n-th smallest distinct key tuple of the whole input, so every group that
//! the Top-N can return still receives all of its rows and its aggregates are exact. The filter is conservative: it
//! may pass rows of other groups (see LogicalTopKeyFilter), so the aggregate can still produce more than n groups,
//! some of them incomplete, and the Top-N stays in the plan to pick the result. A prefix of the ORDER BY suffices
//! because the order is lexicographic.
//!
//! The filter computes a key for every input row, the Top-N for one row of a group. A key therefore has to be a group
//! key (through projections that preserve the order), or an expression over group keys that has the same value for all
//! rows of a group: one that cannot throw and only reads group keys whose equal values cannot be told apart (not
//! FLOAT / DOUBLE, where -0.0 = 0.0). Key types whose sort keys do not agree with their comparison are declined.
//!
//! A LIMIT without an ORDER BY over a grouped aggregate may return any n groups. It is turned into a Top-N on a group
//! key first, so that the aggregate only has to aggregate the n groups that are returned:
//!
//!   LIMIT(n)                                 PROJECTION*
//!     PROJECTION*                   ==>        TOP_N(n, ORDER BY k)
//!       AGGREGATE(k1 .. km; aggs)                AGGREGATE(k1 .. km; aggs)
//!
//! The projections must not be volatile or able to throw: above the Top-N they only see the rows that are returned.
class GroupByTopKey {
public:
	explicit GroupByTopKey(Optimizer &optimizer);

	unique_ptr<LogicalOperator> Optimize(unique_ptr<LogicalOperator> op);
	//! Describes closed pairs without mutating the graph or creating runtime filter state.
	static bool DescribeExistingPairs(const LogicalOperator &root, vector<NativeTopKeyPair> &pairs,
	                                  const std::function<void()> &checkpoint = {}, bool include_paths = true);
	//! Rewrites one owned TopN root without allocating or binding execution-time filters.
	static bool TryRewriteTopNRoot(LogicalOperator &root, Binder &binder, const std::function<void()> &checkpoint = {});

private:
	//! A matched TOP_N -> PROJECTION* -> AGGREGATE chain
	struct TopKeyMatch {
		//! LIMIT + OFFSET: the number of distinct key tuples that pass
		idx_t limit = 0;
		//! The number of projections between the Top-N and the aggregate
		idx_t depth = 0;
		idx_t remaining_copy_nodes = 100000;
		//! The keys of the ORDER BY prefix as expressions over the input of the aggregate
		vector<BoundOrderByNode> prefix;
	};

public:
	//! Keep the same owned root and projection index across budget stops.
	class RootProgress {
		friend class GroupByTopKey;
		optional_ptr<unique_ptr<LogicalOperator>> limit_slot;
		idx_t depth = 0;
		idx_t expression = 0;
		bool checking_projection = false;
		optional_idx group_key;
		idx_t group = 0;
		optional_ptr<LogicalOperator> topn;
		bool converted_limit = false;
		optional_ptr<LogicalOperator> aggregate;
		TopKeyMatch match;
		unique_ptr<ColumnBindingReplacer> replacer;
		vector<ColumnBinding> bindings;
		vector<unique_ptr<Expression>> expressions;
		idx_t key = 0;
		TableIndex projection_index;
	};
	static bool ResumeRootRewrite(unique_ptr<LogicalOperator> &root, TableIndex projection_index,
	                              RootProgress &progress, const std::function<void()> &checkpoint);

private:
	//! LIMIT over a grouped aggregate -> Top-N over the aggregate
	unique_ptr<LogicalOperator> LimitToTopN(unique_ptr<LogicalOperator> op);
	static bool ConvertUnorderedLimit(unique_ptr<LogicalOperator> &op, RootProgress &progress,
	                                  const std::function<void()> &emit_warning,
	                                  const std::function<void()> &checkpoint);
	static bool TryMatch(const LogicalOperator &op, TopKeyMatch &match, bool existing_filter = false);
	void Rewrite(LogicalAggregate &aggregate, TopKeyMatch &match);
	static bool TryRewriteTopNRootInternal(LogicalOperator &root, RootProgress &progress,
	                                       const std::function<TableIndex()> &allocate_projection,
	                                       const std::function<void()> &checkpoint);
	static void RewriteWithoutDynamicFilter(LogicalAggregate &aggregate, TopKeyMatch &match, RootProgress &progress,
	                                        const std::function<TableIndex()> &allocate_projection,
	                                        const std::function<void()> &checkpoint);
	//! Computes the keys that are not columns of the input in a projection below the aggregate
	static unique_ptr<LogicalOperator> MaterializeKeys(LogicalAggregate &aggregate, RootProgress &progress,
	                                                   vector<BoundOrderByNode> &keys, TableIndex projection_index,
	                                                   const std::function<void()> &checkpoint);

private:
	Optimizer &optimizer;
};

} // namespace duckdb
