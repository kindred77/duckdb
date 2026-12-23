#pragma once

#include "duckdb/common/list.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/optimizer/cbo/cost_model.hpp"
#include "duckdb/optimizer/cbo/statistics_provider.hpp"

namespace duckdb {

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
	static void Validate(const vector<SearchStage> &stages, idx_t rule_count, SearchBudget &budget);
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
	OPTIMIZING_CTE_PRODUCER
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
	CostContextState state = CostContextState::UNCOSTED;
	bool pruned = false;
	bool statistics_refined = false;
	bool derive_plan_statistics = false;
	idx_t optimization_request = 0;
	CostInput input;
	shared_ptr<const NativeStatisticsSnapshot> statistics;
	shared_ptr<const NativeStatisticsSnapshot> baseline_statistics;
	OptimizationContextId context;
	OptimizationContextKey key;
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
	OptimizationContextKey key;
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
};

struct SearchCandidate {
	shared_ptr<const cbo::PhysicalOperator> op;
	bool derive_plan_statistics = false;
	idx_t optimization_request = 0;
	ImplementationId implementation;
	PhysicalOperatorId physical_operator;
	GroupExpressionId expression;
	GroupExpressionId physical_expression;
	//! The provider validates a fixed native implementation before marking this true.
	bool executable = false;
	//! The seed supplies the entire preparation batch for this physical template and request.
	bool complete_for_template = false;
	bool enforcer = false;
	vector<GroupId> children;
	//! Physical child slots in optimization order; empty means increasing slot order.
	vector<idx_t> child_optimization_order;
	CostInput cost;
	//! Freeze child-dependent implementation parameters before validating properties or comparing costs.
	std::function<optional<FinalizedCandidate>(const CostContext &, SearchBudget &, bool)> finalize;
	//! Selected children occupy physical slots; children not yet selected are null.
	std::function<ChildOptimizationRequest(idx_t, const OptimizationContextKey &,
	                                       const vector<shared_ptr<const CostContext>> &)>
	    child_request;
	std::function<void(idx_t, const OptimizationContextKey &, ChildOptimizationRequest &)> request_statistics;
	ChildOptimizationRequest RequestChild(NativeStatisticsProvider &statistics, idx_t slot,
	                                      const OptimizationContextKey &parent,
	                                      const vector<shared_ptr<const CostContext>> &selected) const;
	std::function<DerivedProperties(const RequiredProperties &, const vector<reference<const DerivedProperties>> &)>
	    derive;
	//! Immutable parameters provided by the native implementation provider.
	shared_ptr<const cbo::PhysicalBinding> parameters;
	vector<idx_t> GetChildOptimizationOrder() const;
};

struct SearchCandidateBatch {
	vector<SearchCandidate> candidates;
	bool complete = true;
};

struct ImplementationTemplateBatch {
	vector<ImplementationTemplate> expressions;
	bool complete = true;
};

//! Owned by one implementation job for a single logical expression and provider version.
struct ImplementationTemplateCursor {
	vector<ImplementationTemplate> expressions;
	idx_t next_input = 0;
};

class PhysicalCandidateProvider {
public:
	virtual ~PhysicalCandidateProvider() = default;
	//! Changes when the available implementations or their semantics change, not for cache population.
	virtual idx_t GetVersion() const = 0;
	virtual OptimizationLevel GetOptimizationLevel(GroupExpressionId expression,
	                                               PhysicalOperatorId implementation) const {
		return OptimizationLevel::LOW;
	}
	virtual optional<SearchCandidate> GetSeedCandidate(GroupId group, const RequiredProperties &required,
	                                                   const SearchEnvironment &environment, SearchBudget &budget) = 0;
	//! A bounded set of native incumbent choices, independent of optional exploration.
	virtual vector<SearchCandidate> GetSeedCandidates(GroupId group, const RequiredProperties &required,
	                                                  const SearchEnvironment &environment, SearchBudget &budget) {
		vector<SearchCandidate> result;
		auto seed = GetSeedCandidate(group, required, environment, budget);
		if (seed) {
			result.push_back(std::move(*seed));
		}
		return result;
	}
	ImplementationTemplateBatch GetImplementationTemplates(GroupExpressionId expression, SearchBudget &budget) {
		ImplementationTemplateCursor cursor;
		const bool complete = AppendImplementationTemplates(expression, budget, cursor);
		return {std::move(cursor.expressions), complete};
	}
	//! Return false only at a budget stop. The next call continues the same unpublished batch.
	virtual bool AppendImplementationTemplates(GroupExpressionId expression, SearchBudget &budget,
	                                           ImplementationTemplateCursor &cursor) = 0;
	virtual SearchCandidateBatch PrepareCandidate(GroupExpressionId physical, const RequiredProperties &required,
	                                              const SearchEnvironment &environment, SearchBudget &budget) = 0;
	virtual optional<RequiredProperties> GetCTEProducerRequest(const CostContext &selected, SearchBudget &budget) {
		return nullopt;
	}
	virtual SearchCandidateBatch GetEnforcers(const CostContext &selected, SearchBudget &budget) {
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
	SearchEngine(Memo &memo, NativeStatisticsProvider &statistics, SearchBudget &budget,
	             PhysicalCandidateProvider &implementations, bool enable_pruning = true,
	             idx_t maximum_contexts = 100000, optional_ptr<NativeRuleSearch> rules = nullptr,
	             bool collect_trace = false, optional_ptr<SearchTaskProfile> profile = nullptr);
	~SearchEngine();
	SearchEngine(const SearchEngine &) = delete;
	SearchEngine &operator=(const SearchEngine &) = delete;
	shared_ptr<const CostContext> CreateIncumbent(GroupId group, RequiredProperties required,
	                                              SearchEnvironment environment = {},
	                                              SearchStageId stage = SearchStageId(0),
	                                              OptimizationInputs inputs = {});
	SearchResult Optimize(GroupId group, RequiredProperties required, SearchEnvironment environment = {},
	                      SearchStageId stage = SearchStageId(0), OptimizationInputs inputs = {});
	SearchResult OptimizeStages(GroupId group, RequiredProperties required, const vector<SearchStage> &stages,
	                            SearchEnvironment environment = {}, OptimizationInputs inputs = {});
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
