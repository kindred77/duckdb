#pragma once

#include "duckdb/common/bitset.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/typed_index.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/optional.hpp"
#include <functional>
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/map.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/optimizer/cbo/operators/native_operator_view.hpp"
#include "duckdb/optimizer/cbo/base/properties.hpp"
#include "duckdb/optimizer/cbo/operators/physical_operator.hpp"
#include "duckdb/logging/planning_callback_counter.hpp"
#include <array>

namespace duckdb {

class SearchBudget;
enum class SearchWork : uint8_t;

struct GroupId : public TypedIndex<GroupId> {
	using TypedIndex::TypedIndex;
};

struct GroupExpressionId : public TypedIndex<GroupExpressionId> {
	using TypedIndex::TypedIndex;
};

struct OptimizationContextId : public TypedIndex<OptimizationContextId> {
	using TypedIndex::TypedIndex;
};

struct RuleId : public TypedIndex<RuleId> {
	using TypedIndex::TypedIndex;
};

namespace cbo {
enum class TransformId : idx_t;
}

struct ExpressionOrigin {
	RuleId rule;
	GroupExpressionId source;
	bool intermediate = false;
};

//! An implementation template, independent of estimated costs and frozen construction recipes.
struct PhysicalExpressionDescriptor {
	GroupExpressionId origin;
	//! Diagnostic provenance. Equivalent results keep the first transform that inserted them.
	optional<cbo::TransformId> source_transform;
	PhysicalOperatorId implementation;
	idx_t implementation_version = 0;
	OptimizationLevel optimization_level = OptimizationLevel::LOW;
	bool enforcer = false;
	OrderSpec order;
	idx_t memo_version = 0;
	shared_ptr<const cbo::PhysicalOperator> op;
};

struct ImplementationTemplate {
	static constexpr idx_t MAX_TEMPLATES = 100000;
	PhysicalExpressionDescriptor physical;
	vector<GroupId> children;
};

//! Explicit merges are invalid, but search can discard a cyclic alternative after rollback.
class MemoIndirectCycleException : public InvalidInputException {
public:
	MemoIndirectCycleException() : InvalidInputException("Memo merge would create an indirect cycle") {
	}
};

struct MemoInsertion {
	GroupId group;
	GroupExpressionId expression;
};

enum class MemoState : uint8_t { UNEXPLORED, EXPLORING, EXPLORED, IMPLEMENTING, IMPLEMENTED, OPTIMIZING, OPTIMIZED };

struct GroupPropertyVersion {
	idx_t group_identity;
	idx_t revision;
	bool operator==(const GroupPropertyVersion &other) const {
		return group_identity == other.group_identity && revision == other.revision;
	}
};

//! Native row-group weights estimate retention; they are not exact filtered row counts.
struct NativePartitionEstimate {
	GroupId source;
	idx_t lower_rows = 0;
	idx_t upper_rows = 0;
	idx_t total_rows = 0;
	idx_t overlap_rows = 0;
	bool operator==(const NativePartitionEstimate &other) const {
		return source == other.source && lower_rows == other.lower_rows && upper_rows == other.upper_rows &&
		       total_rows == other.total_rows && overlap_rows == other.overlap_rows;
	}
};

class NativeCandidatePlan;
class Binder;

//! A mapping between the original column coordinates of two equivalent groups.
class MemoSlotMapping {
public:
	idx_t GetColumnCount() const;
	idx_t GetTarget(idx_t source) const;
	optional_idx FindSource(idx_t target) const;
	bool IsIdentity() const;

private:
	friend class Memo;
	explicit MemoSlotMapping(idx_t column_count);
	explicit MemoSlotMapping(vector<idx_t> slots);

	idx_t column_count;
	vector<idx_t> slots;
};

//! Borrowed logical outputs in the requested group's original coordinates; valid until Memo mutation.
class MemoOutputLayout {
public:
	idx_t GetColumnCount() const;
	const LogicalType &GetType(idx_t slot) const;
	const ColumnBinding &GetBinding(idx_t slot) const;

private:
	friend class Memo;
	MemoOutputLayout(const vector<LogicalType> &types, const vector<ColumnBinding> &bindings, vector<idx_t> slots);

private:
	reference<const vector<LogicalType>> types;
	reference<const vector<ColumnBinding>> bindings;
	vector<idx_t> slots;
};

enum class MemoProfileKind : uint8_t {
	INSERT_PLAN,
	MERGE,
	REBUILD,
	HASH,
	REMAP,
	EQUAL,
	SCALAR_HASH_COMPUTE,
	SCALAR_HASH_REUSE,
	COUNT
};

struct MemoProfile {
	mutable std::array<PlanningCallbackCounter, static_cast<idx_t>(MemoProfileKind::COUNT)> counters {};
	idx_t scalar_cache_entry_bytes = 0;
};

class Memo {
public:
	explicit Memo(idx_t maximum_depth = 1000, idx_t maximum_nodes = 100000,
	              optional_ptr<MemoProfile> profile = nullptr);
	Memo(const Memo &) = delete;
	Memo &operator=(const Memo &) = delete;
	Memo(Memo &&) = delete;
	Memo &operator=(Memo &&) = delete;
	optional<MemoInsertion> InsertPhysicalExpression(PhysicalExpressionDescriptor physical, vector<GroupId> children,
	                                                 const std::function<bool()> &permit_insert = {});
	GroupId InsertLogicalPlan(unique_ptr<LogicalOperator> plan);
	MemoInsertion InsertGroupExpression(unique_ptr<NativeOperatorSnapshot> snapshot, vector<GroupId> children);
	MemoInsertion InsertEquivalentExpression(GroupId target, unique_ptr<NativeOperatorSnapshot> snapshot,
	                                         vector<GroupId> children, vector<idx_t> output_mapping = {},
	                                         optional<ExpressionOrigin> origin = nullopt,
	                                         const std::function<void()> &check_interrupt = {});
	optional<MemoInsertion> InsertEquivalentPlan(GroupId target, NativeCandidatePlan candidate,
	                                             vector<idx_t> output_mapping = {},
	                                             const std::function<bool()> &permit_insert = {},
	                                             const std::function<void()> &check_interrupt = {},
	                                             optional<ExpressionOrigin> origin = nullopt);
	void MergeGroups(GroupId left, GroupId right, vector<idx_t> right_to_left_slots = {},
	                 const std::function<void()> &check_interrupt = {});
	//! Follow group merges to find the current representative group.
	GroupId ResolveGroup(GroupId group) const;
	class ResolutionProgress {
		friend class Memo;
		GroupExpressionId source, current;
		idx_t revision = DConstants::INVALID_INDEX;
		idx_t steps = 0;
	};
	//! Follow duplicate logical members retired during congruence closure.
	GroupExpressionId ResolveExpression(GroupExpressionId expression, const std::function<void()> &checkpoint = {},
	                                    optional_ptr<ResolutionProgress> progress = nullptr) const;
	vector<idx_t> GetOutputSlotMapping(GroupId group) const;
	vector<idx_t> GetGroupSlotMapping(GroupId from, GroupId to, const std::function<void()> &checkpoint = {}) const;
	//! Owned mapping prefix for a single Memo. A changed revision or endpoint restarts the walk.
	class SlotMappingProgress {
		friend class Memo;
		GroupId from, to, cursor;
		idx_t revision = DConstants::INVALID_INDEX;
		idx_t column = 0;
		bool checked_from = false;
		bool permutation = false;
		bool slot_started = false;
		bool identity = true;
		vector<idx_t> source, inverse;
		idx_t inverted = 0;
		idx_t composed = 0;
	};
	//! Read equivalent-group coordinates without allocating a permutation for identity paths.
	MemoSlotMapping GetSlotMapping(GroupId from, GroupId to, const std::function<void()> &checkpoint = {},
	                               optional_ptr<SlotMappingProgress> progress = nullptr) const;
	optional<MemoSlotMapping> TryGetSlotMapping(GroupId from, GroupId to, SlotMappingProgress &progress,
	                                            SearchBudget &budget, SearchWork work) const;
	bool HasSameOutputCoordinates(GroupId left, GroupId right, const std::function<void()> &checkpoint = {}) const;
	vector<ColumnBinding> GetOutputBindings(GroupId group) const;
	//! Stable coordinates at group creation; does not materialize any logical plan.
	const vector<ColumnBinding> &GetOriginalOutputBindings(GroupId group) const;
	MemoOutputLayout GetOutputLayout(GroupId group, const std::function<void()> &checkpoint = {},
	                                 optional_ptr<SlotMappingProgress> progress = nullptr) const;
	//! Copy canonical coordinates for inspection; repeated instances can share bindings.
	unique_ptr<LogicalOperator> CopyRepresentativePlan(GroupId group) const;
	unique_ptr<LogicalOperator> CopyRepresentativePlan(GroupExpressionId expression) const;
	//! Export an executable tree in the requested group's original output coordinates.
	unique_ptr<LogicalOperator> ExtractLogicalPlan(GroupId group, Binder &binder, SearchBudget &budget) const;
	//! Export this expression in its owning group's original output coordinates.
	unique_ptr<LogicalOperator> ExtractLogicalPlan(GroupExpressionId expression, Binder &binder,
	                                               SearchBudget &budget) const;
	//! Advance in insertion order. Reset position after a logical revision or merge.
	optional<GroupExpressionId> NextGroupExpression(GroupId group, idx_t &position) const;
	//! Charge skipped templates too. Pass nullopt for mandatory work and check optional budgets on an empty result.
	optional<GroupExpressionId> NextLogicalGroupExpression(GroupId group, idx_t &position, SearchBudget &budget,
	                                                       optional<SearchWork> work) const;
	//! Visit the current physical suffix in publication order. Reset position after a logical revision or merge.
	optional<GroupExpressionId> NextPhysicalGroupExpression(GroupId group, idx_t &position, SearchBudget &budget) const;
	//! Current non-enforcer implementations in insertion order for one logical expression.
	optional<GroupExpressionId> NextImplementation(GroupExpressionId origin,
	                                               GroupExpressionId previous = GroupExpressionId()) const;
	vector<GroupExpressionId> GetGroupExpressions(GroupId group) const;
	vector<GroupExpressionId> GetLogicalGroupExpressions(GroupId group) const;
	bool IsLogicalExpression(GroupExpressionId expression) const;
	//! Identity of the original group slot even after its owner changes.
	idx_t GetLogicalGroupIdentity(GroupId group) const;
	//! Identity of the logical member, preserved across merges and unique across rollback/reuse.
	idx_t GetLogicalExpressionIdentity(GroupExpressionId expression) const;
	bool IsCurrentLogicalExpression(GroupExpressionId expression, idx_t identity) const;
	//! Direct self-dependencies in logical expressions after equivalent group merges.
	bool ContainsCircularDependencies(GroupExpressionId expression) const;
	//! First insertion provenance; duplicate emissions never change the retained expression.
	optional<ExpressionOrigin> GetExpressionOrigin(GroupExpressionId expression) const;
	const PhysicalExpressionDescriptor &GetPhysicalExpression(GroupExpressionId expression) const;
	GroupExpressionId GetRepresentativeExpressionId(GroupId group) const;
	//! A raw binding alias has an output layout but no declaring member of its own.
	GroupExpressionId TryGetOriginalRepresentativeExpressionId(GroupId group) const;
	//! The frozen member that declared this group's original bindings, even after a merge.
	//! Check liveness before using it as a rule input.
	GroupExpressionId GetOriginalRepresentativeExpressionId(GroupId group) const;
	//! A path to a set operation or a join with a projected aggregate input.
	bool IsOriginalSharingPath(GroupId group) const;
	//! A projection over an aggregate with only filters and projections in between.
	bool IsOriginalProjectedAggregate(GroupId group) const;
	bool IsOriginalSharingInput(GroupId group) const {
		return IsOriginalSharingPath(group) || IsOriginalProjectedAggregate(group);
	}
	const NativeOperatorSnapshot &GetOperatorSnapshot(GroupExpressionId expression) const;
	const shared_ptr<const NativeOperatorSnapshot> &GetOperatorSnapshotOwner(GroupExpressionId expression) const;
	const vector<GroupId> &GetChildGroups(GroupExpressionId expression) const;
	GroupExpressionId GetPartitionedOrderSource(GroupExpressionId expression) const;
	bool HasMergedScan(GroupExpressionId expression) const;
	GroupExpressionId GetAuxiliarySource(GroupExpressionId expression) const;
	GroupExpressionId GetPartitionedSource(GroupExpressionId expression) const;
	optional<NativePartitionEstimate> GetPartitionEstimate(GroupExpressionId expression) const;
	//! Return the original owning group; use ResolveGroup to follow later merges.
	GroupId GetExpressionGroup(GroupExpressionId expression) const;
	vector<CorrelatedColumn> GetCorrelatedColumns(GroupId group) const;
	idx_t GetOptimizationContextCount(GroupId group) const;
	idx_t GetGroupCount() const;
	idx_t GetExpressionCount() const;
	bool HasLogicalOperator(LogicalOperatorType type) const {
		return logical_operators.test(static_cast<idx_t>(type));
	}
	idx_t GetVersion() const;
	//! Identity of the current logical state, restored with a failed mutation.
	idx_t GetRevision() const;
	idx_t GetNormalizationVersion() const;
	//! Could a previous binding have used a different member or different group coordinates?
	bool MayHaveBindingAliases(GroupExpressionId expression) const;
	const vector<GroupExpressionId> &GetStatisticsSources() const;
	idx_t GetStatisticsSourcesVersion() const;
	idx_t GetLogicalPropertiesEpoch() const;
	//! Logical changes in this group and its inputs, independent of unrelated Memo insertions.
	GroupPropertyVersion GetLogicalPropertiesVersion(GroupId group) const;
	GroupPropertyVersion GetLogicalMembersVersion(GroupId group) const;
	idx_t GetMaximumDepth() const;
	idx_t GetMaximumNodes() const;
	//! A fresh alternative reuses its target group and creates one group per descendant.
	bool HasLogicalAlternativeCapacity(idx_t count) const;
	class AlternativeDepthProgress {
		friend class Memo;
		vector<idx_t> pending;
		unordered_map<idx_t, idx_t> heights;
	};
	//! Resume with the same target, subtree height and logical revision.
	bool FitsAlternativeDepth(GroupId target, idx_t height, AlternativeDepthProgress &progress,
	                          const std::function<bool()> &step, const std::function<void()> &check_interrupt) const;

private:
	friend class MemoRequestRegistry;
	friend class MemoSearchRegistry;
	struct SearchState {
		idx_t memo_version = DConstants::INVALID_INDEX;
		idx_t memo_revision = DConstants::INVALID_INDEX;
		MemoState state = MemoState::UNEXPLORED;
		GroupPropertyVersion properties {0, 0};
		bool exploration_complete = false;
		bool global_exploration = true;
		map<idx_t, GroupPropertyVersion> exploration_dependencies;
		mutable idx_t dependencies_epoch = DConstants::INVALID_INDEX;
		mutable optional_idx next_dependency;
		mutable bool dependencies_current = false;
	};
	struct RequestTable {
		idx_t memo_version = 0;
		idx_t memo_revision = DConstants::INVALID_INDEX;
		unordered_map<hash_t, vector<OptimizationContextId>> index;
	};
	struct Group {
		GroupId parent;
		GroupExpressionId representative;
		vector<GroupExpressionId> expressions;
		idx_t physical_begin = 0;
		unordered_map<idx_t, RequestTable> requests;
		unordered_map<idx_t, SearchState> search_states;
		vector<idx_t> parent_slots;
		bool parent_slots_identity = true;
		bool may_have_binding_aliases = false;
		bool original_sharing_path = false;
		bool original_aggregate_path = false;
		vector<ColumnBinding> original_bindings;
		vector<LogicalType> types;
		idx_t logical_identity = 0;
		idx_t logical_properties_version = 0;
		idx_t logical_members_version = 0;
		unordered_set<idx_t> logical_parents;
		mutable idx_t cache_epoch = DConstants::INVALID_INDEX;
		mutable vector<ColumnBinding> cached_bindings;
		mutable vector<LogicalType> cached_types;
		mutable vector<idx_t> cached_slots;
	};
	struct GroupExpression {
		GroupId group;
		GroupExpressionId duplicate;
		//! Last published logical index key. Provisional merges leave it unchanged.
		hash_t indexed_hash = 0;
		unordered_map<idx_t, SearchState> search_states;
		optional<ExpressionOrigin> origin;
		shared_ptr<const NativeOperatorSnapshot> snapshot;
		mutable optional<pair<bool, hash_t>> frozen_single_expression_hash;
		unique_ptr<const PhysicalExpressionDescriptor> physical;
		//! Logical origins point to the tail. Physical members link to the next member, tail to head.
		GroupExpressionId implementation_link;
		vector<GroupId> children;
		idx_t logical_identity = 0;
		idx_t occurrence = 0;
		idx_t merged_scan_occurrence = 0;
		GroupExpressionId partitioned_cover_source;
		GroupExpressionId shared_aggregate_source;
		GroupExpressionId empty_join_source;
		GroupExpressionId auxiliary_cover_source;
		idx_t auxiliary_cover_occurrence = 0;
		optional<NativePartitionEstimate> partition_estimate;
	};
	const GroupExpression &GetExpression(GroupExpressionId expression) const;
	idx_t PhysicalBegin(const Group &group) const;
	GroupId InsertLogicalPlanInternal(unique_ptr<LogicalOperator> plan, idx_t depth);
	MemoInsertion InsertGroupExpressionInternal(
	    unique_ptr<NativeOperatorSnapshot> snapshot, vector<GroupId> children,
	    GroupExpressionId scan_source = GroupExpressionId(),
	    GroupExpressionId partitioned_cover_source = GroupExpressionId(),
	    optional<NativePartitionEstimate> partition_estimate = nullopt, bool row_number_output = false,
	    GroupExpressionId auxiliary_cover_source = GroupExpressionId(), idx_t auxiliary_cover_occurrence = 0,
	    optional<ExpressionOrigin> origin = nullopt, GroupId insertion_target = GroupId(),
	    GroupExpressionId shared_aggregate_source = GroupExpressionId(), idx_t source_occurrence = 0,
	    GroupExpressionId empty_join_source = GroupExpressionId(), idx_t merged_scan_occurrence = 0);
	GroupId GetDirectInsertionTarget(GroupId target, const NativeOperatorSnapshot &snapshot,
	                                 const vector<idx_t> &output_mapping) const;
	MemoInsertion InsertNewGroupMember(GroupId group, unique_ptr<GroupExpression> expression, hash_t hash);
	unique_ptr<LogicalOperator> CopyOperatorWithRemappedInputs(const GroupExpression &expression) const;
	optional_ptr<PlanningCallbackCounter> ProfileCounter(MemoProfileKind kind) const;
	const vector<idx_t> &OutputSlots(GroupId group, vector<idx_t> &scratch) const;
	bool HasIdentityUnaryInputs(const GroupExpression &expression) const;
	struct MergeState;
	hash_t HashGroupExpression(const GroupExpression &expression, optional_ptr<MergeState> merge = nullptr) const;
	bool GroupExpressionsEqual(const GroupExpression &left, const GroupExpression &right) const;
	// Borrow only until the next plan extraction or Memo mutation.
	const vector<ColumnBinding> &GetCachedOutputBindings(GroupId group) const;
	vector<ColumnBinding> GetNormalizedOutputBindings(const GroupExpression &expression) const;
	unique_ptr<LogicalOperator> ExtractGroupPlan(GroupId group, idx_t depth, idx_t &remaining,
	                                             bool layout_only = false) const;
	unique_ptr<LogicalOperator> ExtractExpressionPlan(const GroupExpression &expression, idx_t depth, idx_t &remaining,
	                                                  vector<idx_t> &slots, bool layout_only = false) const;
	void RemapInputBindings(const GroupExpression &expression, LogicalOperator &node) const;
	const GroupExpression &GetRepresentativeExpression(GroupId group) const;
	void PrepareLogicalPlan(LogicalOperator &root) const;
	void CheckDepthLimit(idx_t depth) const;
	void ValidateExpressionOrigin(GroupId target, const optional<ExpressionOrigin> &origin) const;
	bool CanReachGroup(GroupId from, GroupId target, vector<bool> &visited, idx_t depth,
	                   optional_ptr<MergeState> merge = nullptr) const;
	bool ContainsCircularDependencies(const GroupExpression &expression) const;
	void MergeGroupRepresentatives(GroupId left, GroupId right, const vector<idx_t> &mapping, MergeState &merge);
	void MergeGroupsWithOutputMapping(GroupId left, GroupId right, vector<idx_t> mapping, MergeState &merge);
	void ComposeSlots(SlotMappingProgress &state, const std::function<void()> &checkpoint) const;
	void ReindexParents(MergeState &merge);
	void PublishExpressionBuckets(unordered_map<hash_t, vector<GroupExpressionId>> &buckets, MergeState &merge);
	idx_t AdvanceLogicalRevision();
	void InvalidateLogicalProperties(GroupId group, optional_ptr<MergeState> merge = nullptr);
	void RemoveLogicalParents(idx_t first_group);
	void TruncateStatisticsSources(idx_t first_expression);
	vector<idx_t> CollectEvaluationOccurrences(const GroupExpression &root, optional_ptr<MergeState> merge) const;
	struct CorrelationScope;
	CorrelationScope CollectCorrelatedReferences(const GroupExpression &root, optional_ptr<MergeState> merge,
	                                             optional_ptr<vector<CorrelatedColumn>> ordered = nullptr) const;
	void ValidateEquivalentEvaluation(const GroupExpression &left, const GroupExpression &right,
	                                  optional_ptr<MergeState> merge = nullptr) const;

private:
	vector<unique_ptr<Group>> groups;
	vector<unique_ptr<GroupExpression>> expressions;
	bitset<static_cast<idx_t>(NumericLimits<uint8_t>::Maximum()) + 1> logical_operators;
	vector<GroupExpressionId> statistics_sources;
	idx_t statistics_sources_version = 0;
	unordered_map<hash_t, vector<GroupExpressionId>> index;
	unordered_map<hash_t, vector<pair<GroupId, GroupId>>> alias_index;
	idx_t maximum_depth;
	idx_t maximum_nodes;
	idx_t binding_epoch = 0;
	optional_ptr<MemoProfile> profile;
	idx_t normalization_version = 0;
	idx_t version = 0;
	idx_t next_logical_properties_version = 0;
	idx_t logical_revision = 0;
	idx_t physical_expression_count = 0;
	idx_t next_request_session = 0;
	idx_t next_search_session = 0;
	unordered_map<hash_t, vector<GroupExpressionId>> physical_index;
};

class MemoSearchRegistry {
public:
	explicit MemoSearchRegistry(Memo &memo, optional_ptr<SearchBudget> budget = nullptr);
	~MemoSearchRegistry();
	MemoSearchRegistry(const MemoSearchRegistry &) = delete;
	MemoSearchRegistry &operator=(const MemoSearchRegistry &) = delete;
	MemoState GetState(GroupId group) const;
	MemoState GetState(GroupExpressionId expression) const;
	//! A member's own closure may be current before its group has published closure.
	bool HasCurrentExpressionExploration(GroupExpressionId expression) const;
	void SetState(GroupId group, MemoState state);
	void SetState(GroupExpressionId expression, MemoState state);
	void CompleteExploration(GroupId group, bool global_dependency, map<idx_t, GroupPropertyVersion> dependencies = {});
	void CompleteExploration(GroupExpressionId expression, bool global_dependency,
	                         map<idx_t, GroupPropertyVersion> dependencies = {});
	//! Resume copying the same source proof into the same destination after a budget stop.
	bool AppendExplorationDependencies(GroupId group, map<idx_t, GroupPropertyVersion> &dependencies,
	                                   optional_idx &next_dependency) const;
	bool AppendExplorationDependencies(GroupExpressionId expression, map<idx_t, GroupPropertyVersion> &dependencies,
	                                   optional_idx &next_dependency) const;
	bool HasGlobalExplorationDependency(GroupId group) const;
	bool HasGlobalExplorationDependency(GroupExpressionId expression) const;
	void Clear() noexcept;

private:
	MemoState ReadState(const unordered_map<idx_t, Memo::SearchState> &states, GroupId group, bool local) const;
	bool DependenciesAreCurrent(const Memo::SearchState &state) const;
	bool AppendExplorationDependencies(const unordered_map<idx_t, Memo::SearchState> &states, GroupId group,
	                                   map<idx_t, GroupPropertyVersion> &dependencies,
	                                   optional_idx &next_dependency) const;
	bool HasGlobalExplorationDependency(const unordered_map<idx_t, Memo::SearchState> &states, GroupId group) const;
	void WriteState(unordered_map<idx_t, Memo::SearchState> &states, MemoState state, MemoState current,
	                GroupPropertyVersion properties);
	Memo &memo;
	mutable optional_ptr<SearchBudget> budget;
	idx_t session;
	unordered_set<idx_t> registered_groups;
	unordered_set<idx_t> registered_expressions;
};

class MemoRequestRegistry {
public:
	explicit MemoRequestRegistry(Memo &memo);
	~MemoRequestRegistry();
	MemoRequestRegistry(const MemoRequestRegistry &) = delete;
	MemoRequestRegistry &operator=(const MemoRequestRegistry &) = delete;
	MemoRequestRegistry(MemoRequestRegistry &&) = delete;
	MemoRequestRegistry &operator=(MemoRequestRegistry &&) = delete;
	const vector<OptimizationContextId> &Lookup(GroupId group, hash_t hash) const;
	void Insert(GroupId group, hash_t hash, OptimizationContextId request);
	void Clear() noexcept;

private:
	Memo &memo;
	idx_t session;
	unordered_set<idx_t> registered_groups;
	const vector<OptimizationContextId> empty_bucket;
};

} // namespace duckdb
