#pragma once

#include "duckdb/common/enums/order_type.hpp"
#include "duckdb/optimizer/cbo/search/memo.hpp"

namespace duckdb {

class NativeStatisticsProvider;
class NativeCandidateEmitter;
struct NativeRuleContext;
struct MemoBinding;

enum class SharedAggregateLayout : uint8_t { BRANCH_OUTPUT, AGGREGATE_OUTPUT };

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
	                                                  vector<idx_t> row_counts = {}, vector<idx_t> overlaps = {},
	                                                  idx_t key_index = 0,
	                                                  optional_ptr<NativeStatisticsProvider> statistics = nullptr);
	static NativeCandidatePlan CreatePartitionedAggregate(const Memo &memo, GroupExpressionId source,
	                                                      vector<Value> boundaries, TableIndex union_index,
	                                                      idx_t key_index, const std::function<void()> &checkpoint = {},
	                                                      vector<idx_t> row_counts = {}, vector<idx_t> overlaps = {});
	static NativeCandidatePlan CreatePartitionedWindow(const Memo &memo, GroupExpressionId source,
	                                                   vector<Value> boundaries, TableIndex union_index,
	                                                   idx_t key_index, const std::function<void()> &checkpoint = {},
	                                                   vector<idx_t> row_counts = {}, vector<idx_t> overlaps = {});
	static optional<NativeCandidatePlan> CreateRowNumberScan(const Memo &memo, GroupExpressionId window,
	                                                         GroupExpressionId get, TableIndex projection_index,
	                                                         const std::function<void()> &checkpoint = {});
	static optional<NativeCandidatePlan> CreateSharedAggregate(const Memo &memo, GroupExpressionId source,
	                                                           SearchBudget &budget, Binder &binder,
	                                                           SharedAggregateLayout layout);
	static void GenerateCommonExpressionProjection(const MemoBinding &binding, NativeRuleContext &context,
	                                               NativeCandidateEmitter &emit);
	static void GenerateSharedAggregate(const MemoBinding &binding, NativeRuleContext &context,
	                                    NativeCandidateEmitter &emit, SharedAggregateLayout layout);
	static void GeneratePartition(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit);
	static void GenerateEmptyJoin(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit);
	static void GenerateRowNumber(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit);
	static void GenerateTopKey(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit);
	static optional<NativeCandidatePlan> CreateTopKeyRewrite(const Memo &memo, const MemoBinding &binding,
	                                                         SearchBudget &budget, Binder &binder,
	                                                         vector<idx_t> &output_mapping);
	CandidateExpressionId AddExpression(unique_ptr<NativeOperatorSnapshot> snapshot,
	                                    vector<NativeCandidateInput> children);
	void InheritRootPartitionEstimate(const Memo &memo, GroupExpressionId source);
	//! A registered scan rewrite preserves the source evaluation occurrence, not its row set.
	CandidateExpressionId AddScanExpression(unique_ptr<NativeOperatorSnapshot> snapshot, GroupExpressionId source);
	//! Native contradiction pruning retains the lineage of the eliminated scan.
	CandidateExpressionId AddEmptyScanExpression(unique_ptr<NativeOperatorSnapshot> snapshot, GroupExpressionId source);
	const NativeOperatorSnapshot &GetRootSnapshot() const;
	const vector<ColumnBinding> &GetRootOutputBindings() const;
	idx_t GetExpressionCount() const;

private:
	struct PartitionGeneration;
	struct PartitionCover;
	friend class Memo;
	friend class NativeRuleFragment;
	friend struct PartitionAggregateGeneration;
	struct PartitionAggregateCertificate {
		reference<const Memo> memo;
		GroupExpressionId source;
		idx_t source_identity;
		GroupExpressionId scan;
		idx_t scan_identity;
	};
	unique_ptr<PartitionAggregateCertificate> partition_aggregate;
	void CheckUnsealed() const;
	const NativeOperatorSnapshot &RootSnapshot() const;
	void SetPartitionEstimate(CandidateExpressionId expression, NativePartitionEstimate estimate, const Memo &memo);
	struct CandidateExpression {
		unique_ptr<NativeOperatorSnapshot> snapshot;
		vector<NativeCandidateInput> children;
		GroupExpressionId scan_source;
		optional<NativePartitionEstimate> partition_estimate;
	};
	struct SharedScanProgress;
	struct SharedProjectionProgress;
	struct SharedAggregateGeneration;
	struct SharedProjection {
		struct Layer {
			GroupExpressionId source;
			vector<idx_t> slots;
			bool original_input = false;

			unique_ptr<LogicalOperator> Rebind(const Memo &memo, TableIndex table, const vector<LogicalType> &types,
			                                   const vector<idx_t> &mapping,
			                                   const std::function<void()> &checkpoint) const;
		};
		GroupId producer;
		idx_t depth;
		vector<idx_t> slots;
		vector<Layer> layers;
		bool retained_projection = false;
	};
	static optional<SharedProjection> ResolveSharedProjection(const Memo &memo, GroupId branch, bool preserve_output,
	                                                          const std::function<bool()> &checkpoint);
	struct CommonExpressionGeneration;
	struct EmptyJoinCertificate {
		reference<const Memo> memo;
		GroupExpressionId source;
		idx_t source_identity;
		GroupExpressionId inputs[2];
		idx_t identities[2];
	};
	struct ScanPairCertificate {
		reference<const Memo> memo;
		GroupExpressionId source;
		idx_t source_identity;
		struct Match {
			GroupExpressionId retained;
			idx_t retained_identity;
			GroupExpressionId removed;
			idx_t removed_identity;
		};
		vector<Match> matches;
	};
	struct ProjectionCertificate {
		reference<const Memo> memo;
		GroupExpressionId source;
		idx_t source_identity;
	};
	struct SharedAggregateCertificate {
		reference<const Memo> memo;
		GroupExpressionId source;
		idx_t source_identity;
		GroupPropertyVersion version;
		idx_t revision;
		idx_t height;
		vector<idx_t> consumers;
		vector<vector<idx_t>> consumer_slots;
	};
	struct RowNumberGeneration;
	struct TopKeyGeneration;
	struct AuxiliaryCertificate {
		reference<const Memo> memo;
		GroupExpressionId source;
		idx_t source_identity;
		GroupId target;
		idx_t target_identity;
		GroupId input;
		idx_t input_identity;
		CandidateExpressionId extra;
		vector<idx_t> mapping;
		//! A valid scan identifies a late fetch. Otherwise the additional occurrence is a TopKey filter.
		GroupExpressionId scan;
		idx_t scan_identity;
	};
	struct RowNumberCertificate {
		reference<const Memo> memo;
		GroupExpressionId window;
		idx_t window_identity;
		GroupExpressionId scan;
		idx_t scan_identity;
	};
	vector<CandidateExpression> expressions;
	unique_ptr<EmptyJoinCertificate> empty_join;
	unique_ptr<ScanPairCertificate> scan_pair;
	unique_ptr<ProjectionCertificate> volatile_projection;
	unique_ptr<SharedAggregateCertificate> shared_aggregate;
	unique_ptr<AuxiliaryCertificate> auxiliary;
	unique_ptr<RowNumberCertificate> row_number;
	GroupExpressionId partitioned_cover_source;
	CandidateExpressionId partitioned_cover_root;
	optional_ptr<const Memo> partitioned_cover_memo;
	optional_ptr<const Memo> partition_statistics_memo;
};

// Owned by one rule application or one synchronous candidate construction.
struct NativeCandidatePlan::PartitionCover {
	explicit PartitionCover(const Memo &memo, GroupExpressionId source);
	NativeCandidatePlan Build(const Memo &memo, const vector<Value> &boundaries, TableIndex union_index,
	                          const std::function<void()> &checkpoint, const vector<idx_t> &row_counts,
	                          const vector<idx_t> &overlaps, idx_t key_index,
	                          optional_ptr<NativeStatisticsProvider> statistics, LogicalOperatorType expected_type);

	idx_t version;
	idx_t revision;
	GroupExpressionId source;
	GroupExpressionId current;
	bool entered = false;
	idx_t grouping_set = 0;
	optional_ptr<const Expression> selected_key;
	OrderType direction = OrderType::ASCENDING;
	OrderByNullType null_order = OrderByNullType::NULLS_LAST;
	idx_t boundary = 0;
	idx_t depth = 0;
	bool input_started = false;
	vector<idx_t> cumulative;
	vector<unique_ptr<LogicalOperator>> union_children;
	vector<NativeCandidateInput> union_inputs;
	NativeCandidatePlan result;
};

} // namespace duckdb
