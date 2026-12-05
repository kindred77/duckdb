#pragma once

#include "duckdb/optimizer/cbo/native_rule_adapter.hpp"

namespace duckdb {

class Binder;

//! An owned, bounded match. Native passes must preserve its leaf operators unchanged.
class NativeRuleFragment {
public:
	//! Final extraction may wrap a selected node while preserving its output layout.
	using ExtractNodeCallback =
	    std::function<void(const MemoBinding &, unique_ptr<LogicalOperator> &, const vector<idx_t> &)>;
	NativeRuleFragment(const NativeRuleFragment &) = delete;
	NativeRuleFragment &operator=(const NativeRuleFragment &) = delete;
	NativeRuleFragment(NativeRuleFragment &&) = default;
	static optional<NativeRuleFragment> CopyBinding(const Memo &memo, const MemoBinding &binding, SearchBudget &budget,
	                                                idx_t maximum_nodes = 64, idx_t maximum_depth = 64);
	//! Extract a complete fixed logical selection as mandatory work after search.
	static unique_ptr<LogicalOperator> ExtractLogicalPlan(const Memo &memo, GroupId root,
	                                                      const std::function<GroupExpressionId(GroupId)> &select,
	                                                      SearchBudget &budget, Binder &binder);
	static unique_ptr<LogicalOperator> ExtractLogicalPlan(const Memo &memo, const MemoBinding &binding,
	                                                      SearchBudget &budget, Binder &binder,
	                                                      ExtractNodeCallback on_extract = {});
	unique_ptr<LogicalOperator> &GetPlan();
	const vector<ColumnBinding> &GetOutputBindings() const;
	const vector<idx_t> &GetOutputMapping() const;
	optional<NativeCandidatePlan> CreateCandidatePlan();

private:
	struct Boundary {
		optional_ptr<LogicalOperator> node;
		GroupId group;
		LogicalOperatorType type;
		vector<ColumnBinding> bindings;
		vector<LogicalType> types;
		bool seen = false;
	};
	struct CopiedNode {
		unique_ptr<LogicalOperator> plan;
		vector<idx_t> output_positions;
	};
	NativeRuleFragment(const Memo &memo, SearchBudget &budget, idx_t maximum_nodes, idx_t maximum_depth,
	                   bool mandatory = false);
	void CheckCurrent() const;
	void ConsumeWork();
	CopiedNode CopyNode(const MemoBinding &binding, idx_t depth, idx_t &nodes);
	NativeCandidateInput CaptureNode(unique_ptr<LogicalOperator> node, NativeCandidatePlan &candidate, idx_t depth,
	                                 idx_t &nodes);

private:
	const Memo &memo;
	SearchBudget &budget;
	idx_t version;
	idx_t maximum_nodes;
	idx_t maximum_depth;
	bool mandatory;
	ExtractNodeCallback on_extract;
	unique_ptr<LogicalOperator> plan;
	vector<Boundary> boundaries;
	vector<ColumnBinding> output_bindings;
	vector<idx_t> output_mapping;
};

} // namespace duckdb
