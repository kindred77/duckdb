#pragma once

#include "duckdb/common/optional.hpp"
#include "duckdb/optimizer/cbo/search/memo.hpp"
#include "duckdb/optimizer/cbo/xforms/native_candidate_plan.hpp"
#include "duckdb/optimizer/cbo/search/search_scheduler.hpp"

namespace duckdb {

class Optimizer;

class MemoPattern {
public:
	//! The root pattern restricts concrete descendants. Opaque groups do not select a member.
	enum class InputOrigin : uint8_t { ANY, ORIGINAL, ORIGINAL_OR_SCAN };
	InputOrigin input_origin = InputOrigin::ANY;

	optional<LogicalOperatorType> ExactRoot() const {
		if (group_leaf || projected_join || (join_region && allow_filters) ||
		    type == LogicalOperatorType::LOGICAL_INVALID) {
			return nullopt;
		}
		return type;
	}
	static MemoPattern CreateGroupPattern();
	static MemoPattern CreateJoinRegionPattern(bool filters = false);
	static MemoPattern CreateSharedAggregatePattern();
	static bool MatchesSharedJoin(const LogicalOperator &op, idx_t child_count);
	static bool MatchesSharedRoot(const Memo &memo, GroupExpressionId expression);
	bool CanMatchRoot(const Memo &memo, GroupExpressionId expression) const;
	static bool MatchesSetOperation(LogicalOperatorType type, idx_t child_count);
	static MemoPattern CreateProjectedJoinPattern(vector<MemoPattern> children, bool filters = false);
	static MemoPattern CreateProjectionOrderPattern();
	static MemoPattern CreateProjectionAggregatePattern();
	static MemoPattern CreateAggregateOutputPattern();
	static MemoPattern CreateAggregateInputPattern();
	static MemoPattern CreateFilterRegionPattern();
	static MemoPattern CreateDelimRegionPattern();
	static MemoPattern CreateFixedKeyPattern();
	static MemoPattern CreateEmptyInputPattern();
	static MemoPattern CreatePartitionInputPattern();
	static MemoPattern CreateFilterLocalPattern();
	static MemoPattern CreateColumnLifetimePattern();
	bool RequiresTraversal() const {
		return !group_leaf && !opaque_inputs;
	}
	bool IsFullySpecified() const;
	bool CanMatchRoot(LogicalOperatorType operator_type, idx_t child_count) const;
	//! One child pattern may occupy zero or more slots between fixed prefixes and suffixes.
	static MemoPattern CreateVariadicPattern(LogicalOperatorType type, vector<MemoPattern> children,
	                                         idx_t repeated_slot, idx_t minimum_arity, optional_idx maximum_arity = {});
	static MemoPattern CreateOperatorPattern(LogicalOperatorType type, vector<MemoPattern> children = {});

private:
	friend class NativeBindingCursor;
	friend class NativeRuleSearch;
	bool MatchesRootSource(const Memo &memo, GroupExpressionId expression) const;

	bool opaque_inputs = false;
	bool group_leaf = true;
	bool join_region = false;
	bool shared_aggregate = false;
	bool projected_join = false;
	bool projection_order = false;
	bool projection_aggregate = false;
	bool allow_filters = false;
	bool aggregate_input = false;
	bool filter_region = false;
	bool delim_region = false;
	bool fixed_key = false;
	bool empty_input = false;
	bool partition_input = false;
	bool filter_local = false;
	bool column_lifetime = false;
	bool allow_scan = false;
	LogicalOperatorType type = LogicalOperatorType::LOGICAL_INVALID;
	struct Repetition {
		idx_t slot;
		idx_t minimum_arity;
		optional_idx maximum_arity;
	};
	optional<Repetition> repetition;
	const MemoPattern &Child(idx_t slot, idx_t arity) const;
	vector<MemoPattern> children;
};

struct MemoBinding {
	GroupId group;
	GroupExpressionId expression;
	idx_t memo_version = 0;
	vector<MemoBinding> children;

	static MemoBinding BindGroupLeaves(const Memo &memo, GroupExpressionId expression);
	MemoSlotMapping OutputMapping(const Memo &memo) const {
		if (memo.GetVersion() != memo_version) {
			throw InternalException("Stale Memo binding output mapping");
		}
		return memo.GetSlotMapping(expression.IsValid() ? memo.GetExpressionGroup(expression) : group, group);
	}
};

enum class MemoMatchResult : uint8_t { COMPLETED, STOPPED, BUDGET_EXHAUSTED };

enum class MemoBindingResult : uint8_t { MATCHED, EXHAUSTED, BUDGET_EXHAUSTED };

class NativeBindingCursor {
public:
	//! Reports raw group coordinates and reads of ordered logical members.
	using ReadCallback = std::function<void(GroupId, bool)>;
	NativeBindingCursor(const Memo &memo, GroupId group, MemoPattern pattern, SearchBudget &budget,
	                    idx_t maximum_depth = 1000, ReadCallback on_read = {});
	NativeBindingCursor(const Memo &memo, GroupExpressionId expression, MemoPattern pattern, SearchBudget &budget,
	                    idx_t maximum_depth = 1000, ReadCallback on_read = {}, bool mandatory = false);
	~NativeBindingCursor();
	NativeBindingCursor(const NativeBindingCursor &) = delete;
	NativeBindingCursor &operator=(const NativeBindingCursor &) = delete;
	NativeBindingCursor(NativeBindingCursor &&) = delete;
	NativeBindingCursor &operator=(NativeBindingCursor &&) = delete;
	//! Publish one binding; keep the caller's previous value on exhaustion or failure.
	MemoBindingResult Next(MemoBinding &binding);

private:
	struct State;
	unique_ptr<State> state;
};

class NativeRuleAdapter {
public:
	//! Prepare an owned, fresh input after mandatory lowering and pre-optimizer hooks.
	static unique_ptr<LogicalOperator> NormalizeInput(Optimizer &optimizer, unique_ptr<LogicalOperator> plan,
	                                                  SearchBudget &budget,
	                                                  optional_ptr<unique_ptr<LogicalOperator>> copy_owner = nullptr);
	//! Callbacks may stage candidates, but must not mutate the Memo during enumeration.
	static MemoMatchResult EnumerateBindings(const Memo &memo, GroupId group, const MemoPattern &pattern,
	                                         SearchBudget &budget, const std::function<bool(const MemoBinding &)> &emit,
	                                         idx_t maximum_depth = 1000,
	                                         NativeBindingCursor::ReadCallback on_read = {});
	static MemoMatchResult EnumerateBindings(const Memo &memo, GroupExpressionId expression, const MemoPattern &pattern,
	                                         SearchBudget &budget, const std::function<bool(const MemoBinding &)> &emit,
	                                         idx_t maximum_depth = 1000,
	                                         NativeBindingCursor::ReadCallback on_read = {});

private:
	friend class NativeRuleSearch;
	static MemoMatchResult EnumerateBindings(const Memo &memo, NativeBindingCursor &cursor, SearchBudget &budget,
	                                         optional<MemoBinding> &binding,
	                                         const std::function<bool(const MemoBinding &)> &emit);
};

struct NativeCandidateRecord {
	RuleId rule;
	GroupExpressionId source;
	GroupId target;
	MemoInsertion insertion;
	vector<idx_t> output_mapping;
	idx_t memo_version;
	bool memo_changed;
};

enum class NativeRuleHistory : uint8_t { DISCARD, KEEP };

class NativeCandidateSink {
public:
	NativeCandidateSink(Memo &memo, SearchBudget &budget, NativeRuleHistory history = NativeRuleHistory::KEEP);
	NativeCandidateSink(const NativeCandidateSink &) = delete;
	NativeCandidateSink &operator=(const NativeCandidateSink &) = delete;
	NativeCandidateSink(NativeCandidateSink &&) = delete;
	NativeCandidateSink &operator=(NativeCandidateSink &&) = delete;
	optional<MemoInsertion> InsertCandidate(RuleId rule, GroupExpressionId source, GroupId target,
	                                        unique_ptr<NativeOperatorSnapshot> snapshot, vector<GroupId> children,
	                                        vector<idx_t> output_mapping = {});
	optional<MemoInsertion> InsertPlanCandidate(RuleId rule, GroupExpressionId source, GroupId target,
	                                            NativeCandidatePlan candidate, vector<idx_t> output_mapping = {});
	const vector<NativeCandidateRecord> &GetCandidateRecords() const;

private:
	friend class NativeRuleSearch;
	//! One staged candidate owns both the paid nodes and the output prefix until publication.
	struct PublicationProgress {
		idx_t paid = 0;
		bool identity = false;
		vector<idx_t> mapping;
	};
	void RecordInsertion(RuleId rule, GroupExpressionId source, GroupId target, const MemoInsertion &insertion,
	                     PublicationProgress &progress, idx_t previous_version);
	bool PreparePublication(PublicationProgress &progress, idx_t nodes, idx_t width, vector<idx_t> &output_mapping);
	optional<MemoInsertion> TryInsertCandidate(RuleId rule, GroupExpressionId source, GroupId target,
	                                           unique_ptr<NativeOperatorSnapshot> &&snapshot,
	                                           vector<GroupId> &&children, vector<idx_t> &&output_mapping,
	                                           PublicationProgress &progress);
	optional<MemoInsertion> TryInsertPlanCandidate(RuleId rule, GroupExpressionId source, GroupId target,
	                                               NativeCandidatePlan &&candidate, vector<idx_t> &&output_mapping,
	                                               PublicationProgress &progress);
	Memo &memo;
	SearchBudget &budget;
	const bool record_history;
	vector<NativeCandidateRecord> records;
};

} // namespace duckdb
