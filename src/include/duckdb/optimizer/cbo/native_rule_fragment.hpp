#pragma once

#include "duckdb/optimizer/cbo/native_rule_adapter.hpp"

namespace duckdb {

class Binder;

//! An owned, bounded match. Leaves are reused unless scan rewrites are explicitly enabled.
class NativeRuleFragment {
public:
	//! Final extraction may wrap a selected node while preserving its output layout.
	using ExtractNodeCallback =
	    std::function<void(const MemoBinding &, unique_ptr<LogicalOperator> &, const vector<idx_t> &)>;
	using ExtractLayoutCallback = std::function<void(const LogicalOperator &)>;
	struct InputLayout {
		vector<LogicalType> types;
		//! Requested group slots to actual input positions.
		vector<idx_t> positions;
	};
	struct CopiedNode {
		unique_ptr<LogicalOperator> plan;
		vector<idx_t> output_positions;
	};
	//! Copy one selected node, using opaque children with their actual output layout.
	static optional<CopiedNode> CopySelectedNode(const Memo &memo, GroupExpressionId expression,
	                                             const vector<InputLayout> &inputs, SearchBudget &budget,
	                                             Binder &binder, bool mandatory);
	NativeRuleFragment(const NativeRuleFragment &) = delete;
	NativeRuleFragment &operator=(const NativeRuleFragment &) = delete;
	NativeRuleFragment(NativeRuleFragment &&) = default;
	static optional<NativeRuleFragment> CopyBinding(const Memo &memo, const MemoBinding &binding, SearchBudget &budget,
	                                                Binder &binder, idx_t maximum_nodes = 64, idx_t maximum_depth = 64,
	                                                bool rewrite_scans = false, ExtractNodeCallback on_copy = {},
	                                                bool preserve_partition_estimates = false);
	//! Extract a complete fixed logical selection as mandatory work after search.
	static unique_ptr<LogicalOperator> ExtractLogicalPlan(const Memo &memo, GroupId root,
	                                                      const std::function<GroupExpressionId(GroupId)> &select,
	                                                      SearchBudget &budget, Binder &binder);
	static unique_ptr<LogicalOperator> ExtractLogicalPlan(const Memo &memo, const MemoBinding &binding,
	                                                      SearchBudget &budget, Binder &binder,
	                                                      ExtractNodeCallback on_extract = {},
	                                                      ExtractLayoutCallback on_layout = {});
	unique_ptr<LogicalOperator> &GetPlan();
	optional<GroupId> GetInputGroup(const LogicalOperator &input) const;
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
		GroupExpressionId scan_source;
	};
	NativeRuleFragment(const Memo &memo, SearchBudget &budget, Binder &binder, idx_t maximum_nodes, idx_t maximum_depth,
	                   bool mandatory = false);
	void CheckCurrent() const;
	void ConsumeWork();
	CopiedNode CopyNode(const MemoBinding &binding, idx_t depth, idx_t &nodes,
	                    optional_ptr<const InputLayout> layout = nullptr);
	NativeCandidateInput CaptureNode(unique_ptr<LogicalOperator> node, NativeCandidatePlan &candidate, idx_t depth,
	                                 idx_t &nodes, unordered_map<TableIndex, vector<LogicalType>> &generated_ctes);

private:
	const Memo &memo;
	SearchBudget &budget;
	Binder &binder;
	idx_t version;
	idx_t maximum_nodes;
	idx_t maximum_depth;
	bool mandatory;
	bool rewrite_scans = false;
	bool preserve_partition_estimates = false;
	optional<NativePartitionEstimate> root_partition_estimate;
	bool propagate_partition_to_scan = false;
	struct PartitionNode {
		optional_ptr<LogicalOperator> node;
		LogicalOperatorType type;
		NativePartitionEstimate estimate;
	};
	vector<PartitionNode> partition_nodes;
	optional_ptr<const vector<InputLayout>> input_layouts;
	unordered_set<TableIndex> layout_indexes;
	ExtractNodeCallback on_extract;
	ExtractLayoutCallback on_layout;
	unique_ptr<LogicalOperator> plan;
	vector<Boundary> boundaries;
	unordered_map<TableIndex, TableIndex> cte_instances;
	vector<ColumnBinding> output_bindings;
	vector<idx_t> output_mapping;
};

} // namespace duckdb
