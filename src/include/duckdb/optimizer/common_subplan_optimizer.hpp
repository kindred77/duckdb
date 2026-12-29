//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/common_subplan_optimizer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/common/unordered_set.hpp"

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
	//! One repeated group in input order. Each mapping is relative to the first member, empty for identity.
	struct Group {
		vector<idx_t> members;
		vector<vector<idx_t>> mappings;
		//! Saved work for the chosen group, only after a complete comparison.
		optional<double> saved_work;
	};
	//! Return false to suspend, or leave work unset if the estimate is unknown.
	using EstimateWork = std::function<bool(idx_t, optional<double> &work)>;
	//! A group must span multiple inputs of the proposed ancestor and have at least one qualifying member.
	struct Member {
		idx_t input;
		bool qualifies;
	};
	using DescribeMember = std::function<Member(idx_t)>;
	//! No result means suspended. An empty group means no compatible siblings.
	optional<Group> ResumeGroup(const std::function<bool()> &checkpoint,
	                            const std::function<const vector<ColumnBinding> &(idx_t)> &expected = {},
	                            const EstimateWork &estimate = {}, const DescribeMember &describe = {});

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

	//! Retain aggregate outputs and consumer projections up to their common ancestor during normalization.
	static unordered_set<TableIndex> SharedAggregateBindings(ClientContext &context, unique_ptr<LogicalOperator> &root,
	                                                         const std::function<bool()> &checkpoint);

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
