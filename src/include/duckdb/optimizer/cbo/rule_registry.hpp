#pragma once

#include "duckdb/optimizer/cbo/native_rule_adapter.hpp"
#include "duckdb/common/enums/optimizer_type.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/common/set.hpp"

namespace duckdb {

class Optimizer;
struct NativeRulePolicy;

enum class NativeRuleDependency : uint8_t {
	MEMO_VERSION,
	BINDING_EXPRESSIONS,
	//! Matched expressions and opaque input root types; input subtrees remain opaque.
	BINDING_REGION,
	//! Opaque children expose immutable layouts only; their expressions and estimates must not be inspected.
	BINDING_LAYOUTS
};

enum class NativeRuleClass : uint8_t { MANDATORY, NORMALIZE, EXPLORE, IMPLEMENT, FINALIZE };

struct NativeRuleContext {
	Optimizer &optimizer;
	const Memo &memo;
	SearchBudget &budget;
	optional_ptr<const NativeRulePolicy> policy = nullptr;
	bool OptimizerDisabled(OptimizerType type) const;
};

class NativeCandidateEmitter {
public:
	bool EmitPlanCandidate(NativeCandidatePlan plan, vector<idx_t> output_mapping = {});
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
	NativeCandidateEmitter(SearchBudget &budget, GroupExpressionId source);
	SearchBudget &budget;
	GroupExpressionId source;
	vector<Candidate> candidates;
};

struct NativeRuleDefinition {
	string name;
	NativeRuleClass category = NativeRuleClass::EXPLORE;
	NativeRuleDependency dependency = NativeRuleDependency::MEMO_VERSION;
	optional<OptimizerType> option;
	MemoPattern pattern;
	std::function<bool(const MemoBinding &, NativeRuleContext &)> legal;
	std::function<void(const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &)> generate;
};

class NativeRuleRegistry {
public:
	NativeRuleRegistry() = default;
	NativeRuleRegistry(const NativeRuleRegistry &) = delete;
	NativeRuleRegistry &operator=(const NativeRuleRegistry &) = delete;
	NativeRuleRegistry(NativeRuleRegistry &&) = delete;
	NativeRuleRegistry &operator=(NativeRuleRegistry &&) = delete;
	RuleId RegisterRule(NativeRuleDefinition rule);
	void Freeze();

private:
	friend class NativeRuleSearch;
	vector<NativeRuleDefinition> rules;
	bool frozen = false;
};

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
};

class NativeRuleSearch {
public:
	NativeRuleSearch(Optimizer &optimizer, Memo &memo, SearchBudget &budget, NativeRuleRegistry &registry,
	                 optional<NativeRulePolicy> policy = nullopt);
	NativeRuleSearch(const NativeRuleSearch &) = delete;
	NativeRuleSearch &operator=(const NativeRuleSearch &) = delete;
	NativeRuleSearch(NativeRuleSearch &&) = delete;
	NativeRuleSearch &operator=(NativeRuleSearch &&) = delete;
	SchedulerResult Explore(optional<GroupId> root = nullopt);
	const vector<NativeCandidateRecord> &GetCandidateRecords() const;
	const vector<NativeRuleTrigger> &GetRuleTriggers() const;

private:
	class ExplorationJob;
	class GroupExplorationJob;
	class ExpressionExplorationJob;
	class TransformationJob;
	SearchTaskId ScheduleGroup(GroupId group);
	SearchTaskId ScheduleExpression(GroupExpressionId expression);
	idx_t CurrentRevision();
	struct BindingKeyHash {
		idx_t operator()(const vector<idx_t> &key) const;
	};
	bool BuildBindingKey(const MemoBinding &binding, vector<idx_t> &key);
	bool ApplyRule(GroupExpressionId expression, RuleId rule);
	bool IsRuleEnabled(const NativeRuleDefinition &rule) const;

private:
	Optimizer &optimizer;
	Memo &memo;
	SearchBudget &budget;
	NativeRuleRegistry &registry;
	optional<NativeRulePolicy> policy;
	SearchScheduler scheduler;
	NativeCandidateSink sink;
	MemoExplorationRegistry exploration;
	vector<NativeRuleTrigger> triggers;
	unordered_set<vector<idx_t>, BindingKeyHash> generated_bindings;
	vector<bool> enabled_rules;
	unordered_map<idx_t, idx_t> revisions;
	idx_t next_revision = 0;
	bool running = false;
	bool failed = false;
};

} // namespace duckdb
