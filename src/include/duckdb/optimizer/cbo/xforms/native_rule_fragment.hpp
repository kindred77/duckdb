#pragma once

#include "duckdb/optimizer/cbo/xforms/native_rule_adapter.hpp"
#include "duckdb/common/deque.hpp"
#include "duckdb/planner/column_binding_map.hpp"

#include <cstdint>

namespace duckdb {

class Binder;
class LogicalProjection;

//! An owned, bounded match. Leaves are reused unless scan rewrites are explicitly enabled.
class NativeRuleFragment {
public:
	class CopyProgress;
	struct Generation;
	using CopyNodeObserver = std::function<void(const MemoBinding &, const LogicalOperator &, bool unchanged_inputs)>;
	//! For unary paths, comparison joins, cross products and positional set operations.
	static unique_ptr<NativeRuleFragment>
	ResumeBindingCopy(const Memo &memo, const MemoBinding &binding, SearchBudget &budget, Binder &binder,
	                  CopyProgress &progress, bool preserve_partition_estimates = false,
	                  optional_idx maximum_nodes = optional_idx(), optional_idx maximum_depth = optional_idx(),
	                  bool rewrite_scans = false, const CopyNodeObserver &observe_copy = {});
	NativeRuleFragment(const NativeRuleFragment &) = delete;
	NativeRuleFragment &operator=(const NativeRuleFragment &) = delete;
	NativeRuleFragment(NativeRuleFragment &&) = default;
	static optional<NativeRuleFragment> CopyBinding(const Memo &memo, const MemoBinding &binding, SearchBudget &budget,
	                                                Binder &binder, idx_t maximum_nodes = 64, idx_t maximum_depth = 64,
	                                                bool rewrite_scans = false,
	                                                bool preserve_partition_estimates = false,
	                                                const CopyNodeObserver &observe_copy = {});
	//! Extract a complete fixed logical selection as mandatory work after search.
	static unique_ptr<LogicalOperator> ExtractLogicalPlan(const Memo &memo, GroupId root,
	                                                      const std::function<GroupExpressionId(GroupId)> &select,
	                                                      SearchBudget &budget, Binder &binder);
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
	                    const std::function<void()> &checkpoint, optional_ptr<idx_t> rebound = nullptr);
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
	//! Direct pushdown requires a changed filter on its only scan.
	optional<NativeCandidatePlan> ResumeScanPushdownCapture();
	//! Resume capture of a fixed tree with frozen inputs or rewritten scans.
	optional<NativeCandidatePlan> ResumeCandidateCapture();
	void ReleaseEliminatedDelimScans();

private:
	static unique_ptr<LogicalOperator> ExtractLogicalPlan(const Memo &memo, const MemoBinding &binding,
	                                                      SearchBudget &budget, Binder &binder);
	struct CopiedNode {
		unique_ptr<LogicalOperator> plan;
		vector<ColumnBinding> output_bindings;
		//! No position array means the entire copied output is already in the requested order.
		optional<vector<idx_t>> output_positions;
		idx_t OutputCount() const {
			return output_positions ? output_positions->size() : output_bindings.size();
		}
		idx_t OutputPosition(idx_t slot) const {
			return output_positions ? (*output_positions)[slot] : slot;
		}
	};
	static void RebindProjectionMap(LogicalOperator &node, idx_t input, optional_ptr<const vector<idx_t>> positions,
	                                idx_t count, bool preserves_order);
	struct PositionProgress {
		bool mismatch = false;
		idx_t indexed = 0;
		vector<idx_t> positions;
		column_binding_map_t<vector<idx_t>> actual_positions;
		column_binding_map_t<idx_t> used;
		vector<idx_t> Resolve(const vector<ColumnBinding> &original, const vector<ColumnBinding> &actual,
		                      bool may_preserve_bindings,
		                      const std::function<ColumnBinding(ColumnBinding)> &remap_binding,
		                      const std::function<void()> &checkpoint);
	};
	struct Boundary {
		GroupId group;
		LogicalOperatorType type;
		vector<ColumnBinding> bindings;
		vector<LogicalType> types;
		bool seen = false;
		GroupExpressionId scan_source;
		optional<bool> reuse_scan;
	};
	NativeRuleFragment(const Memo &memo, SearchBudget &budget, Binder &binder, idx_t maximum_nodes, idx_t maximum_depth,
	                   bool mandatory = false);
	void FinishCopy(CopiedNode copied);
	void PrepareScanEstimate();
	bool CanReuseScan(const LogicalOperator &node, GroupExpressionId source,
	                  const std::function<void()> &checkpoint) const;
	void CheckCurrent() const;
	void ConsumeWork();
	CopiedNode CopyNode(const MemoBinding &binding, idx_t depth, idx_t &nodes,
	                    const CopyNodeObserver &observe_copy = {}, optional_ptr<CopyProgress> progress = nullptr);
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
	idx_t capture_paid = 0;
	idx_t node_paid = 0;
	vector<reference<const LogicalOperator>> capture_pending;
	bool rewrite_scans = false;
	bool preserve_partition_estimates = false;
	optional<NativePartitionEstimate> root_partition_estimate;
	bool propagate_partition_to_scan = false;
	optional_ptr<LogicalOperator> scan_cursor;
	bool projection_only = true;
	bool scan_estimate_ready = false;
	idx_t scan_work = 0;
	struct PartitionNode {
		LogicalOperatorType type;
		NativePartitionEstimate estimate;
	};
	//! Node addresses serve only as identities. Native rewrites can remove the original nodes.
	unordered_map<uintptr_t, PartitionNode> partition_nodes;
	unordered_map<uintptr_t, Boundary> boundaries;
	unique_ptr<LogicalOperator> plan;
	unordered_map<TableIndex, TableIndex> cte_instances;
	vector<ColumnBinding> output_bindings;
	vector<idx_t> output_mapping;
};

class NativeRuleFragment::CopyProgress {
	friend class NativeRuleFragment;
	struct Frame {
		GroupId group;
		GroupExpressionId expression;
		unique_ptr<LogicalOperator> node;
		CopiedNode child;
		idx_t checked = 0;
		bool preserves_order = true;
		bool unchanged = true;
		bool unchanged_child = true;
		idx_t backfilled = 0;
		idx_t layout_paid = 0;
		column_binding_map_t<ColumnBinding> replacements;
	};
	idx_t nodes = 0;
	unique_ptr<NativeRuleFragment> fragment;
	deque<Frame> frames;
	optional<MemoOutputLayout> opaque_layout;
	vector<LogicalType> opaque_types;
	// Only the innermost active frame is rebinding an input or resolving its output.
	idx_t replaced = 0;
	idx_t rebound = 0;
	optional<vector<ColumnBinding>> actual;
	PositionProgress outputs;
	optional<vector<idx_t>> resolved;
	Memo::SlotMappingProgress mapping;
};

} // namespace duckdb
