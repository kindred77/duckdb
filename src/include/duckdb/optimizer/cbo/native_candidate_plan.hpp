#pragma once

#include "duckdb/optimizer/cbo/memo.hpp"

namespace duckdb {

struct CandidateExpressionId : public TypedIndex<CandidateExpressionId> {
	using TypedIndex::TypedIndex;
};

struct NativeCandidateInput {
	GroupId group;
	CandidateExpressionId expression;

	static NativeCandidateInput ExistingGroup(GroupId group);
	static NativeCandidateInput NewExpression(CandidateExpressionId expression);
};

//! A bounded logical candidate in topological order; the last expression is its root.
class NativeCandidatePlan {
public:
	NativeCandidatePlan() = default;
	NativeCandidatePlan(const NativeCandidatePlan &) = delete;
	NativeCandidatePlan &operator=(const NativeCandidatePlan &) = delete;
	NativeCandidatePlan(NativeCandidatePlan &&) = default;
	NativeCandidatePlan &operator=(NativeCandidatePlan &&) = default;
	//! Complete ordered range cover in the source expression's raw output layout.
	static NativeCandidatePlan CreatePartitionedOrder(const Memo &memo, GroupExpressionId source,
	                                                  vector<Value> boundaries, TableIndex union_index,
	                                                  const std::function<void()> &checkpoint = {},
	                                                  vector<idx_t> row_counts = {}, vector<idx_t> overlaps = {});
	CandidateExpressionId AddExpression(unique_ptr<NativeOperatorSnapshot> snapshot,
	                                    vector<NativeCandidateInput> children);
	//! A registered scan rewrite preserves the source evaluation occurrence, not its row set.
	CandidateExpressionId AddScanExpression(unique_ptr<NativeOperatorSnapshot> snapshot, GroupExpressionId source);
	//! Native contradiction pruning retains the lineage of the eliminated scan.
	CandidateExpressionId AddEmptyScanExpression(unique_ptr<NativeOperatorSnapshot> snapshot, GroupExpressionId source);
	const NativeOperatorSnapshot &GetRootSnapshot() const;
	idx_t GetExpressionCount() const;

private:
	friend class Memo;
	friend class NativeRuleFragment;
	void SetPartitionEstimate(CandidateExpressionId expression, NativePartitionEstimate estimate, const Memo &memo);
	struct CandidateExpression {
		unique_ptr<NativeOperatorSnapshot> snapshot;
		vector<NativeCandidateInput> children;
		GroupExpressionId scan_source;
		optional<NativePartitionEstimate> partition_estimate;
	};
	vector<CandidateExpression> expressions;
	GroupExpressionId partitioned_order_source;
	CandidateExpressionId partitioned_order_root;
	optional_ptr<const Memo> partitioned_order_memo;
	optional_ptr<const Memo> partition_statistics_memo;
};

} // namespace duckdb
