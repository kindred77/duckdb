#include "duckdb/optimizer/cbo/search_engine.hpp"
#include "duckdb/optimizer/cbo/memo_search.hpp"
#include "duckdb/optimizer/cbo/physical_insertion.hpp"
#include "duckdb/optimizer/cbo/rule_registry.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/unordered_set.hpp"

#include <algorithm>
#include <cmath>

namespace duckdb {

void SearchStage::Validate(const vector<SearchStage> &stages, idx_t rule_count, SearchBudget &budget) {
	if (stages.empty()) {
		throw InvalidInputException("CBO search requires at least one stage");
	}
	unordered_set<idx_t> identities;
	for (const auto &stage : stages) {
		budget.RecordMandatoryWork();
		if (!stage.id.IsValid() || !identities.insert(stage.id.index).second) {
			throw InvalidInputException("CBO search stages require valid unique identities");
		}
		if (stage.cost_threshold && (!std::isfinite(*stage.cost_threshold) || *stage.cost_threshold < 0)) {
			throw InvalidInputException("CBO stage cost threshold must be finite and nonnegative");
		}
		if (stage.exploration_rules) {
			unordered_set<idx_t> rules;
			for (auto rule : *stage.exploration_rules) {
				budget.RecordMandatoryWork();
				if (!rule.IsValid() || rule.index >= rule_count || !rules.insert(rule.index).second) {
					throw InvalidInputException("CBO stage requires valid unique exploration rule IDs");
				}
			}
		}
	}
}

ChildOptimizationRequest SearchCandidate::RequestChild(NativeStatisticsProvider &statistics, idx_t slot,
                                                       const OptimizationContextKey &parent,
                                                       const vector<shared_ptr<const CostContext>> &selected) const {
	if (!op || slot >= children.size() || !child_request) {
		throw InternalException("Invalid physical input request");
	}
	auto result = child_request(slot, parent, selected);
	op->RefineInput({slot, optimization_request, expression, parent, selected, statistics}, result);
	if (request_statistics) {
		request_statistics(slot, parent, result);
	}
	return result;
}

vector<idx_t> SearchCandidate::GetChildOptimizationOrder() const {
	auto order = op ? op->ChildOptimizationOrder() : vector<idx_t>();
	if (order.empty()) {
		order = child_optimization_order;
	} else if (!child_optimization_order.empty() && child_optimization_order != order) {
		throw InternalException("CBO candidate changed its physical child optimization order");
	}
	if (order.empty()) {
		for (idx_t i = 0; i < children.size(); i++) {
			order.push_back(i);
		}
	}
	if (order.size() != children.size()) {
		throw InternalException("Invalid CBO child optimization order");
	}
	vector<bool> seen(children.size(), false);
	for (auto child : order) {
		if (child >= children.size() || seen[child]) {
			throw InternalException("Invalid CBO child optimization order");
		}
		seen[child] = true;
	}
	return order;
}

CostRelation CostContext::SelectedRelation() const {
	if (!IsExecutable()) {
		throw InternalException("CBO cost input requires a selected executable child");
	}
	auto relation = CostRelation::FromSingleHostStatistics(*statistics);
	relation.batch_rows = input.output.batch_rows;
	if (relation.local_rows == input.output.local_rows) {
		relation.pipelines = input.output.pipelines;
		relation.uncached_pipelines = input.output.uncached_pipelines;
	}
	relation.has_unknown_rows = relation.has_unknown_rows || cost.statistics_unknown;
	return relation;
}

CostInput CostContext::PrepareLocalInput(const cbo::PhysicalOperator &op) const {
	if (!statistics || !op.AcceptsArity(children.size()) || !op.CostModel()) {
		throw InternalException("Invalid CBO local cost context");
	}
	CostInput result;
	result.output = CostRelation::FromSingleHostStatistics(*statistics);
	for (const auto &child : children) {
		if (!child) {
			throw InternalException("Missing selected CBO cost input");
		}
		result.inputs.push_back(child->SelectedRelation());
	}
	op.ConfigureCost(result);
	return result;
}

bool CostContext::OwnsStatistics() const {
	return statistics && (statistics != group_statistics || baseline_statistics != group_statistics);
}

static bool SameStatisticsSnapshot(const shared_ptr<const NativeStatisticsSnapshot> &left,
                                   const shared_ptr<const NativeStatisticsSnapshot> &right) {
	return left == right || (left && right && *left == *right);
}

static void CanonicalizeStatistics(shared_ptr<const NativeStatisticsSnapshot> &current,
                                   shared_ptr<const NativeStatisticsSnapshot> &baseline,
                                   const shared_ptr<const NativeStatisticsSnapshot> &group) {
	const bool shared = current == baseline;
	if (SameStatisticsSnapshot(current, group)) {
		current = group;
	}
	if (shared) {
		baseline = current;
	} else if (SameStatisticsSnapshot(baseline, group)) {
		baseline = group;
	}
}

void CostContext::RefineStatistics(const PlanStatistics &pair, SearchBudget &budget) {
	budget.RecordMandatoryWork();
	if (state != CostContextState::COSTING || !group_statistics || !pair.current || !pair.baseline) {
		throw InternalException("CBO physical statistics require a complete costing pair");
	}
	auto validate = [&](const shared_ptr<const NativeStatisticsSnapshot> &view,
	                    const shared_ptr<const NativeStatisticsSnapshot> &source) {
		if (!(view->version == key.statistics) || view->group != key.group ||
		    !(view->group_version == group_statistics->group_version) || view->bindings != group_statistics->bindings ||
		    view->GetColumns().size() != group_statistics->GetColumns().size() || !std::isfinite(view->width_bytes) ||
		    view->width_bytes < 0) {
			throw InvalidInputException("CBO physical statistics change their request identity or layout");
		}
		if (view->dependencies.size() != source->dependencies.size()) {
			throw InvalidInputException("CBO physical statistics change their derivation dependencies");
		}
		for (idx_t i = 0; i < view->dependencies.size(); i++) {
			budget.RecordMandatoryWork();
			const auto &expected = source->dependencies[i];
			const auto &actual = view->dependencies[i];
			if (actual.group != expected.group || !(actual.version == expected.version)) {
				throw InvalidInputException("CBO physical statistics change their derivation dependencies");
			}
		}
		for (idx_t i = 0; i < view->GetColumns().size(); i++) {
			budget.RecordMandatoryWork();
			if (!view->GetColumns()[i].type.EqualsIncludingCollation(group_statistics->GetColumns()[i].type)) {
				throw InvalidInputException("CBO physical statistics change their output type");
			}
		}
	};
	const auto &current_source = statistics ? statistics : group_statistics;
	const auto &baseline_source = baseline_statistics ? baseline_statistics : group_statistics;
	validate(pair.current, current_source);
	if (pair.current != pair.baseline || current_source != baseline_source) {
		validate(pair.baseline, baseline_source);
	}
	auto current = pair.current;
	auto baseline = pair.baseline;
	CanonicalizeStatistics(current, baseline, group_statistics);
	statistics_refined = true;
	statistics = std::move(current);
	baseline_statistics = std::move(baseline);
}

void CostContext::DeriveStatistics(const Memo &memo, NativeStatisticsProvider &provider, SearchBudget &budget) {
	budget.RecordMandatoryWork();
	if (!(key.statistics == provider.GetVersion())) {
		throw InvalidInputException("CBO plan statistics belong to a different query or Memo version");
	}
	if (statistics || baseline_statistics) {
		for (auto &snapshot : {statistics, baseline_statistics}) {
			if (snapshot && (!(snapshot->version == key.statistics) || snapshot->group != key.group ||
			                 !snapshot->HasCurrentGroup(memo, budget))) {
				throw InvalidInputException("stale or foreign CBO cost context statistics identity");
			}
		}
		if (!statistics || !baseline_statistics) {
			throw InternalException("CBO cost context has a partial statistics pair");
		}
		return;
	}
	if (state != CostContextState::COSTING) {
		throw InternalException("CBO statistics require a costing context");
	}
	const bool correlated = !memo.GetCorrelatedColumns(key.group).empty();
	auto canonical = provider.GetGroupStatisticsSnapshot(key.group);
	vector<shared_ptr<const NativeStatisticsSnapshot>> current_children;
	vector<shared_ptr<const NativeStatisticsSnapshot>> baseline_children;
	bool needs_new = derive_plan_statistics || correlated;
	if (!enforcer) {
		const auto type = memo.GetOperatorSnapshot(expression).GetOperator().type;
		needs_new =
		    needs_new || type == LogicalOperatorType::LOGICAL_CTE_REF || type == LogicalOperatorType::LOGICAL_DELIM_GET;
	}
	bool child_delta = false;
	vector<NativeStatisticsScope> current_outer;
	vector<NativeStatisticsScope> baseline_outer;
	for (auto &input : key.inputs.outer_statistics) {
		budget.RecordMandatoryWork();
		current_outer.push_back({input.selected, input.depth});
		if (input.baseline) {
			baseline_outer.push_back({input.baseline, input.depth});
			child_delta = child_delta || !SameStatisticsSnapshot(input.selected, input.baseline);
		}
	}
	vector<NativeCTEStatistics> current_ctes;
	vector<NativeCTEStatistics> baseline_ctes;
	for (auto &input : key.inputs.cte_statistics) {
		budget.RecordMandatoryWork();
		current_ctes.push_back({input.cte, input.selected});
		if (input.baseline) {
			baseline_ctes.push_back({input.cte, input.baseline});
			child_delta = child_delta || !SameStatisticsSnapshot(input.selected, input.baseline);
		}
	}
	for (auto &child : children) {
		budget.RecordMandatoryWork();
		if (!child || !child->IsExecutable() || child->key.stage != key.stage || !child->statistics ||
		    !child->baseline_statistics) {
			throw InvalidInputException("CBO plan statistics require completed children with a baseline");
		}
		if (!(child->statistics->version == key.statistics) ||
		    !(child->baseline_statistics->version == key.statistics)) {
			throw InvalidInputException("CBO plan statistics have a foreign selected child");
		}
		if (child->statistics->group != child->key.group || child->baseline_statistics->group != child->key.group ||
		    child->statistics->bindings != memo.GetOriginalOutputBindings(child->key.group) ||
		    child->baseline_statistics->bindings != child->statistics->bindings) {
			throw InvalidInputException("CBO plan statistics change the selected child's output coordinates");
		}
		current_children.push_back(child->statistics);
		baseline_children.push_back(child->baseline_statistics);
		child_delta = child_delta || !SameStatisticsSnapshot(child->statistics, child->baseline_statistics);
		needs_new = needs_new || child->OwnsStatistics();
	}
	shared_ptr<const NativeStatisticsSnapshot> current;
	shared_ptr<const NativeStatisticsSnapshot> baseline;
	if (enforcer) {
		if (children.size() != 1 || current_children[0]->bindings != canonical->bindings ||
		    baseline_children[0]->bindings != canonical->bindings ||
		    memo.ResolveGroup(children[0]->key.group) != memo.ResolveGroup(key.group)) {
			throw InvalidInputException("CBO plan statistics require a same-group enforcer child");
		}
		current = current_children[0];
		baseline = baseline_children[0];
	} else if (needs_new) {
		if (physical_expression.IsValid()) {
			const auto &op = memo.GetPhysicalExpression(physical_expression).op;
			if (op->UnaryCoverage()) {
				const auto &cover = *op->UnaryCoverage();
				for (idx_t i = cover.size(); i > 1; i--) {
					budget.RecordMandatoryWork();
					const auto step = cover[i - 1];
					const auto group = memo.GetExpressionGroup(step);
					baseline_children = {provider.GetPlanStatisticsSnapshot(step, group, baseline_children,
					                                                        baseline_outer, baseline_ctes)};
					current_children =
					    child_delta
					        ? vector<shared_ptr<const NativeStatisticsSnapshot>> {provider.GetPlanStatisticsSnapshot(
					              step, group, current_children, current_outer, current_ctes)}
					        : baseline_children;
				}
			}
		}
		baseline =
		    provider.GetPlanStatisticsSnapshot(expression, key.group, baseline_children, baseline_outer, baseline_ctes);
		current = child_delta ? provider.GetPlanStatisticsSnapshot(expression, key.group, current_children,
		                                                           current_outer, current_ctes)
		                      : baseline;
		CanonicalizeStatistics(current, baseline, canonical);
	} else {
		current = canonical;
		baseline = canonical;
	}
	group_statistics = std::move(canonical);
	statistics = std::move(current);
	baseline_statistics = std::move(baseline);
}

bool SearchEnvironment::operator==(const SearchEnvironment &other) const {
	return topology == other.topology && resources == other.resources && correlation == other.correlation &&
	       configuration == other.configuration && capabilities == other.capabilities &&
	       resource_version == other.resource_version && executions == other.executions;
}

bool RequiredRelationalProperties::operator==(const RequiredRelationalProperties &other) const {
	return statistics_columns == other.statistics_columns;
}

bool StatisticsContextInput::operator==(const StatisticsContextInput &other) const {
	return depth == other.depth && SameStatisticsSnapshot(selected, other.selected) &&
	       SameStatisticsSnapshot(baseline, other.baseline);
}

bool CTEStatisticsInput::operator==(const CTEStatisticsInput &other) const {
	return cte == other.cte && SameStatisticsSnapshot(selected, other.selected) &&
	       SameStatisticsSnapshot(baseline, other.baseline);
}

bool CTEPlanInput::operator==(const CTEPlanInput &other) const {
	return cte == other.cte && producer == other.producer && execution_policy == other.execution_policy;
}

bool OptimizationInputs::operator==(const OptimizationInputs &other) const {
	return relational == other.relational && outer_statistics == other.outer_statistics &&
	       cte_statistics == other.cte_statistics && cte_plans == other.cte_plans;
}

bool OptimizationContextKey::operator==(const OptimizationContextKey &other) const {
	return group == other.group && required == other.required && statistics == other.statistics &&
	       implementations == other.implementations && environment == other.environment && stage == other.stage &&
	       inputs == other.inputs;
}

namespace {
// Parent costs can depend on both batch size and source finalization.
bool SameParentCostInputs(const CostContext &left, const CostContext &right) {
	return left.input.output.SameBatching(right.input.output) &&
	       GetFinalizeSource(left.input.operation) == GetFinalizeSource(right.input.operation);
}

bool SamePlanStatistics(const CostContext &left, const CostContext &right) {
	return SameStatisticsSnapshot(left.statistics, right.statistics) &&
	       SameStatisticsSnapshot(left.baseline_statistics, right.baseline_statistics);
}

bool DominatesMemory(const CostEstimate &left, const CostEstimate &right) {
	// Equal peaks can leave different amounts live in the parent pipeline or after its next sink.
	const auto &a = left.deferred_memory;
	const auto &b = right.deferred_memory;
	if (bool(a) != bool(b) ||
	    (a && (a->conditional_peak_bytes != b->conditional_peak_bytes ||
	           a->output_pipeline_bytes != b->output_pipeline_bytes || a->retained_bytes != b->retained_bytes))) {
		return false;
	}
	if (left.peak_memory_bytes > right.peak_memory_bytes) {
		return false;
	}
	if ((left.reclaimable_memory_bytes || right.reclaimable_memory_bytes) &&
	    left.GetRequiredPeakMemory() != right.GetRequiredPeakMemory()) {
		// Different peaks can induce different pinned allocations in an ancestor.
		return false;
	}
	return left.GetRequiredPeakMemory() - left.reclaimable_memory_bytes <=
	       right.GetRequiredPeakMemory() - right.reclaimable_memory_bytes;
}

hash_t MixContextHash(hash_t seed, hash_t value) {
	return CombineHash(Hash(seed), value);
}

hash_t HashContextKey(const OptimizationContextKey &key) {
	auto hash = MixContextHash(Hash(key.group.index), Hash(key.stage.index));
	for (auto &column : key.inputs.relational.statistics_columns) {
		hash = MixContextHash(MixContextHash(hash, Hash(column.slot)), column.type.Hash());
	}
	hash = MixContextHash(hash, Hash(key.inputs.outer_statistics.size()));
	for (auto &input : key.inputs.outer_statistics) {
		hash = MixContextHash(hash, Hash(input.depth));
		hash = MixContextHash(hash, input.selected ? input.selected->HashValue() : 0);
		hash = MixContextHash(hash, Hash(bool(input.baseline)));
		if (input.baseline) {
			hash = MixContextHash(hash, input.baseline->HashValue());
		}
	}
	hash = MixContextHash(hash, Hash(key.inputs.cte_statistics.size()));
	for (auto &input : key.inputs.cte_statistics) {
		hash = MixContextHash(hash, Hash(input.cte.index));
		hash = MixContextHash(hash, input.selected ? input.selected->HashValue() : 0);
		hash = MixContextHash(hash, Hash(bool(input.baseline)));
		if (input.baseline) {
			hash = MixContextHash(hash, input.baseline->HashValue());
		}
	}
	hash = MixContextHash(hash, Hash(key.inputs.cte_plans.size()));
	for (auto &input : key.inputs.cte_plans) {
		hash = MixContextHash(hash, Hash(input.cte.index));
		hash = MixContextHash(hash, input.producer ? Hash(input.producer->id.index) : 0);
		if (input.execution_policy != CTEExecutionPolicy::ADAPTIVE) {
			hash = MixContextHash(hash, Hash(static_cast<uint8_t>(input.execution_policy)));
		}
	}
	for (auto &column : key.required.columns) {
		hash = MixContextHash(MixContextHash(hash, Hash(column.slot)), column.type.Hash());
	}
	for (auto &order : key.required.order.keys) {
		hash = MixContextHash(hash, Hash(order.slot));
		hash = MixContextHash(hash, Hash(static_cast<uint8_t>(order.direction)));
		hash = MixContextHash(hash, Hash(static_cast<uint8_t>(order.null_order)));
		hash = MixContextHash(hash, Hash(order.collation.c_str(), order.collation.size()));
	}
	if (!key.required.order.keys.empty()) {
		hash = MixContextHash(hash, Hash(static_cast<uint8_t>(key.required.order.scope)));
	}
	auto &distribution = key.required.distribution;
	hash = MixContextHash(hash, Hash(static_cast<uint8_t>(distribution.type)));
	if (distribution.type != DistributionType::ANY) {
		hash = MixContextHash(hash, Hash(static_cast<uint8_t>(distribution.scope)));
		for (auto slot : distribution.keys) {
			hash = MixContextHash(hash, Hash(slot));
		}
		for (auto placement : distribution.placements) {
			hash = MixContextHash(hash, Hash(placement));
		}
		hash = MixContextHash(hash, Hash(distribution.hash_function.c_str(), distribution.hash_function.size()));
		hash = MixContextHash(hash, Hash(distribution.nulls_colocated));
	}
	hash = MixContextHash(hash, Hash(key.required.single_source));
	hash = MixContextHash(hash, Hash(key.required.sample_scan_input));
	hash = MixContextHash(hash, Hash(key.required.filter_scan_input));
	hash = MixContextHash(hash, Hash(static_cast<uint8_t>(key.required.positional_input)));
	hash = MixContextHash(hash, Hash(key.required.distinct_limit.IsValid()));
	if (key.required.distinct_limit.IsValid()) {
		hash = MixContextHash(hash, Hash(key.required.distinct_limit.GetIndex()));
	}
	hash = MixContextHash(hash, Hash(key.required.allow_distinct_limit_projection));
	hash = MixContextHash(hash, Hash(key.required.source_batch_index));
	hash = MixContextHash(hash, Hash(key.required.preserve_source_order));
	for (auto fact : {key.required.native_source_batch_index, key.required.native_single_source}) {
		hash = MixContextHash(hash, Hash(bool(fact)));
		if (fact) {
			hash = MixContextHash(hash, Hash(*fact));
		}
	}
	hash = MixContextHash(hash, Hash(bool(key.required.native_source_order)));
	if (key.required.native_source_order) {
		hash = MixContextHash(hash, Hash(static_cast<uint8_t>(*key.required.native_source_order)));
	}

	auto &rewind = key.required.rewindability;
	hash = MixContextHash(hash, Hash(rewind.rescan + 2 * rewind.replay + 4 * rewind.mark_restore));
	for (auto &column : key.required.correlations) {
		hash = MixContextHash(hash, Hash(column.binding.table_index));
		hash = MixContextHash(hash, Hash(column.binding.column_index));
		hash = MixContextHash(hash, Hash(column.depth));
		hash = MixContextHash(hash, column.type.Hash());
	}
	for (auto slot : key.required.single_value_partitions) {
		hash = MixContextHash(hash, Hash(slot));
	}
	auto &env = key.environment;
	for (auto value :
	     {key.statistics.session, key.statistics.transaction, key.statistics.query, key.statistics.parameters,
	      key.statistics.memo, key.implementations, env.topology.hosts, env.topology.workers_per_host,
	      env.resources.max_threads, env.correlation, env.configuration, env.capabilities, env.resource_version}) {
		hash = MixContextHash(hash, Hash(value));
	}
	hash = MixContextHash(hash, Hash(env.resources.memory_limit_bytes));
	hash = MixContextHash(hash, Hash(env.executions));
	return MixContextHash(hash, Hash(env.resources.require_known_memory));
}

vector<reference<const DerivedProperties>> ChildPropertyReferences(const vector<shared_ptr<const CostContext>> &plans) {
	vector<reference<const DerivedProperties>> result;
	for (auto &plan : plans) {
		result.push_back(plan->properties);
	}
	return result;
}
} // namespace

struct SearchEngine::State {
	State(Memo &memo, NativeStatisticsProvider &statistics, SearchBudget &budget,
	      PhysicalCandidateProvider &implementations, bool pruning, idx_t maximum, optional_ptr<NativeRuleSearch> rules,
	      bool collect_trace, optional_ptr<SearchTaskProfile> profile)
	    : memo(memo), statistics(statistics), budget(budget), implementations(implementations), pruning(pruning),
	      maximum(ValidateSession(memo, budget, maximum, rules)), requests(memo),
	      jobs(memo, budget, rules, &implementations), collect_trace(collect_trace), profile(profile) {
	}

	static idx_t ValidateSession(const Memo &memo, const SearchBudget &budget, idx_t maximum,
	                             optional_ptr<NativeRuleSearch> rules) {
		if (!maximum || maximum > 100000) {
			throw InvalidInputException("CBO context limit must be between 1 and 100000");
		}
		if (rules) {
			rules->ValidateSession(memo, budget);
		}
		return maximum;
	}
	Memo &memo;
	NativeStatisticsProvider &statistics;
	SearchBudget &budget;
	PhysicalCandidateProvider &implementations;
	struct CostDeadline {};
	NativeCostModel costs {[this]() {
		if (budget.DeadlineReached()) {
			throw CostDeadline {};
		}
	}};
	NativeCostModel seed_costs {[this]() {
		budget.CheckInterrupt();
	}};
	bool pruning;
	idx_t maximum;
	bool running = false;
	bool staging = false;
	bool failed = false;
	vector<SearchStageResult> stage_results;
	unordered_map<idx_t, vector<bool>> stage_rules;
	optional<StatisticsVersion> statistics_version;
	idx_t implementation_version = 0;
	idx_t run = 0;
	idx_t next_cte_request = 0;
	idx_t cost_context_count = 0;
	idx_t pruned = 0;
	idx_t frontier_comparisons = 0;
	unordered_set<idx_t> deferred_admissions;
	vector<unique_ptr<OptimizationContext>> contexts;
	//! Sibling jobs can finalize before either cost is published. Do not retain discarded plans.
	unordered_map<hash_t, weak_ptr<const CostContext>> logical_statistics;
	unordered_map<idx_t, SearchTaskId> context_tasks;
	MemoRequestRegistry requests;
	MemoSearch jobs;
	bool collect_trace;
	optional_ptr<SearchTaskProfile> profile;
	vector<SearchEvent> events;
	struct RootRequest {
		GroupId group;
		RequiredProperties required;
		SearchEnvironment environment;
		SearchStageId stage;
		OptimizationInputs inputs;
	};
	optional<RootRequest> root_request;
	OptimizationContextId root_context;
	bool optimization_started = false;
	optional<idx_t> suspended_revision;
	unique_ptr<SearchScheduler> scheduler;

	void CheckStable() {
		if (failed || !running) {
			throw InternalException("Cannot continue a failed CBO search");
		}
		budget.CheckInterrupt();
		if (!statistics_version || !(statistics.GetVersion() == *statistics_version) ||
		    implementation_version != implementations.GetVersion()) {
			throw InternalException("Inputs changed during CBO search");
		}
	}

	void Synchronize() {
		auto version = statistics.GetVersion();
		auto provider_version = implementations.GetVersion();
		if (!statistics_version || !(version == *statistics_version) || provider_version != implementation_version) {
			scheduler.reset();
			requests.Clear();
			logical_statistics.clear();
			contexts.clear();
			context_tasks.clear();
			statistics_version = version;
			implementation_version = provider_version;
		}
	}

	void RefreshRoot() {
		auto version = statistics.GetVersion();
		auto provider_version = implementations.GetVersion();
		if (!statistics_version || !(version == *statistics_version) || provider_version != implementation_version) {
			if (optimization_started || (statistics_version && version.memo == statistics_version->memo)) {
				throw InternalException("Inputs changed during CBO search");
			}
			requests.Clear();
			logical_statistics.clear();
			contexts.clear();
			context_tasks.clear();
			statistics_version = version;
			implementation_version = provider_version;
		}
		auto &request = *root_request;
		root_context = *GetContext(
		    MakeKey(request.group, request.required, request.environment, request.stage, request.inputs), true);
		Seed(root_context);
	}

	class MainJob final : public SearchJob {
	public:
		explicit MainJob(State &search) : search(search) {
		}
		SearchJobResult Execute() override {
			if (!scheduled) {
				auto task = search.EnsureContextTask(search.root_context, true);
				if (!search.scheduler->AddDependency(GetTaskId(), task)) {
					return SearchJobResult::YIELD;
				}
				scheduled = true;
				return SearchJobResult::YIELD;
			}
			search.CheckStable();
			return SearchJobResult::COMPLETED;
		}

	private:
		State &search;
		bool scheduled = false;
	};

	void ValidateStatisticsSnapshot(const shared_ptr<const NativeStatisticsSnapshot> &snapshot) {
		budget.RecordMandatoryWork();
		if (!snapshot || !(snapshot->version == *statistics_version)) {
			throw InvalidInputException("CBO statistics snapshot belongs to a different query or Memo version");
		}
		snapshot->ValidateLayout(memo, budget);
	}

	void ValidateStatisticsPair(const shared_ptr<const NativeStatisticsSnapshot> &selected,
	                            const shared_ptr<const NativeStatisticsSnapshot> &baseline) {
		ValidateStatisticsSnapshot(selected);
		if (baseline) {
			ValidateStatisticsSnapshot(baseline);
			if (memo.ResolveGroup(selected->group) != memo.ResolveGroup(baseline->group) ||
			    selected->bindings != baseline->bindings) {
				throw InvalidInputException("CBO current and baseline statistics have different producer coordinates");
			}
		}
	}

	void ValidateStatisticsInputs(GroupId group, const RequiredProperties &required, OptimizationInputs &inputs,
	                              SearchStageId stage) {
		if (inputs.outer_statistics.size() > memo.GetMaximumNodes() ||
		    inputs.cte_statistics.size() > memo.GetMaximumNodes() || inputs.cte_plans.size() > memo.GetMaximumNodes()) {
			throw InvalidInputException("CBO statistics input limit exceeded");
		}
		for (auto &input : inputs.outer_statistics) {
			budget.RecordMandatoryWork();
			if (!input.depth || input.depth > memo.GetMaximumDepth()) {
				throw InvalidInputException("CBO outer statistics have an invalid scope depth");
			}
			ValidateStatisticsPair(input.selected, input.baseline);
		}
		for (auto &input : inputs.cte_statistics) {
			budget.RecordMandatoryWork();
			if (!input.cte.IsValid()) {
				throw InvalidInputException("CBO CTE statistics have an invalid producer identity");
			}
			ValidateStatisticsPair(input.selected, input.baseline);
		}
		std::sort(inputs.cte_statistics.begin(), inputs.cte_statistics.end(),
		          [](const CTEStatisticsInput &left, const CTEStatisticsInput &right) { return left.cte < right.cte; });
		vector<CTEStatisticsInput> ctes;
		for (auto &input : inputs.cte_statistics) {
			budget.RecordMandatoryWork();
			if (!ctes.empty() && ctes.back().cte == input.cte) {
				if (!(ctes.back() == input)) {
					throw InvalidInputException("CBO CTE statistics have ambiguous producer inputs");
				}
			} else {
				ctes.push_back(std::move(input));
			}
		}
		inputs.cte_statistics = std::move(ctes);
		std::sort(inputs.cte_plans.begin(), inputs.cte_plans.end(),
		          [](const CTEPlanInput &left, const CTEPlanInput &right) { return left.cte < right.cte; });
		vector<CTEPlanInput> plans;
		for (auto &input : inputs.cte_plans) {
			budget.RecordMandatoryWork();
			auto &producer = input.producer;
			if (!input.cte.IsValid() || !producer || !producer->id.IsValid() || !producer->IsExecutable() ||
			    producer->key.stage != stage || producer->key.implementations != implementation_version ||
			    !(producer->key.statistics == *statistics_version)) {
				throw InvalidInputException("CBO CTE physical input requires a current selected producer");
			}
			auto population = std::find_if(inputs.cte_statistics.begin(), inputs.cte_statistics.end(),
			                               [&](const CTEStatisticsInput &entry) { return entry.cte == input.cte; });
			if (population == inputs.cte_statistics.end() ||
			    !SameStatisticsSnapshot(population->selected, producer->statistics) ||
			    !SameStatisticsSnapshot(population->baseline, producer->baseline_statistics)) {
				throw InvalidInputException("CBO CTE physical input changes its selected producer statistics pair");
			}
			if (!plans.empty() && plans.back().cte == input.cte) {
				if (!(plans.back() == input)) {
					throw InvalidInputException("CBO CTE physical inputs have ambiguous producers");
				}
			} else {
				plans.push_back(std::move(input));
			}
		}
		inputs.cte_plans = std::move(plans);
		if (!inputs.outer_statistics.empty()) {
			for (auto &column : memo.GetCorrelatedColumns(group)) {
				budget.RecordMandatoryWork();
				const bool available = std::find(required.correlations.begin(), required.correlations.end(), column) !=
				                       required.correlations.end();
				bool matched = false;
				for (auto &input : inputs.outer_statistics) {
					budget.RecordMandatoryWork();
					if (input.depth != column.depth || !input.baseline) {
						continue;
					}
					for (idx_t i = 0; i < input.selected->bindings.size(); i++) {
						budget.RecordMandatoryWork();
						matched =
						    matched || (input.selected->bindings[i] == column.binding &&
						                input.selected->GetColumns()[i].type.EqualsIncludingCollation(column.type));
					}
				}
				if (!available || !matched) {
					throw InvalidInputException(
					    "CBO correlated statistics require matching current and baseline inputs");
				}
			}
		}
	}

	OptimizationInputs ChildInputs(const OptimizationContextKey &parent, ChildOptimizationRequest &request,
	                               bool enforcer) {
		if (request.inputs) {
			return std::move(*request.inputs);
		}
		auto inputs = parent.inputs;
		if (!enforcer) {
			inputs.relational = {};
		}
		return inputs;
	}

	OptimizationContextKey MakeKey(GroupId group, RequiredProperties required, const SearchEnvironment &environment,
	                               SearchStageId stage, OptimizationInputs inputs) {
		budget.RecordMandatoryWork();
		if (!stage.IsValid()) {
			throw InvalidInputException("CBO search stage must have a valid identity");
		}
		environment.topology.Validate();
		if (!std::isfinite(environment.executions) || environment.executions <= 0) {
			throw InvalidInputException("CBO execution context needs positive finite executions");
		}
		if (!std::isfinite(environment.resources.memory_limit_bytes) || environment.resources.memory_limit_bytes < 0) {
			throw InvalidInputException("CBO memory limit must be non-negative finite");
		}
		required.Validate(environment.topology);
		auto canonical = memo.ResolveGroup(group);
		auto mapping = memo.GetSlotMapping(group, canonical, [&]() { budget.RecordMandatoryWork(); });
		auto remap = [&](idx_t slot) {
			if (slot >= mapping.GetColumnCount()) {
				throw InvalidInputException("CBO request refers to an invalid output slot");
			}
			return mapping.GetTarget(slot);
		};
		// Required columns form a set. Keep the order of sort, distribution and partition keys intact.
		bool ordered = true;
		idx_t previous = 0;
		for (auto &column : required.columns) {
			budget.RecordMandatoryWork();
			column.slot = remap(column.slot);
			ordered = ordered && previous <= column.slot;
			previous = column.slot;
		}
		const auto by_slot = [](const PropertyColumn &left, const PropertyColumn &right) {
			return left.slot < right.slot;
		};
		if (!ordered) {
			std::sort(required.columns.begin(), required.columns.end(), by_slot);
		}
		for (auto &order : required.order.keys) {
			order.slot = remap(order.slot);
		}
		for (auto &slot : required.single_value_partitions) {
			slot = remap(slot);
		}
		for (auto &slot : required.distribution.keys) {
			slot = remap(slot);
		}
		const auto layout = memo.GetOutputLayout(canonical);
		for (auto &column : inputs.relational.statistics_columns) {
			budget.RecordMandatoryWork();
			column.slot = remap(column.slot);
			if (!column.type.EqualsIncludingCollation(layout.GetType(column.slot))) {
				throw InvalidInputException("CBO relational statistics request changes a column type");
			}
		}
		auto &columns = inputs.relational.statistics_columns;
		std::sort(columns.begin(), columns.end(), by_slot);
		columns.erase(std::unique(columns.begin(), columns.end()), columns.end());
		ValidateStatisticsInputs(canonical, required, inputs, stage);
		return {canonical, std::move(required), *statistics_version, implementation_version, environment,
		        stage,     std::move(inputs)};
	}

	optional<OptimizationContextId> GetContext(OptimizationContextKey &&key, bool mandatory) {
		auto hash = HashContextKey(key);
		const auto &bucket = requests.Lookup(key.group, hash);
		for (auto id : bucket) {
			budget.RecordMandatoryWork();
			if (contexts[id.index]->key == key) {
				return id;
			}
		}
		if (contexts.size() >= maximum) {
			throw InvalidInputException("CBO context limit exceeded");
		}
		if (!mandatory && !budget.TryConsumeWork(SearchWork::CONTEXT)) {
			return nullopt;
		}
		budget.RecordMandatoryWork();
		auto context = make_uniq<OptimizationContext>();
		context->key = std::move(key);
		auto id = OptimizationContextId(contexts.size());
		contexts.push_back(std::move(context));
		try {
			requests.Insert(contexts.back()->key.group, hash, id);
		} catch (...) {
			contexts.pop_back();
			throw;
		}
		return id;
	}

	void ValidateCandidate(const OptimizationContext &context, const SearchCandidate &candidate) {
		budget.RecordMandatoryWork();
		if (!candidate.implementation.IsValid() || !candidate.physical_operator.IsValid() || !candidate.op ||
		    candidate.op->family != candidate.physical_operator || !candidate.expression.IsValid() ||
		    (!candidate.derive && !candidate.finalize) || (!candidate.children.empty() && !candidate.child_request) ||
		    memo.ResolveGroup(memo.GetExpressionGroup(candidate.expression)) != context.key.group) {
			throw InternalException("Invalid CBO implementation descriptor");
		}
		if (!candidate.finalize && candidate.children.size() != candidate.cost.inputs.size()) {
			throw InternalException("CBO implementation child arity mismatch");
		}
		candidate.GetChildOptimizationOrder();
	}

	bool RegisterPhysicalExpression(OptimizationContext &context, SearchCandidate &candidate,
	                                optional_ptr<PhysicalInsertionProgress> progress) {
		if (!candidate.executable) {
			return true;
		}
		ValidateCandidate(context, candidate);
		PhysicalExpressionDescriptor physical;
		physical.origin = candidate.expression;
		physical.implementation = candidate.physical_operator;
		physical.op = candidate.op;
		physical.implementation_version = context.key.implementations;
		physical.optimization_level =
		    implementations.GetOptimizationLevel(candidate.expression, candidate.physical_operator);
		physical.enforcer = candidate.enforcer;
		if (candidate.enforcer) {
			physical.order = context.key.required.order;
		}
		auto inserted = progress ? progress->Insert(memo, budget, physical, candidate.children)
		                         : memo.InsertPhysicalExpression(std::move(physical), candidate.children, [&]() {
			                           budget.RecordMandatoryWork();
			                           return true;
		                           });
		if (!inserted) {
			return false;
		}
		candidate.physical_expression = inserted->expression;
		// A repeated seed can intern to an existing definition before the regular job reuses it.
		candidate.op = memo.GetPhysicalExpression(inserted->expression).op;
		return true;
	}

	CostInput CostForContext(CostInput input, const OptimizationContextKey &key) {
		if (!std::isfinite(input.executions) || input.executions <= 0) {
			throw InvalidInputException("CBO implementation needs positive finite executions");
		}
		input.topology = key.environment.topology;
		input.executions = MinValue(std::numeric_limits<double>::max(), input.executions * key.environment.executions);
		return input;
	}

	struct PlanComparison {
		vector<pair<shared_ptr<const CostContext>, shared_ptr<const CostContext>>> pending;
		unordered_map<idx_t, unordered_set<idx_t>> visited;
		idx_t compared = 0;
	};

	struct PricingProgress {
		vector<CostEstimate> children;
		optional<CostEstimate> lower;
		bool deferred_admission = false;
		bool can_prune = true;
		bool lower_started = false;
	};

	// A budget stop keeps the interrupted job at the head of the queue, so the frontier stays stable.
	struct FrontierCursor {
		unique_ptr<PricingProgress> pricing;
		unique_ptr<PlanComparison> comparison;
		bool best_checked = false;
		optional<hash_t> hash;
		idx_t group = 0;
		bool matched = false;
		idx_t compare = 0;
		idx_t retain = 0;
		OptimizationContext::PeerGroup retained;
		OptimizationContext::PeerGroup removed;
	};

	bool PreferPlan(const shared_ptr<const CostContext> &left, const shared_ptr<const CostContext> &right,
	                optional_ptr<FrontierCursor> cursor = nullptr) {
		if (right) {
			auto left_deferred = deferred_admissions.count(left->id.index) != 0;
			auto right_deferred = deferred_admissions.count(right->id.index) != 0;
			if (left_deferred != right_deferred) {
				return !left_deferred;
			}
		}
		if (!right || left->cost.total != right->cost.total) {
			return !right || left->cost.total < right->cost.total;
		}
		PlanComparison comparison;
		if (cursor && cursor->comparison) {
			comparison = std::move(*cursor->comparison);
			cursor->comparison.reset();
		} else {
			comparison.pending.emplace_back(left, right);
		}
		auto &pending = comparison.pending;
		while (!pending.empty()) {
			if (!cursor) {
				budget.RecordMandatoryWork();
			} else if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				cursor->comparison = make_uniq<PlanComparison>(std::move(comparison));
				return false;
			}
			auto plans = std::move(pending.back());
			pending.pop_back();
			if (plans.first == plans.second ||
			    !comparison.visited[plans.first->id.index].insert(plans.second->id.index).second) {
				continue;
			}
			if (++comparison.compared > 100000) {
				throw InvalidInputException("CBO selection comparison limit exceeded");
			}
			if (plans.first->implementation != plans.second->implementation) {
				return plans.first->implementation.index < plans.second->implementation.index;
			}
			if (plans.first->expression != plans.second->expression) {
				return plans.first->expression.index < plans.second->expression.index;
			}
			if (plans.first->optimization_request != plans.second->optimization_request) {
				return plans.first->optimization_request < plans.second->optimization_request;
			}
			if (plans.first->children.size() != plans.second->children.size()) {
				return plans.first->children.size() < plans.second->children.size();
			}
			for (idx_t i = plans.first->children.size(); i > 0; i--) {
				pending.emplace_back(plans.first->children[i - 1], plans.second->children[i - 1]);
			}
		}
		return false;
	}

	static bool Comparable(const CostContext &left, const CostContext &right) {
		return SameParentCostInputs(left, right) && SamePlanStatistics(left, right) &&
		       left.properties == right.properties;
	}

	bool DominatesCost(const shared_ptr<const CostContext> &left, const shared_ptr<const CostContext> &right,
	                   optional_ptr<FrontierCursor> cursor) {
		if (left->cost.total > right->cost.total ||
		    (left->cost.memory_check_deferred && !right->cost.memory_check_deferred) ||
		    !DominatesMemory(left->cost, right->cost) ||
		    (left->cost.memory_is_estimate && !right->cost.memory_is_estimate)) {
			return false;
		}
		return left->cost.total < right->cost.total || !PreferPlan(right, left, cursor);
	}

	bool VisitFrontier(bool mandatory) {
		if (mandatory) {
			budget.RecordMandatoryWork();
			return true;
		}
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			return false;
		}
		frontier_comparisons++;
		return true;
	}

	shared_ptr<CostContext> BeginCosting(OptimizationContext &context, OptimizationContextId id,
	                                     const SearchCandidate &candidate,
	                                     const vector<shared_ptr<const CostContext>> &children) {
		if (cost_context_count >= 100000) {
			throw InvalidInputException("CBO cost context limit exceeded");
		}
		auto cost = make_shared_ptr<CostContext>();
		cost->id = CostContextId(cost_context_count++);
		cost->context = id;
		cost->key = context.key;
		cost->implementation = candidate.implementation;
		cost->parameters = candidate.parameters;
		cost->optimization_request = candidate.optimization_request;
		cost->derive_plan_statistics = candidate.derive_plan_statistics;
		cost->expression = candidate.expression;
		cost->physical_expression = candidate.physical_expression;
		cost->enforcer = candidate.enforcer;
		for (auto &child : children) {
			if (!child || !child->IsExecutable() || child->key.stage != context.key.stage) {
				throw InternalException("CBO costing requires completed child costs from the current stage");
			}
		}
		cost->children = children;
		cost->state = CostContextState::COSTING;
		return cost;
	}

	hash_t LogicalStatisticsHash(const CostContext &plan) {
		auto hash = MixContextHash(Hash(plan.context.index), Hash(plan.expression.index));
		for (auto &child : plan.children) {
			budget.RecordMandatoryWork();
			hash = MixContextHash(hash, child->statistics->HashValue());
			if (child->baseline_statistics != child->statistics) {
				hash = MixContextHash(hash, child->baseline_statistics->HashValue());
			}
		}
		return hash;
	}

	void PublishCost(OptimizationContext &context, const shared_ptr<CostContext> &record, CostEstimate cost,
	                 bool pruned = false) {
		record->cost = std::move(cost);
		record->pruned = pruned;
		if (pruned || !record->cost.feasible) {
			record->parameters.reset();
		}
		record->state = CostContextState::COSTED;
		context.cost_contexts.push_back(record);
	}

	// A physical refinement is specific to the implementation that produced it.
	void ReuseLogicalStatistics(const CostContext &source, CostContext &plan) {
		if (source.context != plan.context || !plan.derive_plan_statistics || plan.enforcer || source.enforcer ||
		    source.statistics_refined || !source.derive_plan_statistics || source.expression != plan.expression ||
		    source.children.size() != plan.children.size()) {
			return;
		}
		for (idx_t i = 0; i < plan.children.size(); i++) {
			budget.RecordMandatoryWork();
			auto &prior = *source.children[i];
			auto &input = *plan.children[i];
			if (input.statistics != prior.statistics || input.baseline_statistics != prior.baseline_statistics ||
			    input.key.group != prior.key.group || input.OwnsStatistics() != prior.OwnsStatistics()) {
				return;
			}
		}
		if (source.group_statistics != statistics.GetGroupStatisticsSnapshot(plan.key.group)) {
			return;
		}
		plan.group_statistics = source.group_statistics;
		plan.statistics = source.statistics;
		plan.baseline_statistics = source.baseline_statistics;
	}

	shared_ptr<CostContext> PrepareCost(OptimizationContext &context, OptimizationContextId id,
	                                    const SearchCandidate &candidate,
	                                    const vector<shared_ptr<const CostContext>> &children, bool initial = false,
	                                    optional_ptr<shared_ptr<CostContext>> suspended = nullptr) {
		shared_ptr<CostContext> plan;
		if (suspended && *suspended) {
			plan = std::move(*suspended);
		} else {
			plan = BeginCosting(context, id, candidate, children);
			if (!initial && plan->derive_plan_statistics && !plan->enforcer) {
				if (context.seed_plan) {
					ReuseLogicalStatistics(*context.seed_plan, *plan);
				}
				if (!plan->statistics) {
					auto prior = logical_statistics.find(LogicalStatisticsHash(*plan));
					if (prior != logical_statistics.end()) {
						if (auto source = prior->second.lock()) {
							ReuseLogicalStatistics(*source, *plan);
						}
					}
				}
			}
			plan->DeriveStatistics(memo, statistics, budget);
		}
		FinalizedCandidate finalized;
		if (candidate.finalize) {
			auto result = candidate.finalize(*plan, budget, initial);
			CheckStable();
			if (!result) {
				if (suspended && budget.IsExhausted()) {
					*suspended = std::move(plan);
				}
				return nullptr;
			}
			finalized = std::move(*result);
			if (!finalized.implementation.IsValid()) {
				throw InternalException("Invalid finalized implementation identity");
			}
		} else {
			finalized.implementation = candidate.implementation;
			finalized.parameters = candidate.parameters;
			finalized.properties = candidate.derive(context.key.required, ChildPropertyReferences(children));
			finalized.cost = candidate.cost;
			CheckStable();
		}
		if (candidate.parameters && !finalized.parameters) {
			throw InternalException("Candidate lost its finalized implementation parameters");
		}
		if (finalized.statistics) {
			plan->RefineStatistics(*finalized.statistics, budget);
		}
		plan->implementation = finalized.implementation;
		plan->parameters = std::move(finalized.parameters);
		plan->properties = std::move(finalized.properties);
		auto &properties = plan->properties;
		properties.Validate(context.key.environment.topology);
		const auto layout = memo.GetOutputLayout(context.key.group);
		for (auto &column : properties.columns) {
			if (column.slot >= layout.GetColumnCount() ||
			    !column.type.EqualsIncludingCollation(layout.GetType(column.slot))) {
				throw InternalException("CBO implementation derived an invalid output schema");
			}
		}
		plan->input = CostForContext(std::move(finalized.cost), context.key);
		if (!candidate.op->ValidContext(*plan)) {
			return nullptr;
		}
		if (!initial && plan->derive_plan_statistics && !plan->enforcer && !plan->statistics_refined) {
			logical_statistics.insert_or_assign(LogicalStatisticsHash(*plan), plan);
		}
		return plan;
	}

	// A hash only narrows the lookup. Exact equality with a representative establishes comparability.
	optional_ptr<OptimizationContext::PeerGroup> FindPeers(OptimizationContext &context, const CostContext &plan,
	                                                       FrontierCursor &cursor, bool initial) {
		if (!cursor.hash) {
			auto hash = MixContextHash(Hash(plan.input.output.batch_rows),
			                           Hash(idx_t(GetFinalizeSource(plan.input.operation))));
			hash = MixContextHash(hash, Hash(plan.properties.order.keys.size()));
			hash = MixContextHash(hash, plan.statistics ? plan.statistics->HashValue() : 0);
			cursor.hash = MixContextHash(hash, plan.baseline_statistics ? plan.baseline_statistics->HashValue() : 0);
		}
		auto entry = context.frontier_index.find(*cursor.hash);
		if (entry == context.frontier_index.end()) {
			return nullptr;
		}
		auto &groups = entry->second;
		for (; cursor.group < groups.size(); cursor.group++) {
			auto &peers = groups[cursor.group];
			if (cursor.matched) {
				return peers;
			}
			if (!VisitFrontier(initial)) {
				return nullptr;
			}
			if (Comparable(**peers.front(), plan)) {
				cursor.matched = true;
				return peers;
			}
		}
		return nullptr;
	}

	bool CanPrune(OptimizationContext &context, const CostContext &plan, const CostEstimate &lower,
	              FrontierCursor &cursor) {
		// PreferPlan ranks admitted plans first. Only a strictly cheaper, non-deferred plan can prune.
		if (!context.best || context.best->cost.total >= lower.total || lower.memory_check_deferred ||
		    lower.reclaimable_memory_bytes) {
			return false;
		}
		auto peers = FindPeers(context, plan, cursor, false);
		if (!peers) {
			return false;
		}
		auto &cost = (*peers->front())->cost;
		return cost.total < lower.total && !cost.reclaimable_memory_bytes && !cost.memory_check_deferred &&
		       cost.peak_memory_bytes <= lower.peak_memory_bytes &&
		       (!cost.memory_is_estimate || lower.memory_is_estimate);
	}

	enum class PricingMode : uint8_t { CANDIDATE, MANDATORY_SEED, OPTIONAL_SEED };

	void PriceCost(OptimizationContext &context, shared_ptr<CostContext> plan, FrontierCursor &cursor,
	               PricingMode mode = PricingMode::CANDIDATE) {
		const bool initial = mode != PricingMode::CANDIDATE;
		if (plan->state == CostContextState::COSTED) {
			UpdateFrontier(context, std::move(plan), cursor, initial);
			return;
		}
		PricingProgress local;
		auto &pricing = cursor.pricing ? *cursor.pricing : local;
		auto suspend = [&]() {
			if (!cursor.pricing) {
				cursor.pricing = make_uniq<PricingProgress>(std::move(local));
			}
		};
		auto &children = pricing.children;
		children.reserve(plan->children.size());
		while (children.size() < plan->children.size()) {
			if (initial) {
				if (mode == PricingMode::OPTIONAL_SEED && budget.DeadlineReached()) {
					suspend();
					return;
				}
				budget.RecordMandatoryWork();
			} else if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				suspend();
				return;
			}
			auto &child = plan->children[children.size()];
			children.push_back(child->cost);
			pricing.deferred_admission |= deferred_admissions.count(child->id.index) != 0;
			pricing.can_prune &= !child->cost.reclaimable_memory_bytes && !child->cost.memory_check_deferred;
		}
		auto &input = plan->input;
		const auto &op = memo.GetPhysicalExpression(plan->physical_expression).op;
		const auto local_model = op->CostModel();
		CostEstimate cost;
		try {
			// Even a dominated CTE can request a different producer order after costing.
			if (pruning && !initial && pricing.can_prune && !context.frontier.empty() &&
			    input.operation != CostOperation::CTE) {
				if (!pricing.lower) {
					if (!pricing.lower_started && !budget.TryConsumeWork(SearchWork::GENERATE)) {
						suspend();
						return;
					}
					pricing.lower_started = true;
					pricing.lower =
					    costs.GetLowerBound(input, context.key.environment.resources, children, local_model);
				}
				if (CanPrune(context, *plan, *pricing.lower, cursor)) {
					PublishCost(context, plan, *pricing.lower, true);
					pruned++;
					return;
				}
				if (budget.IsExhausted()) {
					suspend();
					return;
				}
				// A timeout in the full estimate must not replay the completed frontier scan.
				pricing.can_prune = false;
			}
			auto &model = mode == PricingMode::MANDATORY_SEED ? seed_costs : costs;
			cost = model.Estimate(input, context.key.environment.resources, children, local_model);
		} catch (const CostDeadline &) {
			suspend();
			return;
		}
		auto deferred_admission = pricing.deferred_admission;
		cursor.pricing.reset();
		PublishCost(context, plan, cost);
		if (!cost.feasible) {
			return;
		}
		const auto memory_limit = context.key.environment.resources.memory_limit_bytes;
		auto over_budget = cost.peak_memory_bytes > memory_limit;
		if (cost.deferred_memory) {
			const auto &memory = *cost.deferred_memory;
			over_budget = over_budget ||
			              memory.required_peak_bytes > MaxValue(0.0, memory_limit - memory.conditional_peak_bytes) ||
			              memory.conditional_peak_bytes > MaxValue(0.0, memory_limit - memory.required_peak_bytes);
		}
		// A conditional estimate that fits is not a deferred allocation admission.
		deferred_admission =
		    deferred_admission || (cost.memory_check_deferred &&
		                           (!cost.deferred_memory || over_budget ||
		                            (input.memory_check_deferred && input.operation != CostOperation::CTE) ||
		                            std::any_of(input.window_stages.begin(), input.window_stages.end(),
		                                        [](const CostInput &stage) { return stage.memory_check_deferred; })));
		if (deferred_admission) {
			deferred_admissions.insert(plan->id.index);
		}
		if (initial && PreferPlan(plan, context.seed_plan)) {
			context.seed_plan = plan;
		}
		UpdateFrontier(context, std::move(plan), cursor, initial);
	}

	void UpdateFrontier(OptimizationContext &context, shared_ptr<CostContext> plan, FrontierCursor &cursor,
	                    bool initial) {
		// Seed comparisons are mandatory. Only optional comparisons can suspend.
		optional_ptr<FrontierCursor> progress;
		if (!initial) {
			progress = cursor;
		}
		if (!cursor.best_checked) {
			if (PreferPlan(plan, context.best, progress)) {
				context.best = plan;
			}
			if (!initial && budget.IsExhausted()) {
				return;
			}
			cursor.best_checked = true;
		}
		auto peers = FindPeers(context, *plan, cursor, initial);
		if (!peers) {
			if (!initial && budget.IsExhausted()) {
				return;
			}
			context.frontier.push_back(std::move(plan));
			context.frontier_index[*cursor.hash].push_back({std::prev(context.frontier.end())});
			return;
		}
		for (; cursor.compare < peers->size(); cursor.compare++) {
			// The representative was already charged during lookup, possibly before full pricing.
			if (cursor.compare && !cursor.comparison && !VisitFrontier(initial)) {
				return;
			}
			auto &incumbent = *(*peers)[cursor.compare];
			if (DominatesCost(incumbent, plan, progress) || (!initial && budget.IsExhausted())) {
				return;
			}
		}
		for (; cursor.retain < peers->size(); cursor.retain++) {
			if (!cursor.comparison && !VisitFrontier(initial)) {
				return;
			}
			auto position = (*peers)[cursor.retain];
			auto dominated = DominatesCost(plan, *position, progress);
			if (!initial && budget.IsExhausted()) {
				return;
			}
			(dominated ? cursor.removed : cursor.retained).push_back(position);
		}
		// Publish only after all resumable comparisons have finished.
		for (auto position : cursor.removed) {
			context.frontier.erase(position);
		}
		context.frontier.push_back(std::move(plan));
		cursor.retained.push_back(std::prev(context.frontier.end()));
		*peers = std::move(cursor.retained);
	}

	struct SeedFrame {
		SeedFrame(OptimizationContextId id, vector<SearchCandidate> candidates)
		    : id(id), candidates(std::move(candidates)) {
		}
		OptimizationContextId id;
		vector<SearchCandidate> candidates;
		idx_t next = 0;
		vector<idx_t> order;
		vector<shared_ptr<const CostContext>> children;
		idx_t position = 0;
		optional<OptimizationContextId> child;
		unique_ptr<OptimizationContextKey> pending_key;

		void Advance() {
			next++;
			position = 0;
			order.clear();
			children.clear();
			child.reset();
		}
	};

	struct SeedProgress {
		vector<SeedFrame> frames;
		unordered_set<idx_t> active;
		// Only the top frame can be suspended between finalization and publication.
		shared_ptr<CostContext> pending;
		FrontierCursor frontier;
	};

	void StartSeed(OptimizationContextId id, SeedProgress &progress) {
		CheckStable();
		budget.RecordMandatoryWork();
		if (progress.frames.size() >= 1000) {
			throw InvalidInputException("CBO incumbent dependency depth exceeded");
		}
		auto &context = *contexts[id.index];
		if (context.seeded) {
			return;
		}
		if (!progress.active.insert(id.index).second) {
			throw InternalException("CBO incumbent has cyclic child contexts");
		}
		auto candidates =
		    implementations.GetSeedCandidates(context.key.group, context.key.required, context.key.environment, budget);
		CheckStable();
		progress.frames.emplace_back(id, std::move(candidates));
	}

	OptimizationContextKey ChildKey(const SearchCandidate &candidate, GroupId group, idx_t index,
	                                const OptimizationContextKey &parent,
	                                const vector<shared_ptr<const CostContext>> &children) {
		auto request = candidate.RequestChild(statistics, index, parent, children);
		CheckStable();
		return MakeKey(group, std::move(request.required),
		               request.environment ? *request.environment : parent.environment, parent.stage,
		               ChildInputs(parent, request, candidate.enforcer));
	}

	void Seed(OptimizationContextId id) {
		SeedProgress progress;
		ContinueSeed(id, progress, true);
	}

	// Keep the unfinished path with the requesting job. A different stage can abandon it safely.
	bool Seed(OptimizationContextId id, unique_ptr<SeedProgress> &suspended) {
		SeedProgress local;
		if (ContinueSeed(id, suspended ? *suspended : local, false)) {
			suspended.reset();
			return true;
		}
		if (!suspended) {
			suspended = make_uniq<SeedProgress>(std::move(local));
		}
		return false;
	}

	bool ContinueSeed(OptimizationContextId id, SeedProgress &progress, bool mandatory) {
		auto &frames = progress.frames;
		if (frames.empty()) {
			StartSeed(id, progress);
		}
		while (!frames.empty()) {
			if (!mandatory && budget.DeadlineReached()) {
				return false;
			}
			auto &frame = frames.back();
			auto &context = *contexts[frame.id.index];
			if (frame.next == frame.candidates.size()) {
				context.seeded = true;
				progress.active.erase(frame.id.index);
				frames.pop_back();
				continue;
			}
			auto &candidate = frame.candidates[frame.next];
			if (!progress.pending && frame.order.empty()) {
				budget.RecordMandatoryWork();
				if (!candidate.executable) {
					frame.Advance();
					continue;
				}
				ValidateCandidate(context, candidate);
				RegisterPhysicalExpression(context, candidate, nullptr);
				// Retry local admission failures. Leave combinations of nested fallbacks to optional search
				// when the consumer CTE already requires deferred admission itself.
				const auto &seed = context.seed_plan;
				if (!candidate.optimization_request && candidate.cost.operation == CostOperation::CTE &&
				    candidate.cost.cte_policy == CTEExecutionPolicy::MATERIALIZE &&
				    !context.key.inputs.cte_plans.empty() && seed && seed->expression == candidate.expression &&
				    seed->input.operation == CostOperation::CTE &&
				    seed->input.cte_policy == CTEExecutionPolicy::ADAPTIVE &&
				    (!deferred_admissions.count(seed->id.index) ||
				     (candidate.parameters && seed->children.size() == 2 &&
				      seed->children[1]->input.operation == CostOperation::CTE &&
				      deferred_admissions.count(seed->children[1]->id.index)))) {
					frame.Advance();
					continue;
				}
				frame.order = candidate.GetChildOptimizationOrder();
				frame.children.resize(memo.GetChildGroups(candidate.physical_expression).size());
			}
			if (frame.position < frame.order.size()) {
				const auto index = frame.order[frame.position];
				if (!frame.child) {
					auto group = memo.GetChildGroups(candidate.physical_expression)[index];
					auto key = frame.pending_key ? std::move(*frame.pending_key)
					                             : ChildKey(candidate, group, index, context.key, frame.children);
					frame.child = GetContext(std::move(key), mandatory);
					if (!frame.child) {
						frame.pending_key = make_uniq<OptimizationContextKey>(std::move(key));
						return false;
					}
					frame.pending_key.reset();
					StartSeed(*frame.child, progress);
					continue;
				}
				auto &child = *contexts[frame.child->index];
				auto plan = child.seed_plan ? child.seed_plan : child.best;
				if (!plan) {
					frame.Advance();
					continue;
				}
				if (plan->context != *frame.child) {
					throw InternalException("CBO seed child belongs to a different optimization context");
				}
				frame.children[index] = std::move(plan);
				frame.child.reset();
				frame.position++;
				continue;
			}
			if (!progress.pending) {
				progress.pending = PrepareCost(context, frame.id, candidate, frame.children, true);
			}
			auto &plan = progress.pending;
			if (plan && candidate.op->Enforce(context.key.required, plan->properties,
			                                  context.key.environment.topology) == cbo::Enforcement::SATISFIED) {
				if (!mandatory && budget.DeadlineReached()) {
					return false;
				}
				const auto mode = mandatory ? PricingMode::MANDATORY_SEED : PricingMode::OPTIONAL_SEED;
				PriceCost(context, plan, progress.frontier, mode);
				if (plan->state != CostContextState::COSTED) {
					return false;
				}
				progress.frontier = {};
			}
			plan.reset();
			if (candidate.complete_for_template && !context.prepared_seed) {
				context.prepared_seed = make_uniq<SearchCandidate>(std::move(candidate));
			}
			frame.Advance();
		}
		return true;
	}

	class ExpressionOptimizationJob final : public SearchJob {
	public:
		ExpressionOptimizationJob(State &search, OptimizationContextId context, SearchCandidate candidate,
		                          bool cte_refinement = false)
		    : search(search), context(context), candidate(std::move(candidate)), cte_refinement(cte_refinement) {
		}
		SearchJobResult Execute() override {
			search.CheckStable();
			auto &owner = *search.contexts[context.index];
			if (phase == ExpressionOptimizationState::INITIALIZED) {
				if (!initialized) {
					Trace();
					if (!search.budget.TryConsumeWork(SearchWork::GENERATE)) {
						return SearchJobResult::YIELD;
					}
					if (!candidate.executable) {
						return Complete();
					}
					search.ValidateCandidate(owner, candidate);
					order = candidate.GetChildOptimizationOrder();
					if (order.size() != search.memo.GetChildGroups(candidate.physical_expression).size()) {
						throw InternalException("CBO implementation child arity mismatch");
					}
					children.resize(order.size());
					initialized = true;
				}
				if (!candidate.finalize) {
					auto input = search.CostForContext(candidate.cost, owner.key);
					CostEstimate lower;
					try {
						lower = search.costs.GetLowerBound(input, owner.key.environment.resources, {},
						                                   candidate.op->CostModel());
					} catch (const CostDeadline &) {
						return SearchJobResult::YIELD;
					}
					if (!lower.feasible) {
						auto record = search.BeginCosting(owner, context, candidate, {});
						record->input = std::move(input);
						search.PublishCost(owner, record, lower, true);
						search.pruned++;
						return Complete();
					}
				}
				SetPhase(ExpressionOptimizationState::OPTIMIZING_CHILDREN);
			}
			if (phase == ExpressionOptimizationState::OPTIMIZING_CHILDREN) {
				const auto &inputs = search.memo.GetChildGroups(candidate.physical_expression);
				for (;;) {
					if (child_visit ? search.budget.DeadlineReached()
					                : !search.budget.TryConsumeWork(SearchWork::GENERATE)) {
						return SearchJobResult::YIELD;
					}
					child_visit = true;
					if (depth == order.size()) {
						child_visit = false;
						SetPhase(ExpressionOptimizationState::CHILDREN_OPTIMIZED);
						break;
					}
					auto child_index = order[depth];
					if (choices.size() == depth) {
						auto key = pending_key ? std::move(*pending_key)
						                       : search.ChildKey(candidate, inputs[child_index], child_index, owner.key,
						                                         children);
						auto child = search.GetContext(std::move(key), false);
						if (!child) {
							pending_key = make_uniq<OptimizationContextKey>(std::move(key));
							return SearchJobResult::YIELD;
						}
						pending_key.reset();
						choices.push_back({*child, nullopt, true});
					}
					auto &choice = choices[depth];
					auto &child = *search.contexts[choice.context.index];
					if (choice.seed_pending) {
						if (!search.Seed(choice.context, seed_progress)) {
							return SearchJobResult::YIELD;
						}
						choice.seed_pending = false;
					}
					if (child.state != OptimizationContextState::OPTIMIZED) {
						auto task = search.EnsureContextTask(choice.context);
						if (!search.scheduler->AddDependency(GetTaskId(), task)) {
							return SearchJobResult::YIELD;
						}
						child_visit = false;
						return SearchJobResult::YIELD;
					}
					child_visit = false;
					if (!choice.position) {
						choice.position = child.frontier.cbegin();
					}
					if (*choice.position == child.frontier.cend()) {
						choices.pop_back();
						if (!depth) {
							return Complete();
						}
						depth--;
						children[order[depth]].reset();
						++*choices.back().position;
						continue;
					}
					const auto &child_plan = **choice.position;
					if (!child_plan || child_plan->context != choice.context) {
						throw InternalException("CBO frontier child belongs to a different optimization context");
					}
					children[child_index] = child_plan;
					depth++;
				}
			}
			if (phase == ExpressionOptimizationState::CHILDREN_OPTIMIZED) {
				if (!pending) {
					auto prepared = search.PrepareCost(owner, context, candidate, children, false, costing);
					if (search.budget.IsExhausted()) {
						return SearchJobResult::YIELD;
					}
					pending = std::move(prepared);
				}
				if (!pending) {
					return NextCombination();
				}
				const auto enforcement =
				    candidate.op->Enforce(owner.key.required, pending->properties, owner.key.environment.topology);
				if (enforcement == cbo::Enforcement::PROHIBITED) {
					pending.reset();
					return NextCombination();
				}
				if (enforcement == cbo::Enforcement::REQUIRED) {
					if (enforcers.empty()) {
						auto batch = search.implementations.GetEnforcers(*pending, search.budget);
						search.CheckStable();
						if (search.budget.IsExhausted()) {
							return SearchJobResult::YIELD;
						}
						if (!batch.complete) {
							throw InternalException("Incomplete CBO enforcer enumeration without exhausted budget");
						}
						enforcers = std::move(batch.candidates);
					}
					for (; next_enforcer < enforcers.size(); next_enforcer++) {
						auto &enforcer = enforcers[next_enforcer];
						if (!enforcer.enforcer) {
							throw InternalException("CBO enforcer factory returned a regular implementation");
						}
						if (!search.RegisterPhysicalExpression(owner, enforcer, insertion)) {
							return SearchJobResult::YIELD;
						}
						auto id = enforcer.physical_expression;
						if (std::find(owner.enforcers.begin(), owner.enforcers.end(), id) == owner.enforcers.end()) {
							owner.enforcers.push_back(id);
						}
					}
					search.CheckStable();
					enforcers.clear();
					next_enforcer = 0;
					pending.reset();
					return NextCombination();
				}
				SetPhase(ExpressionOptimizationState::ENFORCED_PROPERTIES_CHECKED);
				return SearchJobResult::YIELD;
			}
			if (phase == ExpressionOptimizationState::ENFORCED_PROPERTIES_CHECKED) {
				if (!priced) {
					search.PriceCost(owner, pending, frontier);
					if (search.budget.IsExhausted()) {
						return SearchJobResult::YIELD;
					}
					frontier = {};
					priced = true;
				}
				if (!cte_refinement && pending->IsExecutable()) {
					if (!producer_request) {
						auto request = search.implementations.GetCTEProducerRequest(*pending, search.budget);
						search.CheckStable();
						if (search.budget.IsExhausted()) {
							return SearchJobResult::YIELD;
						}
						if (request) {
							producer_request = make_uniq<RequiredProperties>(std::move(*request));
						}
					}
					if (producer_request && !ScheduleProducer()) {
						return SearchJobResult::YIELD;
					}
				}
				priced = false;
				pending.reset();
				if (phase == ExpressionOptimizationState::OPTIMIZING_CTE_PRODUCER) {
					return SearchJobResult::YIELD;
				}
				SetPhase(ExpressionOptimizationState::SELF_OPTIMIZED);
				return SearchJobResult::YIELD;
			}
			if (phase == ExpressionOptimizationState::OPTIMIZING_CTE_PRODUCER) {
				SetPhase(ExpressionOptimizationState::SELF_OPTIMIZED);
				return SearchJobResult::YIELD;
			}
			if (phase == ExpressionOptimizationState::SELF_OPTIMIZED) {
				return NextCombination();
			}
			return SearchJobResult::COMPLETED;
		}

	private:
		bool ScheduleProducer() {
			while (next_request < cte_requests.size()) {
				if (!search.budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				auto duplicate = cte_requests[next_request++] == *producer_request;
				already_scheduled = already_scheduled || duplicate;
			}
			if (!already_scheduled) {
				if (!producer_task) {
					if (!search.budget.TryConsumeWork(SearchWork::GENERATE)) {
						return false;
					}
					auto refined = candidate;
					auto child_request = refined.child_request;
					refined.child_request = [child_request, required = *producer_request](
					                            idx_t index, const OptimizationContextKey &parent,
					                            const vector<shared_ptr<const CostContext>> &previous) {
						auto result = child_request(index, parent, previous);
						if (index == 0) {
							result.required = required;
						}
						return result;
					};
					producer_task = search.scheduler->ScheduleJob(
					    {SearchTaskType::OPTIMIZE_CTE, context.index, search.next_cte_request++, search.run},
					    make_uniq<ExpressionOptimizationJob>(search, context, std::move(refined), true));
				}
				if (!search.scheduler->AddDependency(GetTaskId(), *producer_task)) {
					return false;
				}
				cte_requests.push_back(std::move(*producer_request));
				producer_task.reset();
				SetPhase(ExpressionOptimizationState::OPTIMIZING_CTE_PRODUCER);
			}
			producer_request.reset();
			next_request = 0;
			already_scheduled = false;
			return true;
		}

		struct Choice {
			OptimizationContextId context;
			optional<OptimizationContext::Frontier::const_iterator> position;
			bool seed_pending;
		};
		void Trace() {
			search.scheduler->RecordState(GetTaskId(), static_cast<idx_t>(phase));
		}
		void SetPhase(ExpressionOptimizationState next) {
			phase = next;
			Trace();
		}
		SearchJobResult NextCombination() {
			if (!depth) {
				return Complete();
			}
			depth--;
			children[order[depth]].reset();
			++*choices.back().position;
			SetPhase(ExpressionOptimizationState::OPTIMIZING_CHILDREN);
			return SearchJobResult::YIELD;
		}
		SearchJobResult Complete() {
			SetPhase(ExpressionOptimizationState::COMPLETED);
			return SearchJobResult::COMPLETED;
		}
		State &search;
		OptimizationContextId context;
		SearchCandidate candidate;
		bool cte_refinement;
		vector<RequiredProperties> cte_requests;
		unique_ptr<RequiredProperties> producer_request;
		optional<SearchTaskId> producer_task;
		idx_t next_request = 0;
		bool already_scheduled = false;
		bool initialized = false;
		bool priced = false;
		FrontierCursor frontier;
		vector<SearchCandidate> enforcers;
		idx_t next_enforcer = 0;
		ExpressionOptimizationState phase = ExpressionOptimizationState::INITIALIZED;
		vector<idx_t> order;
		idx_t depth = 0;
		vector<Choice> choices;
		bool child_visit = false;
		unique_ptr<SeedProgress> seed_progress;
		unique_ptr<OptimizationContextKey> pending_key;
		PhysicalInsertionProgress insertion;
		vector<shared_ptr<const CostContext>> children;
		shared_ptr<CostContext> costing;
		shared_ptr<CostContext> pending;
	};

	class GroupOptimizationJob final : public SearchJob {
	public:
		GroupOptimizationJob(State &search, OptimizationContextId context, bool root)
		    : search(search), context(context), root(root) {
		}
		SearchJobResult Execute() override {
			if (phase == GroupOptimizationState::INITIALIZED) {
				search.budget.CheckInterrupt();
				Trace();
				auto group = root ? search.root_request->group : search.contexts[context.index]->key.group;
				if (search.jobs.GetState(group) < MemoState::IMPLEMENTED) {
					auto task = search.jobs.ScheduleImplementation(*search.scheduler, group);
					if (!search.scheduler->AddDependency(GetTaskId(), task)) {
						return SearchJobResult::YIELD;
					}
					return SearchJobResult::YIELD;
				}
				if (root) {
					search.RefreshRoot();
					context = search.root_context;
					search.context_tasks[context.index] = GetTaskId();
					search.optimization_started = true;
				}
				search.CheckStable();
				auto &owner = *search.contexts[context.index];
				search.jobs.BeginOptimization(owner.key.group);
				if (owner.state == OptimizationContextState::OPTIMIZED) {
					return Complete();
				}
				owner.state = OptimizationContextState::OPTIMIZING;
				SetPhase(GroupOptimizationState::OPTIMIZING_CHILDREN);
			}
			search.CheckStable();
			if (phase == GroupOptimizationState::OPTIMIZING_CHILDREN) {
				if (!CollectExpressions()) {
					return SearchJobResult::YIELD;
				}
				auto &owner = *search.contexts[context.index];
				if (high.empty()) {
					level = OptimizationLevel::LOW;
				}
				auto &expressions = level == OptimizationLevel::HIGH ? high : low;
				for (; next_template < expressions.size(); next_template++) {
					auto physical = expressions[next_template];
					if (pending_candidates.empty()) {
						SearchCandidateBatch batch;
						if (owner.prepared_seed && owner.prepared_seed->physical_expression == physical) {
							// Reuse preparation only. The expression job still optimizes children and finalizes cost.
							batch.candidates.push_back(std::move(*owner.prepared_seed));
							owner.prepared_seed.reset();
						} else {
							batch = search.implementations.PrepareCandidate(physical, owner.key.required,
							                                                owner.key.environment, search.budget);
						}
						search.CheckStable();
						if (!batch.complete) {
							if (!search.budget.IsExhausted()) {
								throw InternalException(
								    "Incomplete CBO candidate enumeration without exhausted budget");
							}
							// Retry this template without discarding completed siblings or publishing a partial level.
							return SearchJobResult::YIELD;
						}

						if (batch.candidates.size() > 100000 - candidate_heap.size()) {
							throw InvalidInputException("CBO implementation candidate limit exceeded");
						}
						pending_candidates = std::move(batch.candidates);
					}
					while (!pending_candidates.empty()) {
						if (search.budget.DeadlineReached()) {
							return SearchJobResult::YIELD;
						}
						auto &candidate = pending_candidates.back();
						auto &descriptor = search.memo.GetPhysicalExpression(physical);
						if (candidate.physical_expression != physical || candidate.expression != descriptor.origin ||
						    candidate.physical_operator != descriptor.implementation || !candidate.op ||
						    (candidate.op != descriptor.op && !descriptor.op->Matches(*candidate.op)) ||
						    candidate.enforcer != descriptor.enforcer ||
						    candidate.children != search.memo.GetChildGroups(physical)) {
							throw InternalException("Prepared CBO candidate differs from its implementation template");
						}
						candidate.op = descriptor.op;
						if (!request_count) {
							request_count =
							    candidate.op->OptimizationRequests(owner.key.required, candidate.children.size());
							if (request_count == 0 || request_count > 100000 - candidate_heap.size()) {
								throw InvalidInputException("Invalid CBO optimization request count");
							}
							if (request_count > 1 && candidate.optimization_request != 0) {
								throw InternalException("Ambiguous CBO optimization request numbering");
							}
						}
						// Keep the base candidate intact until all additional requests have been published.
						while (next_request < request_count) {
							if (!search.budget.TryConsumeWork(SearchWork::GENERATE)) {
								return SearchJobResult::YIELD;
							}
							candidate_heap.push_back(candidate);
							candidate_heap.back().optimization_request = next_request++;
							std::push_heap(candidate_heap.begin(), candidate_heap.end(), LaterCandidate);
						}
						next_request = 1;
						request_count = 0;
						candidate_heap.push_back(std::move(candidate));
						pending_candidates.pop_back();
						std::push_heap(candidate_heap.begin(), candidate_heap.end(), LaterCandidate);
					}
				}
				search.CheckStable();
				if (candidate_heap.empty()) {
					SetPhase(GroupOptimizationState::DAMPING_LEVEL);
					return SearchJobResult::YIELD;
				}
				vector<SearchCandidate>().swap(pending_candidates);
				search.scheduler->ScheduleChildren(GetTaskId(), candidate_heap.size(), [this](idx_t) {
					std::pop_heap(candidate_heap.begin(), candidate_heap.end(), LaterCandidate);
					auto &candidate = candidate_heap.back();
					search.budget.RecordMandatoryWork();
					if (candidate_heap.size() > 1) {
						auto &next = candidate_heap.front();
						if (next.implementation == candidate.implementation &&
						    next.expression == candidate.expression &&
						    next.optimization_request == candidate.optimization_request) {
							throw InternalException("Duplicate CBO implementation candidate");
						}
					}
					SearchTaskKey key {candidate.enforcer ? SearchTaskType::ENFORCE
					                                      : SearchTaskType::OPTIMIZE_EXPRESSION,
					                   context.index, next_expression++, search.run};
					auto child = make_uniq<ExpressionOptimizationJob>(search, context, std::move(candidate));
					candidate_heap.pop_back();
					if (candidate_heap.empty()) {
						vector<SearchCandidate>().swap(candidate_heap);
					}
					return pair<SearchTaskKey, unique_ptr<SearchJob>>(key, std::move(child));
				});
				return SearchJobResult::YIELD;
			}
			if (phase == GroupOptimizationState::DAMPING_LEVEL) {
				if (level == OptimizationLevel::HIGH) {
					level = OptimizationLevel::LOW;
					next_template = 0;
					SetPhase(GroupOptimizationState::OPTIMIZING_CHILDREN);
					return SearchJobResult::YIELD;
				}
				return Complete();
			}
			return SearchJobResult::COMPLETED;
		}

	private:
		static bool LaterCandidate(const SearchCandidate &left, const SearchCandidate &right) {
			if (left.implementation != right.implementation) {
				return left.implementation.index > right.implementation.index;
			}
			return left.expression != right.expression ? left.expression.index > right.expression.index
			                                           : left.optimization_request > right.optimization_request;
		}

		bool CollectExpressions() {
			auto &owner = *search.contexts[context.index];
			auto add = [&](GroupExpressionId id) {
				auto priority = search.memo.GetPhysicalExpression(id).optimization_level;
				// Late enforcers cannot wait for a priority level that has already finished.
				auto &queue = priority == OptimizationLevel::HIGH && level == OptimizationLevel::HIGH ? high : low;
				queue.push_back(id);
			};
			while (auto id = search.memo.NextPhysicalGroupExpression(owner.key.group, next_member, search.budget)) {
				auto &physical = search.memo.GetPhysicalExpression(*id);
				if (!physical.enforcer && physical.implementation_version == owner.key.implementations) {
					add(*id);
				}
			}
			if (search.budget.IsExhausted()) {
				return false;
			}
			for (; next_enforcer < owner.enforcers.size(); next_enforcer++) {
				if (!search.budget.TryConsumeWork(SearchWork::CONTEXT)) {
					return false;
				}
				add(owner.enforcers[next_enforcer]);
			}
			return true;
		}

		void Trace() {
			search.scheduler->RecordState(GetTaskId(), static_cast<idx_t>(phase));
		}
		void SetPhase(GroupOptimizationState next) {
			phase = next;
			Trace();
		}
		SearchJobResult Complete() {
			auto &owner = *search.contexts[context.index];
			owner.state = OptimizationContextState::OPTIMIZED;
			search.jobs.CompleteOptimization(owner.key.group);
			SetPhase(GroupOptimizationState::COMPLETED);
			return SearchJobResult::COMPLETED;
		}
		State &search;
		OptimizationContextId context;
		bool root;
		GroupOptimizationState phase = GroupOptimizationState::INITIALIZED;
		OptimizationLevel level = OptimizationLevel::HIGH;
		vector<GroupExpressionId> high;
		vector<GroupExpressionId> low;
		idx_t next_template = 0;
		idx_t next_member = 0;
		idx_t next_enforcer = 0;
		idx_t request_count = 0;
		idx_t next_request = 1;
		vector<SearchCandidate> pending_candidates;
		vector<SearchCandidate> candidate_heap;
		idx_t next_expression = 0;
	};

	SearchTaskId EnsureContextTask(OptimizationContextId id, bool root = false) {
		auto existing = context_tasks.find(id.index);
		if (existing != context_tasks.end()) {
			return existing->second;
		}
		auto &context = *contexts[id.index];
		auto task =
		    scheduler->ScheduleJob({SearchTaskType::OPTIMIZE, root ? DConstants::INVALID_INDEX : id.index, 0, run},
		                           make_uniq<GroupOptimizationJob>(*this, id, root));
		context_tasks.emplace(id.index, task);
		return task;
	}

	OptimizationContextId Begin(GroupId group, RequiredProperties required, const SearchEnvironment &environment,
	                            SearchStageId stage, OptimizationInputs inputs, bool defer_seed = false) {
		if (failed || running) {
			throw InternalException("Cannot reuse a failed CBO search or reenter a running search");
		}
		running = true;
		Synchronize();
		auto id = *GetContext(MakeKey(group, std::move(required), environment, stage, std::move(inputs)), true);
		if (!defer_seed) {
			Seed(id);
		}
		return id;
	}
};

SearchEngine::SearchEngine(Memo &memo, NativeStatisticsProvider &statistics, SearchBudget &budget,
                           PhysicalCandidateProvider &implementations, bool enable_pruning, idx_t maximum_contexts,
                           optional_ptr<NativeRuleSearch> rules, bool collect_trace,
                           optional_ptr<SearchTaskProfile> profile)
    : state(make_uniq<State>(memo, statistics, budget, implementations, enable_pruning, maximum_contexts, rules,
                             collect_trace, profile)) {
}

SearchEngine::~SearchEngine() = default;

shared_ptr<const CostContext> SearchEngine::CreateIncumbent(GroupId group, RequiredProperties required,
                                                            SearchEnvironment environment, SearchStageId stage,
                                                            OptimizationInputs inputs) {
	if (state->failed || state->running || state->staging) {
		state->failed = true;
		throw InternalException("Cannot reuse a failed CBO search or reenter a running search");
	}
	try {
		auto id = state->Begin(group, std::move(required), environment, stage, std::move(inputs));
		state->running = false;
		return state->contexts[id.index]->best;
	} catch (...) {
		state->failed = true;
		state->running = false;
		throw;
	}
}

SearchResult SearchEngine::Optimize(GroupId group, RequiredProperties required, SearchEnvironment environment,
                                    SearchStageId stage, OptimizationInputs inputs) {
	return OptimizeStages(group, std::move(required), {{stage}}, environment, std::move(inputs));
}

SearchResult SearchEngine::OptimizeStage(GroupId group, RequiredProperties required, SearchEnvironment environment,
                                         const SearchStage &stage, const vector<bool> &exploration_rules,
                                         OptimizationInputs inputs) {
	try {
		state->jobs.Prepare(stage.id.index, exploration_rules);
		// RefreshRoot seeds the current Memo even on an early stop. Timed stages need their seed before the clock.
		const bool defer_seed = !stage.time_limit_ms && !state->stage_results.empty() &&
		                        state->stage_results.back().result.best && state->jobs.HasExplorationRules() &&
		                        state->jobs.GetState(group) < MemoState::IMPLEMENTED;
		auto id = state->Begin(group, required, environment, stage.id, inputs, defer_seed);
		// Begin synchronizes provider/statistics versions and resolves the full optimization request.
		const bool resume = state->scheduler && state->suspended_revision &&
		                    *state->suspended_revision == state->memo.GetRevision() && state->root_context == id &&
		                    state->root_request && state->root_request->group == group &&
		                    state->root_request->stage == stage.id;
		state->suspended_revision.reset();
		state->root_request = State::RootRequest {group, std::move(required), environment, stage.id, std::move(inputs)};
		state->root_context = id;
		if (!resume) {
			state->optimization_started = false;
		}
		if (resume || state->contexts[id.index]->state != OptimizationContextState::OPTIMIZED ||
		    state->jobs.GetState(group) < MemoState::IMPLEMENTED) {
			SearchBudget::WorkScope work(state->budget, stage.optional_work_limit,
			                             SearchBudget::WorkScope::LimitMode::STOP_SEARCH, stage.time_limit_ms);
			if (!resume) {
				state->context_tasks.clear();
				state->scheduler =
				    make_uniq<SearchScheduler>(state->budget, 100000, state->collect_trace ? &state->events : nullptr,
				                               stage.id.index, state->profile);
				state->run++;
				state->scheduler->ScheduleJob({SearchTaskType::MAIN, 0, 0, state->run},
				                              make_uniq<State::MainJob>(*state));
			}
			auto result = state->scheduler->ExecuteTasks();
			if (result == SchedulerResult::BUDGET_EXHAUSTED) {
				if (!state->optimization_started) {
					state->RefreshRoot();
				}
				if (work.IsSearchStopped()) {
					state->suspended_revision = state->memo.GetRevision();
				}
				auto best = state->contexts[state->root_context.index]->best;
				state->running = false;
				const auto outcome =
				    work.IsTimedOut()
				        ? (best ? SearchOutcome::STAGE_TIMEOUT_WITH_PLAN : SearchOutcome::STAGE_TIMEOUT_WITHOUT_PLAN)
				    : work.IsSearchStopped()
				        ? (best ? SearchOutcome::STAGE_LIMIT_WITH_PLAN : SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN)
				        : (best ? SearchOutcome::BUDGET_WITH_PLAN : SearchOutcome::BUDGET_WITHOUT_PLAN);
				return {outcome, std::move(best)};
			}
		}
		state->CheckStable();
		auto best = state->contexts[state->root_context.index]->best;
		state->running = false;
		return {best ? SearchOutcome::COMPLETED : SearchOutcome::NO_FEASIBLE_PLAN, std::move(best)};
	} catch (...) {
		state->jobs.Clear();
		state->failed = true;
		state->running = false;
		throw;
	}
}

SearchResult SearchEngine::OptimizeStages(GroupId group, RequiredProperties required, const vector<SearchStage> &stages,
                                          SearchEnvironment environment, OptimizationInputs inputs) {
	if (state->failed || state->running || state->staging) {
		state->failed = true;
		throw InternalException("Cannot reuse a failed CBO search or reenter a running search");
	}
	try {
		auto sequence = stages;
		SearchStage::Validate(sequence, state->jobs.SelectExplorationRules(nullopt).size(), state->budget);
		vector<vector<bool>> exploration_rules;
		for (const auto &stage : sequence) {
			auto enabled = state->jobs.SelectExplorationRules(stage.exploration_rules);
			auto previous = state->stage_rules.find(stage.id.index);
			if (previous != state->stage_rules.end() && previous->second != enabled) {
				throw InvalidInputException("Cannot change a frozen CBO stage rule policy");
			}
			exploration_rules.push_back(std::move(enabled));
		}
		for (idx_t i = 0; i < sequence.size(); i++) {
			state->stage_rules.emplace(sequence[i].id.index, exploration_rules[i]);
		}
		state->staging = true;
		state->stage_results.clear();
		shared_ptr<const CostContext> best;
		bool limited = false;
		bool timed_out = false;
		for (idx_t i = 0; i < sequence.size(); i++) {
			const auto &stage = sequence[i];
			const auto before = state->budget.GetConsumedWork();
			auto result = OptimizeStage(group, required, environment, stage, exploration_rules[i], inputs);
			const auto used = state->budget.GetConsumedWork() - before;
			timed_out = timed_out || result.outcome == SearchOutcome::STAGE_TIMEOUT_WITH_PLAN ||
			            result.outcome == SearchOutcome::STAGE_TIMEOUT_WITHOUT_PLAN;
			limited = limited || result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN ||
			          result.outcome == SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN;
			state->budget.CheckInterrupt();
			auto statistics_version = state->statistics.GetVersion();
			auto implementation_version = state->implementations.GetVersion();
			auto current = [&](const shared_ptr<const CostContext> &plan) {
				return plan && plan->IsExecutable() && plan->key.statistics == statistics_version &&
				       plan->key.implementations == implementation_version;
			};
			if (!current(best)) {
				best.reset();
			}
			if (result.best) {
				if (!current(result.best)) {
					throw InternalException("CBO stage completed with an invalid selection");
				}
				if (state->PreferPlan(result.best, best)) {
					best = result.best;
				}
			}
			state->stage_results.push_back({stage.id, result, exploration_rules[i], used});
			if (result.outcome == SearchOutcome::BUDGET_WITH_PLAN ||
			    result.outcome == SearchOutcome::BUDGET_WITHOUT_PLAN) {
				state->staging = false;
				return {best ? SearchOutcome::BUDGET_WITH_PLAN : SearchOutcome::BUDGET_WITHOUT_PLAN, std::move(best)};
			}
			if (stage.cost_threshold && best && best->cost.total <= *stage.cost_threshold) {
				state->staging = false;
				return {SearchOutcome::COST_THRESHOLD_WITH_PLAN, std::move(best)};
			}
		}
		state->staging = false;
		if (timed_out) {
			return {best ? SearchOutcome::STAGE_TIMEOUT_WITH_PLAN : SearchOutcome::STAGE_TIMEOUT_WITHOUT_PLAN,
			        std::move(best)};
		}
		const auto outcome =
		    limited ? (best ? SearchOutcome::STAGE_LIMIT_WITH_PLAN : SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN)
		            : (best ? SearchOutcome::COMPLETED : SearchOutcome::NO_FEASIBLE_PLAN);
		return {outcome, std::move(best)};
	} catch (...) {
		state->jobs.Clear();
		state->failed = true;
		state->running = false;
		state->staging = false;
		throw;
	}
}

const vector<SearchStageResult> &SearchEngine::GetStageResults() const {
	return state->stage_results;
}

const OptimizationContext &SearchEngine::GetOptimizationContext(OptimizationContextId id) const {
	if (!id.IsValid() || id.index >= state->contexts.size()) {
		throw InternalException("Optimization context ID does not belong to this search");
	}
	return *state->contexts[id.index];
}

MemoState SearchEngine::GetMemoState(GroupId group) const {
	return state->jobs.GetState(group);
}

const vector<SearchEvent> &SearchEngine::GetJobEvents() const {
	return state->events;
}

idx_t SearchEngine::GetContextCount() const {
	return state->contexts.size();
}

idx_t SearchEngine::GetPrunedCandidateCount() const {
	return state->pruned;
}

idx_t SearchEngine::GetFrontierComparisonCount() const {
	return state->frontier_comparisons;
}

} // namespace duckdb
