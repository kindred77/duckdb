#pragma once

#include "duckdb/optimizer/cbo/xforms/transform.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_adapter.hpp"
#include "duckdb/common/enums/optimizer_type.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/common/set.hpp"
#include "duckdb/common/map.hpp"

namespace duckdb {

enum class NativePhysicalImplementation : uint8_t;
class Optimizer;
class MemoSearch;
class NativeFilterProperties;
class NativeStatisticsProvider;
struct NativeStatisticsSnapshot;
class NativeStatisticsDependencies;
class NativeRuleSearch;
struct NativeCandidateWork;
struct SearchEnvironment;
struct NativeRulePolicy;

enum class NativeRuleDependency : uint8_t {
	MEMO_VERSION,
	BINDING_EXPRESSIONS,
	//! Matched expressions and opaque input root types; input subtrees remain opaque.
	BINDING_REGION,
	//! Opaque children expose immutable layouts only; their expressions and estimates must not be inspected.
	BINDING_LAYOUTS,
	//! Matched expressions and canonical statistics provenance; physical child alternatives remain opaque.
	BINDING_STATISTICS,
	//! Matched expressions plus all logical input alternatives and their output mappings.
	BINDING_FILTER_PROPERTIES
};

struct NativeRuleContext {
	NativeRuleContext(Optimizer &optimizer, const Memo &memo, SearchBudget &budget, NativeRuleSearch &search);

	Optimizer &optimizer;
	const Memo &memo;
	SearchBudget &budget;
	optional_ptr<const NativeRulePolicy> policy = nullptr;
	optional_ptr<NativeFilterProperties> filter_properties;
	//! Only for checks that remain valid for the lifetime of the suspended binding.
	using LegalityCheck = std::function<bool(NativeRuleContext &)>;
	optional_ptr<LegalityCheck> resume_legal;
	bool OptimizerDisabled(OptimizerType type) const;
	optional_ptr<const NativeStatisticsSnapshot> PreparedStatistics() const {
		return prepared_statistics.get();
	}
	NativeStatisticsProvider &GetStatistics();
	unordered_map<TableIndex, TableIndex> &GetDistinctBindings();
	//! Only for a new root whose output matches the source's output slots.
	TableIndex BindRootOutput(GroupExpressionId source, TableIndex generated);

private:
	friend class NativeRuleSearch;
	shared_ptr<const NativeStatisticsSnapshot> prepared_statistics;
	NativeRuleSearch &search;
};

class NativeCandidateEmitter {
public:
	using Generator = std::function<void(const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &)>;
	//! A resumable batch may also retain a private prefix of staged candidates.
	bool CanResumeBatch() const {
		return batch_work != nullptr;
	}
	void Suspend(Generator resume);
	bool EmitPlanCandidate(NativeCandidatePlan plan, vector<idx_t> output_mapping = {});
	//! Retain both objects in the generator if emission stops before staging.
	bool TryEmitPreparedPlan(NativeCandidatePlan &plan, vector<idx_t> &output_mapping);
	NativeCandidateEmitter(const NativeCandidateEmitter &) = delete;
	NativeCandidateEmitter &operator=(const NativeCandidateEmitter &) = delete;
	bool EmitCandidate(unique_ptr<NativeOperatorSnapshot> snapshot, vector<GroupId> children,
	                   vector<idx_t> output_mapping = {});

private:
	friend class NativeRuleSearch;
	struct Candidate {
		GroupExpressionId source;
		unique_ptr<NativeOperatorSnapshot> snapshot;
		vector<GroupId> children;
		vector<idx_t> output_mapping;
		optional<NativeCandidatePlan> plan;
	};
	NativeCandidateEmitter(SearchBudget &budget, GroupExpressionId source, optional_ptr<idx_t> deferred_work,
	                       optional_ptr<idx_t> batch_work);
	optional_ptr<idx_t> deferred_work;
	optional_ptr<idx_t> batch_work;
	SearchBudget &budget;
	GroupExpressionId source;
	vector<Candidate> candidates;
	Generator continuation;
};

enum class NativeRuleResult : uint8_t { COMPLETED, BINDING_LIMIT, WORK_LIMIT, BUDGET_EXHAUSTED, POLICY_STOP };

namespace cbo {

struct BindingSummary {
	idx_t visited = 0;
	idx_t applications = 0;
	idx_t results = 0;
};

struct BindingPolicy {
	bool apply_once = false;
	std::function<bool(const MemoBinding &, const BindingSummary &)> continue_after_output;

	bool CanStop() const {
		return apply_once || bool(continue_after_output);
	}
	bool Finish(BindingSummary &summary, const MemoBinding &binding, bool applied, idx_t outputs) const {
		++summary.visited;
		if (!applied) {
			return true;
		}
		++summary.applications;
		summary.results += outputs;
		return !apply_once && (!summary.results || !continue_after_output || continue_after_output(binding, summary));
	}
};

struct TransformDefinition {
	string name;
	MemoPattern pattern;
	BindingPolicy binding_policy;
	optional<TransformId> id;
	std::function<bool(optional<TransformId>)> compatible;
	optional<set<idx_t>> stages;
	bool AllowsStage(idx_t stage) const {
		return !stages || stages->count(stage);
	}
};

} // namespace cbo

struct NativeRuleDefinition : cbo::TransformDefinition {
	NativeRuleDependency dependency = NativeRuleDependency::MEMO_VERSION;
	optional<OptimizerType> option;
	//! Optional root restriction in addition to the binding pattern.
	set<LogicalOperatorType> root_types;
	optional<idx_t> binding_limit;
	optional<idx_t> work_limit;
	optional<idx_t> remaining_work_divisor;
	//! A fully bound generator can resume after staging a prefix without rerunning its legality check.
	bool resumable_batch = false;
	//! Completed bindings depend only on their recorded inputs, even across search stages.
	bool stage_independent = false;
	//! Prepare the root group after promise acceptance. Binding-only inputs are read lazily.
	bool prepare_group_statistics = false;
	//! Restrict statistics reads to opaque inputs whose representative has this type.
	optional<LogicalOperatorType> statistics_boundary_type;
	//! Read filter facts from the direct children of a matching root operator of this type.
	optional<LogicalOperatorType> filter_input_parent_type;
	//! Additional filter facts from groups that can be outside the matched subtree.
	std::function<vector<GroupId>(const MemoBinding &, const Memo &)> filter_inputs;
	//! Depends only on the immutable root snapshot, after type and arity matching.
	bool (*root_predicate)(const LogicalOperator &) = nullptr;
	//! May inspect only frozen original inputs, since eligibility is cached by expression identity.
	bool (*original_input_predicate)(const Memo &, GroupExpressionId) = nullptr;
	//! Reconsidered when the Memo changes.
	std::function<bool(GroupExpressionId, NativeRuleContext &)> promise;
	std::function<bool(const MemoBinding &, NativeRuleContext &)> legal;
	NativeCandidateEmitter::Generator generate;
};

namespace cbo {

struct CostMetadata;
struct PhysicalPublication;

//! Shared by all transforms targeting the same native execution and admission contract.
struct NativeFamilyDefinition {
	using Rejection = std::function<const char *(const LogicalOperator &, idx_t)>;
	NativeFamilyDefinition(NativePhysicalImplementation implementation, Rejection reject)
	    : implementation(implementation), reject(std::move(reject)) {
	}
	NativePhysicalImplementation implementation;
	Rejection reject;
};

struct PhysicalFamilyDefinition {
	shared_ptr<const NativeFamilyDefinition> native;
	shared_ptr<const PhysicalPublication> publication;
};

struct ImplementationResult {
	optional<ImplementationTemplate> value;
	bool more = false;
};

//! A physical alternative is emitted into the matched root group, never chosen by the rule.
struct ImplementationRule : TransformDefinition {
	PhysicalOperatorId family;
	std::function<bool(const LogicalOperator &, idx_t)> legal;
	std::function<bool(const Memo &, const MemoBinding &)> legal_binding;
	vector<PhysicalOperatorId> additional_families;
	std::function<ImplementationResult(const Memo &, const MemoBinding &, idx_t)> generate;
	bool Produces(PhysicalOperatorId id) const {
		return family == id ||
		       std::find(additional_families.begin(), additional_families.end(), id) != additional_families.end();
	}

	shared_ptr<const PhysicalPublication> publication;
	idx_t publication_transform = 0;

	using ChildPredicate = std::function<bool(const LogicalOperator &, const LogicalOperator &)>;
	//! Optional eligibility proofs that require Memo scope or a concrete search environment.
	std::function<bool(const CostMetadata &, GroupExpressionId, NativeCandidateWork &)> eligible;
	ChildPredicate first_input;
	bool requires_staged_input = false;
	shared_ptr<const NativeFamilyDefinition> definition;
	//! A standalone guarantee for rewrites that cannot rely on a later Memo match.
	bool standalone = false;
	//! Additional checks for inputs whose legality depends on the complete logical plan.
	std::function<bool(const LogicalOperator &, idx_t)> preflight;

	bool Matches(const LogicalOperator &op, idx_t arity) const;
	ImplementationResult Next(const Memo &memo, const MemoBinding &binding, idx_t position) const;
};

} // namespace cbo

class NativeRuleRegistry {
public:
	NativeRuleRegistry() = default;
	NativeRuleRegistry(const NativeRuleRegistry &) = delete;
	NativeRuleRegistry &operator=(const NativeRuleRegistry &) = delete;
	NativeRuleRegistry(NativeRuleRegistry &&) = delete;
	NativeRuleRegistry &operator=(NativeRuleRegistry &&) = delete;
	bool Compatible(const cbo::TransformDefinition &rule, const Memo &memo, GroupExpressionId expression) const;
	RuleId RegisterBuiltin(NativeRuleDefinition rule);
	void RegisterBuiltin(cbo::ImplementationRule rule);
	cbo::TransformSet ExplorationStage(const vector<bool> &enabled) const;
	vector<RuleId> ExplorationCandidates(LogicalOperatorType root, const cbo::TransformSet &stage) const;
	vector<reference<const cbo::ImplementationRule>> ImplementationCandidates(LogicalOperatorType root,
	                                                                          idx_t stage = 0) const;
	RuleId RegisterRule(NativeRuleDefinition rule);
	void RegisterImplementation(cbo::ImplementationRule rule);
	bool CanImplement(const LogicalOperator &op) const;
	void RegisterPublication(cbo::PhysicalPublication snapshot);
	optional_ptr<const cbo::PhysicalFamilyDefinition> FindFamily(PhysicalOperatorId family) const;
	const vector<cbo::ImplementationRule> &Implementations() const;
	bool HasOnlyBuiltinTransforms() const {
		return frozen && slots.size() == idx_t(cbo::TransformId::BUILTIN_COUNT);
	}
	idx_t GetRuleCount() const;
	const string &GetRuleName(RuleId rule) const;
	const NativeRuleDefinition &GetExplorationRule(RuleId rule) const {
		return rules.at(rule.index);
	}
	void Freeze();

private:
	friend class NativeRuleSearch;
	cbo::TransformSet Candidates(LogicalOperatorType root, const cbo::TransformSet &stage) const;
	vector<idx_t> slots;
	cbo::TransformSet exploration;
	cbo::TransformSet implementation;
	cbo::TransformSet unrestricted;
	map<idx_t, cbo::TransformSet> stage_implementations;
	cbo::TransformSet wildcard;
	map<LogicalOperatorType, cbo::TransformSet> extensions;
	vector<NativeRuleDefinition> rules;
	unordered_map<idx_t, cbo::PhysicalFamilyDefinition> families;
	vector<cbo::ImplementationRule> implementations;
	bool frozen = false;
};

void RegisterNativeImplementationRules(NativeRuleRegistry &registry);
const NativeRuleRegistry &DefaultImplementationRules();

struct NativeRuleTrigger {
	RuleId rule;
	GroupId group;
	GroupExpressionId expression;
	idx_t memo_version;
	bool legal = false;
	idx_t candidates = 0;
	bool completed = false;
};

struct NativeRulePolicy {
	bool enabled = true;
	set<OptimizerType> disabled;
	optional<idx_t> binding_limit;
	optional<idx_t> work_limit;
};

class NativeRuleSearch {
public:
	NativeRuleSearch(Optimizer &optimizer, Memo &memo, SearchBudget &budget, NativeRuleRegistry &registry,
	                 optional<NativeRulePolicy> policy = nullopt,
	                 optional_ptr<NativeStatisticsProvider> statistics = nullptr,
	                 NativeRuleHistory history = NativeRuleHistory::KEEP);
	~NativeRuleSearch();
	NativeRuleSearch(const NativeRuleSearch &) = delete;
	NativeRuleSearch &operator=(const NativeRuleSearch &) = delete;
	NativeRuleSearch(NativeRuleSearch &&) = delete;
	NativeRuleSearch &operator=(NativeRuleSearch &&) = delete;
	SchedulerResult Explore(optional<GroupId> root = nullopt);
	const vector<NativeCandidateRecord> &GetCandidateRecords() const;
	const vector<NativeRuleTrigger> &GetRuleTriggers() const;

	vector<bool> GetEnabledExplorationRules() const;
	NativeRuleResult ApplyRule(GroupExpressionId expression, RuleId rule);
	void ValidateSession(const Memo &memo, const SearchBudget &budget) const;
	MemoSearch &GetMemoSearch();

private:
	friend class MemoSearch;
	friend struct NativeRuleContext;
	//! Only type and arity are shared across entries in the dispatch cache.
	bool RuleMatchesShape(LogicalOperatorType type, idx_t child_count, RuleId rule) const;
	bool RootEligible(GroupExpressionId expression, RuleId rule) const;
	NativeStatisticsProvider &GetStatistics();
	struct GroupDependency {
		GroupPropertyVersion version;
		idx_t owner_identity;
		idx_t id;
	};
	struct GroupDependencyProgress {
		GroupDependency dependency;
		vector<idx_t> signature;
		GroupId canonical;
		optional<MemoSlotMapping> slots;
		unique_ptr<Memo::SlotMappingProgress> mapping;
		idx_t next_slot = 0;
		idx_t next_member = 0;
	};
	struct ApplicationKeyProgress {
		enum class Phase : uint8_t { GROUPS, PROPERTIES, STATISTICS };
		Phase phase = Phase::GROUPS;
		idx_t epoch = DConstants::INVALID_INDEX;
		idx_t next_input = 0;
		vector<idx_t> key;
		optional<GroupDependencyProgress> group;
	};
	struct ApplicationGroup {
		bool members;
		idx_t signature;
	};
	struct ApplicationCheckpoint {
		map<idx_t, ApplicationGroup> groups;
		set<idx_t> properties;
		map<idx_t, shared_ptr<const NativeStatisticsDependencies>> statistics;
		vector<idx_t> key;
		unique_ptr<ApplicationKeyProgress> review;
		optional<GroupPropertyVersion> checked_properties;
		idx_t checked_version = DConstants::INVALID_INDEX;
		idx_t source_identity = DConstants::INVALID_INDEX;
		bool complete = false;
	};
	struct ExplorationDependencyProgress {
		optional_idx next_input;
		optional_idx next_auxiliary;
	};
	//! An incomplete application checked before dispatch.
	struct ApplicationCheck {
		idx_t memo_revision;
		idx_t application_revision;
	};
	struct BindingKeyHash {
		idx_t operator()(const vector<idx_t> &key) const;
	};
	struct BindingHistory {
		explicit BindingHistory(idx_t stage) : stage(stage) {
		}
		void Append(idx_t value);
		bool AppendFilter(NativeFilterProperties &properties, GroupId group);
		void AppendStatistics(shared_ptr<const NativeStatisticsDependencies> dependencies);
		hash_t GetHash() const;
		const vector<idx_t> &GetKey() const {
			return key;
		}
		const vector<shared_ptr<const NativeStatisticsDependencies>> &GetDependencies() const {
			return statistics;
		}
		const idx_t stage;
		bool operator==(const BindingHistory &other) const {
			return stage == other.stage && key == other.key && statistics == other.statistics;
		}

	private:
		vector<idx_t> key;
		vector<shared_ptr<const NativeStatisticsDependencies>> statistics;
		hash_t hash = 0;
	};
	// Unchanged bindings can belong to both the published and the pending history.
	struct FrozenBinding {
		shared_ptr<const BindingHistory> history;
		GroupPropertyVersion root;

		bool operator==(const FrozenBinding &other) const {
			return history == other.history ||
			       (history->GetHash() == other.history->GetHash() && *history == *other.history);
		}
	};
	struct BindingHistoryHash {
		hash_t operator()(const FrozenBinding &binding) const {
			return binding.history->GetHash();
		}
	};
	using BindingHistories = unordered_set<FrozenBinding, BindingHistoryHash>;
	struct BindingNodeProgress {
		bool started = false;
		Memo::ResolutionProgress resolution;
		unique_ptr<Memo::SlotMappingProgress> mapping;
	};
	struct BindingNormalization {
		BindingNormalization(idx_t version, idx_t revision, BindingHistories::const_iterator next)
		    : version(version), revision(revision), next(next) {
		}
		idx_t version;
		idx_t revision;
		BindingHistories normalized;
		BindingHistories::const_iterator next;
		BindingNodeProgress node;
		shared_ptr<BindingHistory> history;
		idx_t offset = 1;
		struct Parent {
			idx_t offset;
			idx_t remaining;
		};
		vector<Parent> parents;
		idx_t column = 0;
		GroupId opaque_input;
		idx_t next_statistics = 0;
	};
	struct RuleBindings {
		explicit RuleBindings(idx_t version) : version(version) {
		}
		BindingHistories entries;
		unique_ptr<BindingNormalization> normalization;
		idx_t version;
	};
	struct BindingKeyProgress {
		BindingNodeProgress node;
		shared_ptr<BindingHistory> history;
		//! Entries borrow from the application's pending binding.
		vector<reference<const MemoBinding>> pending;
		vector<GroupId> inputs;
		vector<GroupId> additional_filter_inputs;
		idx_t next_input = 0;
		bool filter_inputs_read = false;
		bool may_have_aliases = false;

		void Reset();
	};
	//! One in-flight application, owned by the job responsible for completing it.
	struct ApplicationProgress {
		unique_ptr<NativeBindingCursor> cursor;
		optional<MemoBinding> binding;
		BindingKeyProgress binding_key;
		vector<NativeCandidateEmitter::Candidate> staged;
		vector<FrozenBinding> completed_bindings;
		RuleId rule;
		GroupId target;
		NativeRuleResult publication_result = NativeRuleResult::COMPLETED;
		idx_t next_candidate = 0;
		idx_t next_history = 0;
		NativeCandidateSink::PublicationProgress publication;
		idx_t generation_work = 0;
		optional<idx_t> remaining_rule_work;
		cbo::BindingSummary bindings;
		idx_t batch_candidates = 0;
		idx_t batch_work = 0;
		optional<NativeRuleTrigger> pending_trigger;
		NativeRuleContext::LegalityCheck resume_legal;
		NativeCandidateEmitter::Generator resume_generation;
		idx_t memo_version = 0;
		idx_t memo_revision = 0;
		idx_t scope = 0;
	};
	bool AppendBindingNode(GroupId group, GroupExpressionId expression, idx_t arity, BindingHistory &history,
	                       BindingNodeProgress &node);
	FrozenBinding FreezeBinding(shared_ptr<const BindingHistory> history) const;
	bool NormalizeGeneratedBindings(RuleBindings &bindings);
	optional<GroupId> NormalizeOpaqueInput(GroupId group, const BindingHistory &entry, BindingNormalization &progress);
	optional<bool> NormalizeBindingHistory(const BindingHistory &entry, BindingNormalization &progress);
	bool BuildBindingKey(const NativeRuleDefinition &rule, BindingKeyProgress &progress, bool check_aliases);
	bool ReadStatisticsDependencies(BindingKeyProgress &progress,
	                                optional_ptr<ApplicationCheckpoint> checkpoint = nullptr);
	bool BuildFilterPropertiesKey(const MemoBinding &binding, const NativeRuleDefinition &rule,
	                              BindingKeyProgress &progress,
	                              optional_ptr<ApplicationCheckpoint> checkpoint = nullptr);
	optional<idx_t> ReadApplicationGroup(GroupId group, bool members, optional<GroupDependencyProgress> &pending);
	optional<bool> ReviewApplicationKey(const ApplicationCheckpoint &checkpoint, ApplicationKeyProgress &progress);
	bool BuildApplicationKey(const ApplicationCheckpoint &checkpoint, ApplicationKeyProgress &progress);
	bool HasGlobalExplorationDependency(RuleId rule) const;
	bool HasStatisticsExplorationDependency(RuleId rule) const;
	void ValidateExplorationScope();
	optional<bool> AppendExplorationDependencies(GroupExpressionId expression, RuleId rule,
	                                             map<idx_t, GroupPropertyVersion> &dependencies,
	                                             ExplorationDependencyProgress &progress);
	optional<bool> CanSkipApplication(GroupExpressionId expression, RuleId rule,
	                                  optional_ptr<optional<ApplicationCheck>> checked = nullptr);
	optional<bool> CheckApplicationComplete(GroupExpressionId expression, RuleId rule);
	NativeRuleResult ApplyRule(GroupExpressionId expression, RuleId rule, idx_t stage,
	                           optional<ApplicationCheck> checked = nullopt,
	                           optional_ptr<unique_ptr<ApplicationProgress>> continuation = nullptr);
	bool IsCurrentApplication(const ApplicationProgress &progress) const;
	bool PublishCandidates(ApplicationProgress &progress);
	NativeRuleResult PublishApplication(unique_ptr<ApplicationProgress> progress,
	                                    unique_ptr<ApplicationProgress> &continuation);
	optional<NativeRuleResult> ResumePublication(unique_ptr<ApplicationProgress> &continuation);
	void ResetApplications() noexcept;

	bool IsRuleEnabled(const NativeRuleDefinition &rule) const;

private:
	Optimizer &optimizer;
	Memo &memo;
	SearchBudget &budget;
	const NativeRuleRegistry &registry;
	optional<NativeRulePolicy> policy;
	// Only standalone exploration owns a scheduler. SearchEngine supplies its own jobs.
	unique_ptr<SearchScheduler> standalone_scheduler;
	NativeCandidateSink sink;
	unique_ptr<MemoSearch> standalone_jobs;
	unique_ptr<NativeFilterProperties> filter_properties;
	unique_ptr<NativeStatisticsProvider> owned_statistics;
	optional_ptr<NativeStatisticsProvider> statistics_provider;
	vector<NativeRuleTrigger> triggers;
	unordered_map<idx_t, TableIndex> root_outputs;
	//! Private deduplication tables per source table, shared across equivalent inputs.
	unordered_map<TableIndex, TableIndex> distinct_bindings;
	unordered_map<idx_t, RuleBindings> generated_bindings;
	unordered_map<idx_t, unordered_map<idx_t, ApplicationCheckpoint>> completed_applications;
	idx_t application_revision = 0;
	idx_t application_scope = 0;
	map<pair<idx_t, bool>, GroupDependency> group_dependency_ids;
	unordered_map<vector<idx_t>, idx_t, BindingKeyHash> group_dependency_keys;
	bool applying = false;
	bool running = false;
	bool failed = false;
};

} // namespace duckdb
