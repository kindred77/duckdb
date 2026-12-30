#pragma once

#include "duckdb/common/list.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/optimizer/cbo/cost/cost_model.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"

namespace duckdb {

namespace cbo {
struct ExecutionRegistration;
struct ImplementationMatcher;
struct CandidatePreparation;
} // namespace cbo
class NativeRuleSearch;
struct SearchTaskProfile;

struct ImplementationId : public TypedIndex<ImplementationId> {
	using TypedIndex::TypedIndex;
};

struct SearchStageId : public TypedIndex<SearchStageId> {
	using TypedIndex::TypedIndex;
};

struct SearchStage {
	SearchStageId id;
	//! Unset selects all query-enabled exploration rules; an empty set selects none.
	optional<vector<RuleId>> exploration_rules;
	optional<idx_t> optional_work_limit;
	optional<double> cost_threshold;
	optional<idx_t> time_limit_ms;
	//! Remaining stages only recover from an incomplete search.
	bool stop_on_completion = false;
	//! A pricing-only recovery stage may finish the preceding stage's pending costs under their original keys.
	bool resume_pricing = false;
	//! Throw for invalid stages and report whether any stage requests logical exploration.
	static bool Validate(const vector<SearchStage> &stages, idx_t rule_count, SearchBudget &budget);
};

enum class OptimizationContextState : uint8_t { UNOPTIMIZED, OPTIMIZING, OPTIMIZED };
enum class CostContextState : uint8_t { UNCOSTED, COSTING, COSTED };

enum class GroupOptimizationState : uint8_t { INITIALIZED, OPTIMIZING_CHILDREN, DAMPING_LEVEL, COMPLETED };
enum class ExpressionOptimizationState : uint8_t {
	INITIALIZED,
	OPTIMIZING_CHILDREN,
	CHILDREN_OPTIMIZED,
	ENFORCED_PROPERTIES_CHECKED,
	SELF_OPTIMIZED,
	COMPLETED,
	OPTIMIZING_REFINED_INPUT
};

struct SearchEnvironment {
	LocalTopology topology;
	CostResources resources;
	idx_t correlation = 0;
	idx_t configuration = 0;
	idx_t capabilities = 0;
	idx_t resource_version = 0;
	double executions = 1;
	bool operator==(const SearchEnvironment &other) const;
};

struct RequiredRelationalProperties {
	vector<PropertyColumn> statistics_columns;
	bool operator==(const RequiredRelationalProperties &other) const;
};

struct StatisticsContextInput {
	shared_ptr<const NativeStatisticsSnapshot> selected;
	shared_ptr<const NativeStatisticsSnapshot> baseline;
	idx_t depth = 1;
	bool operator==(const StatisticsContextInput &other) const;
};

struct CTEStatisticsInput {
	TableIndex cte;
	shared_ptr<const NativeStatisticsSnapshot> selected;
	shared_ptr<const NativeStatisticsSnapshot> baseline;
	bool operator==(const CTEStatisticsInput &other) const;
};

struct CostContext;
namespace cbo {
class PhysicalBinding;
}

struct CTEPlanInput {
	TableIndex cte;
	shared_ptr<const CostContext> producer;
	CTEExecutionPolicy execution_policy = CTEExecutionPolicy::ADAPTIVE;
	bool operator==(const CTEPlanInput &other) const;
};

struct OptimizationInputs {
	RequiredRelationalProperties relational;
	vector<StatisticsContextInput> outer_statistics;
	vector<CTEStatisticsInput> cte_statistics;
	vector<CTEPlanInput> cte_plans;
	bool operator==(const OptimizationInputs &other) const;
};

struct OptimizationContextKey {
	GroupId group;
	RequiredProperties required;
	StatisticsVersion statistics {};
	idx_t implementations = 0;
	SearchEnvironment environment;
	SearchStageId stage = SearchStageId(0);
	OptimizationInputs inputs;
	bool operator==(const OptimizationContextKey &other) const;
};

struct CostContextId : public TypedIndex<CostContextId> {
	using TypedIndex::TypedIndex;
};

struct PlanStatistics {
	shared_ptr<const NativeStatisticsSnapshot> current;
	shared_ptr<const NativeStatisticsSnapshot> baseline;
};

struct CostContext {
	explicit CostContext(shared_ptr<const OptimizationContextKey> key_p) : key(std::move(key_p)) {
		D_ASSERT(key);
	}

	CostContextState state = CostContextState::UNCOSTED;
	bool pruned = false;
	bool statistics_refined = false;
	bool derive_plan_statistics = false;
	idx_t optimization_request = 0;
	CostInput input;
	shared_ptr<const NativeStatisticsSnapshot> statistics;
	shared_ptr<const NativeStatisticsSnapshot> baseline_statistics;
	OptimizationContextId context;
	shared_ptr<const cbo::ExecutionRegistration> registration;
	//! A selected plan can outlive the request table that assigned its context ID.
	shared_ptr<const OptimizationContextKey> key;
	ImplementationId implementation;
	GroupExpressionId expression;
	GroupExpressionId physical_expression;
	bool enforcer = false;
	DerivedProperties properties;
	CostEstimate cost;
	vector<shared_ptr<const CostContext>> children;
	//! Session-local identity for bounded comparisons of shared selection graphs.
	CostContextId id;
	shared_ptr<const cbo::PhysicalBinding> parameters;
	void DeriveStatistics(const Memo &memo, NativeStatisticsProvider &provider, SearchBudget &budget);
	bool OwnsStatistics() const;
	CostRelation SelectedRelation() const;
	CostInput PrepareLocalInput(const cbo::PhysicalOperator &op) const;
	void RefineStatistics(const PlanStatistics &statistics, SearchBudget &budget);
	bool IsExecutable() const {
		return state == CostContextState::COSTED && !pruned && cost.feasible && statistics && baseline_statistics;
	}

private:
	friend class SearchEngine;
	shared_ptr<const NativeStatisticsSnapshot> group_statistics;
};

struct SearchCandidate;

struct OptimizationContext {
	explicit OptimizationContext(OptimizationContextKey &&key_p)
	    : key(make_shared_ptr<const OptimizationContextKey>(std::move(key_p))) {
	}

	shared_ptr<const OptimizationContextKey> key;
	OptimizationContextState state = OptimizationContextState::UNOPTIMIZED;
	shared_ptr<const CostContext> best;
	vector<shared_ptr<const CostContext>> cost_contexts;
	shared_ptr<const CostContext> seed_plan;
	using Frontier = list<shared_ptr<const CostContext>>;
	Frontier frontier;
	vector<GroupExpressionId> enforcers;
	bool seeded = false;

private:
	friend class SearchEngine;
	//! A frontier searched under a root price cannot answer an independent request.
	OptimizationContextId cost_objective;
	//! A new scheduler may reuse a task ID after a stage is abandoned.
	idx_t task_run = 0;
	SearchTaskId optimization_task;
	unique_ptr<SearchCandidate> prepared_seed;
	//! Keep insertion order for parents and stable positions for dominance checks.
	using PeerGroup = vector<Frontier::iterator>;
	unordered_map<hash_t, vector<PeerGroup>> frontier_index;
};

struct ChildOptimizationRequest {
	ChildOptimizationRequest(RequiredProperties required) : required(std::move(required)) {
	}
	RequiredProperties required;
	optional<SearchEnvironment> environment;
	optional<OptimizationInputs> inputs;
};

namespace cbo {

//! Borrowed only while deriving one child request. Slot order is independent of scheduling order.
struct InputRequestContext {
	idx_t slot;
	idx_t request;
	GroupExpressionId expression;
	const OptimizationContextKey &parent;
	const vector<shared_ptr<const CostContext>> &selected;
	NativeStatisticsProvider &statistics;

	const shared_ptr<const CostContext> &Producer(idx_t index) const {
		if (index == slot || index >= selected.size() || !selected[index] || !selected[index]->statistics ||
		    !selected[index]->baseline_statistics) {
			throw InternalException("Physical input requires a selected producer statistics pair");
		}
		return selected[index];
	}
};

} // namespace cbo

struct FinalizedCandidate {
	ImplementationId implementation;
	DerivedProperties properties;
	CostInput cost;
	optional<PlanStatistics> statistics;
	shared_ptr<const cbo::PhysicalBinding> parameters;
	shared_ptr<const cbo::ExecutionRegistration> registration;
};

namespace cbo {
class InputPolicy {
public:
	virtual ~InputPolicy() = default;
	virtual ChildOptimizationRequest Request(idx_t slot, const OptimizationContextKey &parent,
	                                         const vector<shared_ptr<const CostContext>> &selected) const = 0;
};

class StatisticsDemand {
public:
	virtual ~StatisticsDemand() = default;
	virtual void Apply(idx_t slot, const OptimizationContextKey &parent, ChildOptimizationRequest &result) const = 0;
};

class PropertyDerivation {
public:
	virtual ~PropertyDerivation() = default;
	virtual DerivedProperties Derive(const RequiredProperties &required,
	                                 const vector<reference<const DerivedProperties>> &children) const = 0;
};

class QuoteState {
public:
	virtual ~QuoteState() = default;
};
class QuoteProgram {
public:
	virtual ~QuoteProgram() = default;
	virtual optional<FinalizedCandidate> Evaluate(const CostContext &owner, SearchBudget &budget, bool initial,
	                                              unique_ptr<QuoteState> &progress) const = 0;
};

//! A request can be copied into a different job. Only the immutable pricing program follows it.
class CostEvaluation {
public:
	CostEvaluation() = default;
	explicit CostEvaluation(shared_ptr<const QuoteProgram> program) : program(std::move(program)) {
	}
	CostEvaluation(const CostEvaluation &other) : program(other.program) {
	}
	CostEvaluation &operator=(const CostEvaluation &other) {
		if (this != &other) {
			progress.reset();
			program = other.program;
		}
		return *this;
	}
	CostEvaluation(CostEvaluation &&) = default;
	CostEvaluation &operator=(CostEvaluation &&) = default;
	explicit operator bool() const {
		return bool(program);
	}
	optional<FinalizedCandidate> Evaluate(const CostContext &owner, SearchBudget &budget, bool initial) const {
		return program->Evaluate(owner, budget, initial, progress);
	}

private:
	shared_ptr<const QuoteProgram> program;
	mutable unique_ptr<QuoteState> progress;
};
} // namespace cbo

struct SearchCandidate {
	optional<cbo::TransformId> source_transform;
	shared_ptr<const cbo::PhysicalOperator> op;
	bool derive_plan_statistics = false;
	idx_t optimization_request = 0;
	ImplementationId implementation;
	PhysicalOperatorId physical_operator;
	GroupExpressionId expression;
	GroupExpressionId physical_expression;
	//! Pricing may rebind the implementation, so identify the seed by its cost context.
	CostContextId prepared_seed_id;
	//! The provider validates a fixed native implementation before marking this true.
	bool executable = false;
	//! The seed supplies the entire preparation batch for this physical template and request.
	bool complete_for_template = false;
	bool enforcer = false;
	vector<GroupId> children;
	//! Physical child slots in optimization order; empty means increasing slot order.
	vector<idx_t> child_optimization_order;
	CostInput cost;

	cbo::CostEvaluation pricing;
	shared_ptr<const cbo::InputPolicy> inputs;
	shared_ptr<const cbo::StatisticsDemand> statistics_demand;
	optional<pair<idx_t, RequiredProperties>> refined_input;
	ChildOptimizationRequest RequestChild(NativeStatisticsProvider &statistics, idx_t slot,
	                                      const OptimizationContextKey &parent,
	                                      const vector<shared_ptr<const CostContext>> &selected) const;
	shared_ptr<const cbo::PropertyDerivation> properties;
	shared_ptr<const cbo::PhysicalBinding> parameters;
	vector<idx_t> GetChildOptimizationOrder() const;
};

struct SearchCandidateBatch {
	vector<SearchCandidate> candidates;
	bool complete = true;
};

//! Owned by one implementation job for a single logical expression and provider version.
struct ImplementationTemplateCursor {
	bool more_rules = false;
	idx_t released = 0;
	void CheckCapacity() const {
		if (expressions.size() >= ImplementationTemplate::MAX_TEMPLATES - released) {
			throw InvalidInputException("CBO implementation template limit exceeded");
		}
	}
	void ReleaseRule() {
		released += expressions.size();
		vector<ImplementationTemplate>().swap(expressions);
		more_rules = false;
	}
	idx_t stage = 0;
	vector<ImplementationTemplate> expressions;

private:
	friend struct cbo::ImplementationMatcher;
	struct State {
		virtual ~State() = default;
	};
	unique_ptr<State> progress;
};

//! A suspended request belongs to its scheduling job. Discarding the job cancels its private work.
struct RequestCursor {
	idx_t stage = 0;
	bool Suspended() const {
		return bool(progress);
	}

private:
	friend struct cbo::CandidatePreparation;
	struct State {
		virtual ~State() = default;
	};
	unique_ptr<State> progress;
};

class PhysicalCandidateProvider {
public:
	virtual ~PhysicalCandidateProvider() = default;
	//! Multi-input child costs bound every enclosing plan and skipping a prefix cannot suppress other requests.
	virtual bool CanBoundRootCost(const OptimizationContextKey &root) const {
		return false;
	}
	//! Changes when the available implementations or their semantics change, not for cache population.
	virtual idx_t GetVersion() const = 0;
	//! Bounded incumbent choices. A previous binding identifies a family only, never reusable prices or parameters.
	virtual vector<SearchCandidate> GetSeedCandidates(GroupId group, const RequiredProperties &required,
	                                                  const SearchEnvironment &environment, SearchBudget &budget,
	                                                  optional_ptr<const cbo::PhysicalBinding> previous = nullptr) = 0;
	//! Return false at a budget stop. Consume and release a completed batch before continuing with more rules.
	virtual bool AppendImplementationTemplates(GroupExpressionId expression, SearchBudget &budget,
	                                           ImplementationTemplateCursor &cursor) = 0;
	virtual SearchCandidateBatch PrepareCandidate(GroupExpressionId physical, const RequiredProperties &required,
	                                              const SearchEnvironment &environment, SearchBudget &budget,
	                                              optional_ptr<RequestCursor> cursor = nullptr) = 0;
	virtual SearchCandidateBatch GetEnforcers(const CostContext &selected, SearchBudget &budget,
	                                          optional_ptr<RequestCursor> cursor = nullptr) {
		return {};
	}
};

enum class SearchOutcome : uint8_t {
	COMPLETED,
	NO_FEASIBLE_PLAN,
	BUDGET_WITH_PLAN,
	BUDGET_WITHOUT_PLAN,
	STAGE_LIMIT_WITH_PLAN,
	STAGE_LIMIT_WITHOUT_PLAN,
	COST_THRESHOLD_WITH_PLAN,
	STAGE_TIMEOUT_WITH_PLAN,
	STAGE_TIMEOUT_WITHOUT_PLAN
};

struct SearchResult {
	SearchOutcome outcome;
	shared_ptr<const CostContext> best;
};

struct SearchStageResult {
	SearchStageId stage;
	SearchResult result;
	vector<bool> exploration_rules;
	idx_t optional_work = 0;
};

class SearchEngine {
public:
	enum class CostHistory : uint8_t { DISCARD, KEEP };

public:
	SearchEngine(Memo &memo, NativeStatisticsProvider &statistics, SearchBudget &budget,
	             PhysicalCandidateProvider &implementations, bool enable_pruning = true,
	             idx_t maximum_contexts = 100000, optional_ptr<NativeRuleSearch> rules = nullptr,
	             bool collect_trace = false, optional_ptr<SearchTaskProfile> profile = nullptr,
	             CostHistory history = CostHistory::KEEP);
	~SearchEngine();
	SearchEngine(const SearchEngine &) = delete;
	SearchEngine &operator=(const SearchEngine &) = delete;
	shared_ptr<const CostContext> CreateIncumbent(GroupId group, RequiredProperties required,
	                                              SearchEnvironment environment = {},
	                                              SearchStageId stage = SearchStageId(0),
	                                              OptimizationInputs inputs = {});
	SearchResult Optimize(GroupId group, RequiredProperties required, SearchEnvironment environment = {},
	                      SearchStageId stage = SearchStageId(0), OptimizationInputs inputs = {});
	//! Share completed roots only when implementation availability and pricing are stage independent.
	enum class StagePricing : uint8_t { PER_STAGE, INVARIANT };
	SearchResult OptimizeStages(GroupId group, RequiredProperties required, const vector<SearchStage> &stages,
	                            SearchEnvironment environment = {}, OptimizationInputs inputs = {},
	                            StagePricing pricing = StagePricing::PER_STAGE);
	const vector<SearchStageResult> &GetStageResults() const;
	const OptimizationContext &GetOptimizationContext(OptimizationContextId id) const;
	MemoState GetMemoState(GroupId group) const;
	const vector<SearchEvent> &GetJobEvents() const;
	idx_t GetContextCount() const;
	idx_t GetPrunedCandidateCount() const;
	idx_t GetFrontierComparisonCount() const;

private:
	SearchResult OptimizeStage(GroupId group, RequiredProperties required, SearchEnvironment environment,
	                           const SearchStage &stage, const vector<bool> &exploration_rules,
	                           OptimizationInputs inputs);
	struct State;
	unique_ptr<State> state;
};

} // namespace duckdb
