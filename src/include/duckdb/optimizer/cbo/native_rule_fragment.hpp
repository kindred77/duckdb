#pragma once

#include "duckdb/optimizer/cbo/native_rule_adapter.hpp"
#include "duckdb/planner/column_binding_map.hpp"

namespace duckdb {

class Binder;
class LogicalProjection;

//! An owned, bounded match. Leaves are reused unless scan rewrites are explicitly enabled.
class NativeRuleFragment {
public:
	//! Final extraction may wrap a selected node while preserving its output layout.
	using ExtractNodeCallback =
	    std::function<void(const MemoBinding &, unique_ptr<LogicalOperator> &, const vector<idx_t> &)>;
	using ExtractLayoutCallback = std::function<void(const LogicalOperator &)>;
	using CopyNodeObserver = std::function<void(const MemoBinding &, const LogicalOperator &)>;
	NativeRuleFragment(const NativeRuleFragment &) = delete;
	NativeRuleFragment &operator=(const NativeRuleFragment &) = delete;
	NativeRuleFragment(NativeRuleFragment &&) = default;
	static optional<NativeRuleFragment> CopyBinding(const Memo &memo, const MemoBinding &binding, SearchBudget &budget,
	                                                Binder &binder, idx_t maximum_nodes = 64, idx_t maximum_depth = 64,
	                                                bool rewrite_scans = false, ExtractNodeCallback on_copy = {},
	                                                bool preserve_partition_estimates = false,
	                                                const CopyNodeObserver &observe_copy = {});
	//! Extract a complete fixed logical selection as mandatory work after search.
	static unique_ptr<LogicalOperator> ExtractLogicalPlan(const Memo &memo, GroupId root,
	                                                      const std::function<GroupExpressionId(GroupId)> &select,
	                                                      SearchBudget &budget, Binder &binder);
	static unique_ptr<LogicalOperator> ExtractLogicalPlan(const Memo &memo, const MemoBinding &binding,
	                                                      SearchBudget &budget, Binder &binder,
	                                                      ExtractNodeCallback on_extract = {},
	                                                      ExtractLayoutCallback on_layout = {});
	//! Build a local projection that restores the caller's output slots, including repeated columns.
	static unique_ptr<LogicalProjection> CreateLayoutProjection(Binder &binder, const vector<LogicalType> &types,
	                                                            const vector<ColumnBinding> &bindings,
	                                                            const vector<idx_t> &positions,
	                                                            const std::function<void()> &checkpoint);
	//! Match each original output occurrence to a position in the current instance.
	static vector<idx_t> ResolveOutputPositions(const vector<ColumnBinding> &original,
	                                            const vector<ColumnBinding> &actual, bool may_preserve_bindings,
	                                            const std::function<ColumnBinding(ColumnBinding)> &remap_binding,
	                                            const std::function<void()> &checkpoint);
	static unordered_map<TableIndex, TableIndex>
	RebindLocalOperator(LogicalOperator &node, optional_ptr<Binder> binder,
	                    const column_binding_map_t<ColumnBinding> &replacements, bool unchanged_inputs,
	                    const std::function<void()> &checkpoint);
	static ColumnBinding RemapOutputBinding(LogicalOperatorType type, ColumnBinding original,
	                                        const column_binding_map_t<ColumnBinding> &replacements,
	                                        const unordered_map<TableIndex, TableIndex> &instance_bindings);
	static void RebindProjectionMap(LogicalOperator &node, idx_t input, const vector<idx_t> &positions,
	                                bool preserves_order);
	struct LocalInputLayout {
		const vector<LogicalType> &types;
		const vector<ColumnBinding> &bindings;
	};
	//! Resolve a local node that reads only its direct inputs' types and bindings.
	static vector<ColumnBinding> ResolveLocalLayout(LogicalOperator &node, const vector<LocalInputLayout> &inputs);
	unique_ptr<LogicalOperator> &GetPlan();
	optional<GroupId> GetInputGroup(const LogicalOperator &input) const;
	const vector<ColumnBinding> &GetOutputBindings() const;
	const vector<idx_t> &GetOutputMapping() const;
	optional<NativeCandidatePlan> CreateCandidatePlan();

private:
	struct CopiedNode {
		unique_ptr<LogicalOperator> plan;
		vector<idx_t> output_positions;
	};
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
	                    const CopyNodeObserver &observe_copy = {});
	NativeCandidateInput CaptureNode(unique_ptr<LogicalOperator> node, NativeCandidatePlan &candidate, idx_t depth,
	                                 idx_t &nodes, unordered_map<TableIndex, vector<LogicalType>> &generated_ctes);

private:
	const Memo &memo;
	SearchBudget &budget;
	Binder &binder;
	idx_t version;
	idx_t revision;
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
	ExtractNodeCallback on_extract;
	ExtractLayoutCallback on_layout;
	unique_ptr<LogicalOperator> plan;
	vector<Boundary> boundaries;
	unordered_map<TableIndex, TableIndex> cte_instances;
	vector<ColumnBinding> output_bindings;
	vector<idx_t> output_mapping;
};

} // namespace duckdb
