#include "duckdb/optimizer/cbo/engine/search_engine.hpp"
#include "duckdb/optimizer/cbo/search/memo_search.hpp"
#include "duckdb/optimizer/cbo/search/physical_insertion.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/unordered_set.hpp"

#include <algorithm>
#include <cmath>

namespace duckdb {

template <class F>
static bool ValidateStages(const vector<SearchStage> &stages, SearchBudget &budget, F &&select_rules) {
	if (stages.empty()) {
		throw InvalidInputException("CBO search requires at least one stage");
	}
	bool explore = false;
	unordered_set<idx_t> identities;
	for (const auto &stage : stages) {
		budget.RecordMandatoryWork();
		if (!stage.id.IsValid() || !identities.insert(stage.id.index).second) {
			throw InvalidInputException("CBO search stages require valid unique identities");
		}
		if (stage.cost_threshold && (!std::isfinite(*stage.cost_threshold) || *stage.cost_threshold < 0)) {
			throw InvalidInputException("CBO stage cost threshold must be finite and nonnegative");
		}
		const bool active = !stage.exploration_rules || !stage.exploration_rules->empty();
		if (stage.resume_pricing && active) {
			throw InvalidInputException("CBO pricing recovery stage requires an empty exploration rule set");
		}
		explore |= active;
		select_rules(stage);
	}
	return explore;
}

bool SearchStage::Validate(const vector<SearchStage> &stages, idx_t rule_count, SearchBudget &budget) {
	return ValidateStages(stages, budget, [&](const SearchStage &stage) {
		if (stage.exploration_rules && !stage.exploration_rules->empty()) {
			MemoSearch::RuleMask(*stage.exploration_rules, rule_count, budget);
		}
	});
}

ChildOptimizationRequest SearchCandidate::RequestChild(NativeStatisticsProvider &statistics, idx_t slot,
                                                       const OptimizationContextKey &parent,
                                                       const vector<shared_ptr<const CostContext>> &selected) const {
	if (!op || slot >= children.size() || !inputs) {
		throw InternalException("Invalid physical input request");
	}
	auto result = inputs->Request(slot, parent, selected);
	if (refined_input && refined_input->first == slot) {
		result.required = refined_input->second;
	}
	op->RefineInput({slot, optimization_request, expression, parent, selected, statistics}, result);
	if (statistics_demand) {
		statistics_demand->Apply(slot, parent, result);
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

static bool SameStatisticsPair(const shared_ptr<const NativeStatisticsSnapshot> &left,
                               const shared_ptr<const NativeStatisticsSnapshot> &left_baseline,
                               const shared_ptr<const NativeStatisticsSnapshot> &right,
                               const shared_ptr<const NativeStatisticsSnapshot> &right_baseline) {
	return SameStatisticsSnapshot(left, right) && ((left == left_baseline && right == right_baseline) ||
	                                               SameStatisticsSnapshot(left_baseline, right_baseline));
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
		if (!(view->version == key->statistics) || view->group != key->group ||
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
	if (!(key->statistics == provider.GetVersion())) {
		throw InvalidInputException("CBO plan statistics belong to a different query or Memo version");
	}
	if (statistics || baseline_statistics) {
		auto validate = [&](const auto &snapshot) {
			if (snapshot && (!(snapshot->version == key->statistics) || snapshot->group != key->group ||
			                 !snapshot->HasCurrentGroup(memo, budget))) {
				throw InvalidInputException("stale or foreign CBO cost context statistics identity");
			}
		};
		validate(statistics);
		if (baseline_statistics != statistics) {
			validate(baseline_statistics);
		}
		if (!statistics || !baseline_statistics) {
			throw InternalException("CBO cost context has a partial statistics pair");
		}
		return;
	}
	if (state != CostContextState::COSTING) {
		throw InternalException("CBO statistics require a costing context");
	}
	const bool correlated = !memo.GetCorrelatedColumns(key->group).empty();
	auto canonical = provider.GetGroupStatisticsSnapshot(key->group);
	bool needs_new = derive_plan_statistics || correlated;
	if (!enforcer) {
		const auto type = memo.GetOperatorSnapshot(expression).GetOperator().type;
		needs_new =
		    needs_new || type == LogicalOperatorType::LOGICAL_CTE_REF || type == LogicalOperatorType::LOGICAL_DELIM_GET;
	}
	bool has_delta = false;
	vector<shared_ptr<const NativeStatisticsSnapshot>> inputs;
	if (!enforcer) {
		inputs.reserve(children.size());
	}
	for (auto &child : children) {
		budget.RecordMandatoryWork();
		if (!child || !child->IsExecutable() || child->key->stage != key->stage) {
			throw InvalidInputException("CBO plan statistics require completed children with a baseline");
		}
		if (!(child->statistics->version == key->statistics) ||
		    !(child->baseline_statistics->version == key->statistics)) {
			throw InvalidInputException("CBO plan statistics have a foreign selected child");
		}
		if (child->statistics->group != child->key->group || child->baseline_statistics->group != child->key->group ||
		    child->statistics->bindings != memo.GetOriginalOutputBindings(child->key->group) ||
		    child->baseline_statistics->bindings != child->statistics->bindings) {
			throw InvalidInputException("CBO plan statistics change the selected child's output coordinates");
		}
		if (!enforcer) {
			inputs.push_back(child->baseline_statistics);
			has_delta = has_delta || !SameStatisticsSnapshot(child->statistics, child->baseline_statistics);
			needs_new = needs_new || child->OwnsStatistics();
		}
	}
	PlanStatistics result;
	if (enforcer) {
		if (children.size() != 1 || children[0]->statistics->bindings != canonical->bindings ||
		    memo.ResolveGroup(children[0]->key->group) != memo.ResolveGroup(key->group)) {
			throw InvalidInputException("CBO plan statistics require a same-group enforcer child");
		}
		result = {children[0]->statistics, children[0]->baseline_statistics};
	} else if (needs_new) {
		auto derive = [&](bool baseline) {
			vector<NativeStatisticsScope> outer;
			for (auto &input : key->inputs.outer_statistics) {
				budget.RecordMandatoryWork();
				if (!baseline || input.baseline) {
					outer.push_back({baseline ? input.baseline : input.selected, input.depth});
					has_delta = has_delta || !SameStatisticsSnapshot(input.selected, input.baseline);
				}
			}
			vector<NativeCTEStatistics> ctes;
			for (auto &input : key->inputs.cte_statistics) {
				budget.RecordMandatoryWork();
				if (!baseline || input.baseline) {
					ctes.push_back({input.cte, baseline ? input.baseline : input.selected});
					has_delta = has_delta || !SameStatisticsSnapshot(input.selected, input.baseline);
				}
			}
			if (!baseline) {
				inputs.clear();
				for (auto &child : children) {
					budget.RecordMandatoryWork();
					inputs.push_back(child->statistics);
				}
			}
			if (physical_expression.IsValid()) {
				const auto &op = memo.GetPhysicalExpression(physical_expression).op;
				if (const auto cover = op->UnaryCoverage()) {
					for (idx_t i = cover->size(); i > 1; i--) {
						budget.RecordMandatoryWork();
						const auto step = (*cover)[i - 1];
						inputs = {provider.GetPlanStatisticsSnapshot(step, memo.GetExpressionGroup(step), inputs, outer,
						                                             ctes)};
					}
				}
			}
			return provider.GetPlanStatisticsSnapshot(expression, key->group, inputs, outer, ctes);
		};
		result.baseline = derive(true);
		result.current = has_delta ? derive(false) : result.baseline;
		CanonicalizeStatistics(result.current, result.baseline, canonical);
	} else {
		result = {canonical, canonical};
	}
	group_statistics = std::move(canonical);
	statistics = std::move(result.current);
	baseline_statistics = std::move(result.baseline);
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
	return depth == other.depth && SameStatisticsPair(selected, baseline, other.selected, other.baseline);
}

bool CTEStatisticsInput::operator==(const CTEStatisticsInput &other) const {
	return cte == other.cte && SameStatisticsPair(selected, baseline, other.selected, other.baseline);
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

bool DominatesMemory(const CostEstimate &left, const CostEstimate &right) {
	// Equal peaks can leave different amounts live in the parent pipeline or after its next sink.
	const auto &a = left.deferred_memory;
	const auto &b = right.deferred_memory;
	if (bool(a) != bool(b) ||
	    (a && (a->conditional_peak_bytes != b->conditional_peak_bytes ||
	           a->output_pipeline_bytes != b->output_pipeline_bytes || a->retained_bytes != b->retained_bytes))) {
		return false;
	}
	if (left.peak_memory_bytes > right.peak_memory_bytes ||
	    left.released_on_drain_bytes < right.released_on_drain_bytes) {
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

pair<hash_t, hash_t> StatisticsHashes(const shared_ptr<const NativeStatisticsSnapshot> &selected,
                                      const shared_ptr<const NativeStatisticsSnapshot> &baseline) {
	const auto current = selected ? selected->HashValue() : 0;
	return {current, baseline == selected ? current : (baseline ? baseline->HashValue() : 0)};
}

hash_t HashContextKey(const OptimizationContextKey &key) {
	auto hash = MixContextHash(Hash(key.group.index), Hash(key.stage.index));
	for (auto &column : key.inputs.relational.statistics_columns) {
		hash = MixContextHash(MixContextHash(hash, Hash(column.slot)), column.type.Hash());
	}
	auto mix_statistics = [&](const auto &input) {
		const auto hashes = StatisticsHashes(input.selected, input.baseline);
		hash = MixContextHash(hash, hashes.first);
		hash = MixContextHash(hash, Hash(bool(input.baseline)));
		if (input.baseline) {
			hash = MixContextHash(hash, hashes.second);
		}
	};
	hash = MixContextHash(hash, Hash(key.inputs.outer_statistics.size()));
	for (auto &input : key.inputs.outer_statistics) {
		hash = MixContextHash(hash, Hash(input.depth));
		mix_statistics(input);
	}
	hash = MixContextHash(hash, Hash(key.inputs.cte_statistics.size()));
	for (auto &input : key.inputs.cte_statistics) {
		hash = MixContextHash(hash, Hash(input.cte.index));
		mix_statistics(input);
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
	      PhysicalCandidateProvider &implementations, bool pruning, idx_t maximum_contexts,
	      optional_ptr<NativeRuleSearch> rules, bool collect_trace, optional_ptr<SearchTaskProfile> profile,
	      CostHistory history)
	    : memo(memo), statistics(statistics), budget(budget), implementations(implementations), pruning(pruning),
	      maximum_contexts(ValidateSession(memo, budget, maximum_contexts, rules)), requests(memo),
	      jobs(memo, budget, rules, &implementations), collect_trace(collect_trace), profile(profile),
	      history(history) {
	}

	static idx_t ValidateSession(const Memo &memo, const SearchBudget &budget, idx_t maximum_contexts,
	                             optional_ptr<NativeRuleSearch> rules) {
		if (!maximum_contexts || maximum_contexts > 100000) {
			throw InvalidInputException("CBO context limit must be between 1 and 100000");
		}
		if (rules) {
			rules->ValidateSession(memo, budget);
		}
		return maximum_contexts;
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
	idx_t maximum_contexts;
	enum class Status : uint8_t { IDLE, RUNNING, FAILED };
	Status status = Status::IDLE;
	vector<SearchStageResult> stage_results;
	struct CompletedRoot {
		OptimizationContextId context;
		idx_t revision;
		idx_t expressions;
	};
	optional<CompletedRoot> completed_root;
	SearchStageId final_stage;
	// A stale price can motivate earlier progress, but cannot bound the new search.
	optional<double> invalidated_cost;
	unordered_map<idx_t, vector<bool>> frozen_stage_rules;
	optional<StatisticsVersion> statistics_version;
	struct ValidatedLayout {
		idx_t revision;
		weak_ptr<const NativeStatisticsSnapshot> snapshot;
	};
	unordered_map<idx_t, ValidatedLayout> validated_layouts;
	idx_t implementation_version = 0;
	idx_t scheduler_run = 0;
	idx_t next_refinement = 0;
	idx_t cost_context_count = 0;
	idx_t pruned = 0;
	idx_t frontier_comparisons = 0;
	vector<unique_ptr<OptimizationContext>> contexts;
	// Estimates outlive discarded prices, including those prepared by sibling jobs before publication.
	struct LogicalEstimate {
		struct Input {
			PlanStatistics statistics;
			bool owned;
		};
		OptimizationContextId context;
		GroupExpressionId expression;
		shared_ptr<const NativeStatisticsSnapshot> group;
		PlanStatistics result;
		vector<Input> children;
	};
	unordered_map<hash_t, LogicalEstimate> logical_statistics;
	MemoRequestRegistry requests;
	MemoSearch jobs;
	bool collect_trace;
	optional_ptr<SearchTaskProfile> profile;
	CostHistory history;
	vector<SearchEvent> events;
	GroupId root_group;
	OptimizationContextId root_context;
	bool optimization_started = false;
	optional<idx_t> suspended_revision;
	unique_ptr<SearchScheduler> scheduler;

	template <class F>
	auto Run(F &&search) {
		if (status != Status::IDLE) {
			status = Status::FAILED;
			throw InternalException("Cannot reuse a failed CBO search or reenter a running search");
		}
		status = Status::RUNNING;
		try {
			auto result = search();
			// A callback can catch a rejected recursive call.
			if (status != Status::RUNNING) {
				throw InternalException("Cannot continue a failed CBO search");
			}
			status = Status::IDLE;
			return result;
		} catch (...) {
			status = Status::FAILED;
			jobs.Clear();
			throw;
		}
	}

	void CheckStable() {
		if (status != Status::RUNNING) {
			throw InternalException("Cannot continue a failed CBO search");
		}
		budget.CheckInterrupt();
		if (!statistics_version || !(statistics.GetVersion() == *statistics_version) ||
		    implementation_version != implementations.GetVersion()) {
			throw InternalException("Inputs changed during CBO search");
		}
	}

	bool SynchronizeInputs(bool rebind_root) {
		const auto version = statistics.GetVersion();
		const auto provider_version = implementations.GetVersion();
		if (statistics_version && version == *statistics_version && provider_version == implementation_version) {
			return false;
		}
		if (rebind_root) {
			// Exploration can change the Memo while the scheduler is running.
			if (optimization_started || (statistics_version && version.memo == statistics_version->memo)) {
				throw InternalException("Inputs changed during CBO search");
			}
		} else {
			scheduler.reset();
		}
		requests.Clear();
		logical_statistics.clear();
		validated_layouts.clear();
		contexts.clear();
		completed_root.reset();
		statistics_version = version;
		implementation_version = provider_version;
		return true;
	}

	enum class RootPhase : uint8_t { IMPLEMENTED, STOPPED, FINAL_ATTEMPT };
	void RebindRoot(RootPhase phase) {
		// A merge can remap the old canonical group's slots. Keep the immutable key across invalidation.
		auto key = contexts[root_context.index]->key;
		optional_ptr<const CostContext> previous;
		if (SynchronizeInputs(true)) {
			// Without another pricing pass, rebuild the previous choice where the request still matches.
			if (phase == RootPhase::FINAL_ATTEMPT && !stage_results.empty()) {
				previous = stage_results.back().result.best.get();
			}
			root_context = *FindOrCreateContext(
			    MakeContextKey(key->group, key->required, key->environment, key->stage, key->inputs), true);
		} else if (phase == RootPhase::IMPLEMENTED && completed_root &&
		           completed_root->revision == memo.GetRevision() &&
		           completed_root->expressions == memo.GetExpressionCount()) {
			// Physical insertions need not change the logical revision. Preserve the original stage key.
			root_context = completed_root->context;
			return;
		}
		SeedRoot(root_context, previous);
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
		// An immutable input can feed many requests. A logical change can invalidate any of its dependencies.
		const auto revision = memo.GetRevision();
		auto found = validated_layouts.find(snapshot->group.index);
		if (found != validated_layouts.end() && found->second.revision == revision &&
		    found->second.snapshot.lock() == snapshot) {
			return;
		}
		snapshot->ValidateLayout(memo, budget);
		validated_layouts.insert_or_assign(snapshot->group.index, ValidatedLayout {revision, snapshot});
	}

	void ValidateStatisticsPair(const shared_ptr<const NativeStatisticsSnapshot> &selected,
	                            const shared_ptr<const NativeStatisticsSnapshot> &baseline) {
		ValidateStatisticsSnapshot(selected);
		if (baseline && baseline != selected) {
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
		auto normalize = [&](auto &entries, auto validate, const auto &conflict) {
			std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) { return a.cte < b.cte; });
			idx_t count = 0;
			for (idx_t i = 0; i < entries.size(); i++) {
				budget.RecordMandatoryWork();
				auto &entry = entries[i];
				validate(entry);
				if (count && entries[count - 1].cte == entry.cte) {
					if (!(entries[count - 1] == entry)) {
						throw InvalidInputException(conflict);
					}
					continue;
				}
				if (i != count) {
					entries[count] = std::move(entry);
				}
				count++;
			}
			entries.resize(count);
		};
		auto validate_statistics = [&](const CTEStatisticsInput &input) {
			if (!input.cte.IsValid()) {
				throw InvalidInputException("CBO CTE statistics have an invalid producer identity");
			}
			ValidateStatisticsPair(input.selected, input.baseline);
		};
		normalize(inputs.cte_statistics, validate_statistics, "CBO CTE statistics have ambiguous producer inputs");

		// Both inputs are ordered by producer, but a statistics entry need not have a selected plan.
		auto population = inputs.cte_statistics.begin();
		auto validate_plan = [&](const CTEPlanInput &input) {
			auto &producer = input.producer;
			if (!input.cte.IsValid() || !producer || !producer->id.IsValid() || !producer->IsExecutable() ||
			    producer->key->stage != stage || producer->key->implementations != implementation_version ||
			    !(producer->key->statistics == *statistics_version)) {
				throw InvalidInputException("CBO CTE physical input requires a current selected producer");
			}
			while (population != inputs.cte_statistics.end() && population->cte < input.cte) {
				budget.RecordMandatoryWork();
				++population;
			}
			if (population == inputs.cte_statistics.end() || population->cte != input.cte ||
			    !SameStatisticsPair(population->selected, population->baseline, producer->statistics,
			                        producer->baseline_statistics)) {
				throw InvalidInputException("CBO CTE physical input changes its selected producer statistics pair");
			}
		};
		normalize(inputs.cte_plans, validate_plan, "CBO CTE physical inputs have ambiguous producers");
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

	OptimizationContextKey MakeContextKey(GroupId group, RequiredProperties required,
	                                      const SearchEnvironment &environment, SearchStageId stage,
	                                      OptimizationInputs inputs) {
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
		auto remap_columns = [&](vector<PropertyColumn> &columns, optional_ptr<const MemoOutputLayout> layout) {
			bool ordered = true;
			idx_t next = 0;
			for (auto &column : columns) {
				budget.RecordMandatoryWork();
				column.slot = remap(column.slot);
				if (layout && !column.type.EqualsIncludingCollation(layout->GetType(column.slot))) {
					throw InvalidInputException("CBO relational statistics request changes a column type");
				}
				ordered = ordered && column.slot >= next;
				next = column.slot + 1;
			}
			if (!ordered) {
				std::sort(columns.begin(), columns.end(), [](const PropertyColumn &left, const PropertyColumn &right) {
					return left.slot < right.slot;
				});
				if (layout) {
					columns.erase(std::unique(columns.begin(), columns.end()), columns.end());
				}
			}
		};
		remap_columns(required.columns, nullptr);
		for (auto &order : required.order.keys) {
			order.slot = remap(order.slot);
		}
		for (auto &slot : required.single_value_partitions) {
			slot = remap(slot);
		}
		for (auto &slot : required.distribution.keys) {
			slot = remap(slot);
		}
		auto &columns = inputs.relational.statistics_columns;
		if (!columns.empty()) {
			const auto layout = memo.GetOutputLayout(canonical);
			remap_columns(columns, layout);
		}
		ValidateStatisticsInputs(canonical, required, inputs, stage);
		return {canonical, std::move(required), *statistics_version, implementation_version, environment,
		        stage,     std::move(inputs)};
	}

	optional<OptimizationContextId> FindOrCreateContext(OptimizationContextKey &&key, bool mandatory,
	                                                    optional_ptr<const OptimizationContext> parent = nullptr) {
		const bool bounded_root = !parent && pruning && implementations.CanBoundRootCost(key);
		auto objective = [&](OptimizationContextId id) {
			return parent ? parent->cost_objective : bounded_root ? id : OptimizationContextId();
		};
		auto hash = HashContextKey(key);
		if (parent && parent->cost_objective.IsValid()) {
			hash = MixContextHash(hash, Hash(parent->cost_objective.index));
		}
		const auto &bucket = requests.Lookup(key.group, hash);
		for (auto id : bucket) {
			budget.RecordMandatoryWork();
			if (contexts[id.index]->cost_objective == objective(id) && *contexts[id.index]->key == key) {
				return id;
			}
		}
		if (contexts.size() >= maximum_contexts) {
			throw InvalidInputException("CBO context limit exceeded");
		}
		if (!mandatory && !budget.TryConsumeWork(SearchWork::CONTEXT)) {
			return nullopt;
		}
		budget.RecordMandatoryWork();
		auto context = make_uniq<OptimizationContext>(std::move(key));
		auto id = OptimizationContextId(contexts.size());
		context->cost_objective = objective(id);
		contexts.push_back(std::move(context));
		try {
			requests.Insert(contexts.back()->key->group, hash, id);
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
		    (!candidate.properties && !candidate.pricing) || (!candidate.children.empty() && !candidate.inputs) ||
		    memo.ResolveGroup(memo.GetExpressionGroup(candidate.expression)) != context.key->group) {
			throw InternalException("Invalid CBO implementation descriptor");
		}
		if (!candidate.pricing && candidate.children.size() != candidate.cost.inputs.size()) {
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
		physical.source_transform = candidate.source_transform;
		physical.implementation = candidate.physical_operator;
		physical.op = candidate.op;
		physical.implementation_version = context.key->implementations;
		physical.enforcer = candidate.enforcer;
		if (candidate.enforcer) {
			physical.order = context.key->required.order;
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
		double child_total = 0;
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
		OptimizationContext::PeerGroup retained;
		OptimizationContext::PeerGroup removed;
	};

	bool PreferPlan(const shared_ptr<const CostContext> &left, const shared_ptr<const CostContext> &right,
	                optional_ptr<FrontierCursor> cursor = nullptr) {
		if (right) {
			auto left_deferred = left->cost.deferred_admission;
			auto right_deferred = right->cost.deferred_admission;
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
		return SameParentCostInputs(left, right) &&
		       SameStatisticsPair(left.statistics, left.baseline_statistics, right.statistics,
		                          right.baseline_statistics) &&
		       left.properties == right.properties;
	}

	static bool CanDominate(const CostEstimate &left, const CostEstimate &right) {
		// A conditional buffer can fit even when both plans defer the memory check.
		return left.total <= right.total && (!left.deferred_admission || right.deferred_admission) &&
		       (!left.memory_check_deferred || right.memory_check_deferred) && DominatesMemory(left, right) &&
		       (!left.memory_is_estimate || right.memory_is_estimate);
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
		auto cost = make_shared_ptr<CostContext>(context.key);
		cost->id = CostContextId(cost_context_count++);
		cost->context = id;
		cost->implementation = candidate.implementation;
		cost->parameters = candidate.parameters;
		cost->optimization_request = candidate.optimization_request;
		cost->derive_plan_statistics = candidate.derive_plan_statistics;
		cost->expression = candidate.expression;
		cost->physical_expression = candidate.physical_expression;
		cost->enforcer = candidate.enforcer;
		for (auto &child : children) {
			if (!child || !child->IsExecutable() || child->key->stage != context.key->stage) {
				throw InternalException("CBO costing requires completed child costs from the current stage");
			}
		}
		cost->children = children;
		cost->state = CostContextState::COSTING;
		return cost;
	}

	hash_t LogicalStatisticsHash(const CostContext &plan) {
		auto hash = MixContextHash(Hash(plan.key->group.index), Hash(plan.expression.index));
		for (auto &input : plan.key->inputs.cte_statistics) {
			budget.RecordMandatoryWork();
			hash = MixContextHash(hash, input.selected->HashValue());
		}
		for (auto &child : plan.children) {
			budget.RecordMandatoryWork();
			hash = MixContextHash(hash, Hash(child->OwnsStatistics()));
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
		if (history == CostHistory::KEEP) {
			context.cost_contexts.push_back(record);
		}
	}

	// Physical requests can share a logical estimate only for the same derivation inputs.
	void ReuseLogicalStatistics(const LogicalEstimate &source, CostContext &plan) {
		const auto &key = *contexts[source.context.index]->key;
		if (key.group != plan.key->group || source.expression != plan.expression ||
		    !(key.statistics == plan.key->statistics) || source.children.size() != plan.children.size() ||
		    key.inputs.outer_statistics != plan.key->inputs.outer_statistics ||
		    key.inputs.cte_statistics != plan.key->inputs.cte_statistics) {
			return;
		}
		for (idx_t i = 0; i < plan.children.size(); i++) {
			budget.RecordMandatoryWork();
			const auto &prior = source.children[i];
			auto &input = *plan.children[i];
			if (input.key->group != prior.statistics.current->group || input.OwnsStatistics() != prior.owned ||
			    !SameStatisticsPair(input.statistics, input.baseline_statistics, prior.statistics.current,
			                        prior.statistics.baseline)) {
				return;
			}
		}
		if (source.group != statistics.GetGroupStatisticsSnapshot(plan.key->group)) {
			return;
		}
		plan.group_statistics = source.group;
		plan.statistics = source.result.current;
		plan.baseline_statistics = source.result.baseline;
	}

	shared_ptr<CostContext> PrepareCostContext(OptimizationContext &context, OptimizationContextId id,
	                                           const SearchCandidate &candidate,
	                                           const vector<shared_ptr<const CostContext>> &children,
	                                           bool is_seed = false,
	                                           optional_ptr<shared_ptr<CostContext>> suspended = nullptr) {
		const bool resuming = suspended && *suspended;
		auto plan = resuming ? std::move(*suspended) : BeginCosting(context, id, candidate, children);
		optional<hash_t> statistics_hash;
		if (plan->derive_plan_statistics && !plan->enforcer &&
		    !(plan->physical_expression.IsValid() &&
		      memo.GetPhysicalExpression(plan->physical_expression).op->UnaryCoverage())) {
			statistics_hash = LogicalStatisticsHash(*plan);
		}
		if (!resuming) {
			if (statistics_hash) {
				auto prior = logical_statistics.find(*statistics_hash);
				if (prior != logical_statistics.end()) {
					ReuseLogicalStatistics(prior->second, *plan);
					if (plan->statistics) {
						statistics_hash.reset();
					}
				}
			}
			plan->DeriveStatistics(memo, statistics, budget);
		}
		FinalizedCandidate finalized;
		if (candidate.pricing) {
			auto result = candidate.pricing.Evaluate(*plan, budget, is_seed);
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
			finalized.properties =
			    candidate.properties->Derive(context.key->required, ChildPropertyReferences(children));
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
		plan->registration = std::move(finalized.registration);
		plan->properties = std::move(finalized.properties);
		auto &properties = plan->properties;
		properties.Validate(context.key->environment.topology);
		const auto layout = memo.GetOutputLayout(context.key->group);
		for (auto &column : properties.columns) {
			if (column.slot >= layout.GetColumnCount() ||
			    !column.type.EqualsIncludingCollation(layout.GetType(column.slot))) {
				throw InternalException("CBO implementation derived an invalid output schema");
			}
		}
		plan->input = CostForContext(std::move(finalized.cost), *context.key);
		if (!candidate.op->ValidContext(*plan)) {
			return nullptr;
		}
		if (statistics_hash && !plan->statistics_refined) {
			auto &estimate = logical_statistics[*statistics_hash];
			estimate.context = id;
			estimate.expression = plan->expression;
			estimate.group = plan->group_statistics;
			estimate.result = {plan->statistics, plan->baseline_statistics};
			estimate.children.clear();
			estimate.children.reserve(children.size());
			for (auto &child : children) {
				estimate.children.push_back({{child->statistics, child->baseline_statistics}, child->OwnsStatistics()});
			}
		}
		return plan;
	}

	// A hash only narrows the lookup. Exact equality with a representative establishes comparability.
	optional_ptr<OptimizationContext::PeerGroup> FindPeers(OptimizationContext &context, const CostContext &plan,
	                                                       FrontierCursor &cursor, bool is_seed) {
		if (!cursor.hash) {
			auto hash = MixContextHash(Hash(plan.input.output.batch_rows),
			                           Hash(idx_t(GetFinalizeSource(plan.input.operation))));
			hash = MixContextHash(hash, Hash(plan.properties.order.keys.size()));
			const auto hashes = StatisticsHashes(plan.statistics, plan.baseline_statistics);
			cursor.hash = MixContextHash(MixContextHash(hash, hashes.first), hashes.second);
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
			if (!VisitFrontier(is_seed)) {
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
		    lower.reclaimable_memory_bytes || lower.released_on_drain_bytes) {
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

	void CostAndRankPlan(OptimizationContext &context, shared_ptr<CostContext> plan, FrontierCursor &cursor,
	                     PricingMode mode = PricingMode::CANDIDATE) {
		const bool is_seed = mode != PricingMode::CANDIDATE;
		if (plan->state == CostContextState::COSTED) {
			UpdateFrontier(context, std::move(plan), cursor, is_seed);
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
			if (is_seed) {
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
			if (pruning && !is_seed) {
				pricing.child_total = child->cost.AddToChildCost(pricing.child_total);
			}
			pricing.can_prune &= !child->cost.reclaimable_memory_bytes && !child->cost.released_on_drain_bytes &&
			                     !child->cost.memory_check_deferred;
		}
		auto &input = plan->input;
		const auto &op = memo.GetPhysicalExpression(plan->physical_expression).op;
		const auto local_model = op->CostModel();
		CostEstimate cost;
		try {
			// Price cheaper inputs directly. Only the full bound can prove dominance.
			if (pruning && !is_seed && pricing.can_prune && !context.frontier.empty() && !op->Refinement() &&
			    (children.empty() || (context.best && pricing.child_total >= context.best->cost.child_cost))) {
				if (!pricing.lower) {
					if (!pricing.lower_started && !budget.TryConsumeWork(SearchWork::GENERATE)) {
						suspend();
						return;
					}
					pricing.lower_started = true;
					pricing.lower =
					    costs.GetLowerBound(input, context.key->environment.resources, children, local_model);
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
			cost = model.Estimate(input, context.key->environment.resources, children, local_model);
		} catch (const CostDeadline &) {
			suspend();
			return;
		}
		cursor.pricing.reset();
		PublishCost(context, plan, cost);
		if (!cost.feasible) {
			return;
		}
		if (is_seed && PreferPlan(plan, context.seed_plan)) {
			context.seed_plan = plan;
		}
		UpdateFrontier(context, std::move(plan), cursor, is_seed);
	}

	void UpdateFrontier(OptimizationContext &context, shared_ptr<CostContext> plan, FrontierCursor &cursor,
	                    bool is_seed) {
		// Seed comparisons are mandatory. Only optional comparisons can suspend.
		optional_ptr<FrontierCursor> progress;
		if (!is_seed) {
			progress = cursor;
		}
		if (!cursor.best_checked) {
			if (PreferPlan(plan, context.best, progress)) {
				context.best = plan;
			}
			if (!is_seed && budget.IsExhausted()) {
				return;
			}
			cursor.best_checked = true;
		}
		auto peers = FindPeers(context, *plan, cursor, is_seed);
		if (!peers) {
			if (!is_seed && budget.IsExhausted()) {
				return;
			}
			context.frontier.push_back(std::move(plan));
			context.frontier_index[*cursor.hash].push_back({std::prev(context.frontier.end())});
			return;
		}
		for (; cursor.compare < peers->size(); cursor.compare++) {
			// The representative was already charged during lookup, possibly before full pricing.
			if (cursor.compare && !cursor.comparison && !VisitFrontier(is_seed)) {
				return;
			}
			auto position = (*peers)[cursor.compare];
			auto &incumbent = *position;
			bool remove = CanDominate(plan->cost, incumbent->cost);
			// When both directions are feasible, a single tie-break decides which plan survives.
			if (CanDominate(incumbent->cost, plan->cost)) {
				// A surviving best already won this comparison before the peer lookup.
				if (incumbent == context.best || incumbent->cost.total < plan->cost.total ||
				    !PreferPlan(plan, incumbent, progress)) {
					return;
				}
			} else if (remove && plan->cost.total == incumbent->cost.total) {
				remove = !PreferPlan(incumbent, plan, progress);
				if (!is_seed && budget.IsExhausted()) {
					return;
				}
			}
			(remove ? cursor.removed : cursor.retained).push_back(position);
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
		optional_ptr<const CostContext> previous;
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

	void StartSeed(OptimizationContextId id, SeedProgress &progress, optional_ptr<const CostContext> previous) {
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
		if (previous &&
		    (previous->enforcer || previous->expression != memo.GetRepresentativeExpressionId(context.key->group) ||
		     !(previous->key->required == context.key->required) ||
		     !(previous->key->environment == context.key->environment))) {
			previous = nullptr;
		}
		auto candidates =
		    implementations.GetSeedCandidates(context.key->group, context.key->required, context.key->environment,
		                                      budget, previous ? previous->parameters.get() : nullptr);
		CheckStable();
		progress.frames.emplace_back(id, std::move(candidates));
		progress.frames.back().previous = previous;
	}

	OptimizationContextKey MakeChildContextKey(const SearchCandidate &candidate, GroupId group, idx_t index,
	                                           const OptimizationContextKey &parent,
	                                           const vector<shared_ptr<const CostContext>> &children) {
		auto request = candidate.RequestChild(statistics, index, parent, children);
		CheckStable();
		return MakeContextKey(group, std::move(request.required),
		                      request.environment ? *request.environment : parent.environment, parent.stage,
		                      ChildInputs(parent, request, candidate.enforcer));
	}

	void SeedRoot(OptimizationContextId id, optional_ptr<const CostContext> previous = nullptr) {
		SeedProgress progress;
		ContinueSeed(id, progress, true, previous);
	}

	// Keep the unfinished path with the requesting job. A different stage can abandon it safely.
	bool SeedChild(OptimizationContextId id, unique_ptr<SeedProgress> &suspended) {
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

	bool ContinueSeed(OptimizationContextId id, SeedProgress &progress, bool mandatory,
	                  optional_ptr<const CostContext> previous = nullptr) {
		auto &frames = progress.frames;
		if (frames.empty()) {
			StartSeed(id, progress, previous);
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
				const auto &seed = context.seed_plan;
				if (!candidate.optimization_request && seed && seed->expression == candidate.expression &&
				    !candidate.op->ConsiderSeedAfter(*seed)) {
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
					auto key = frame.pending_key
					               ? std::move(*frame.pending_key)
					               : MakeChildContextKey(candidate, group, index, *context.key, frame.children);
					frame.child = FindOrCreateContext(std::move(key), mandatory, context);
					if (!frame.child) {
						frame.pending_key = make_uniq<OptimizationContextKey>(std::move(key));
						return false;
					}
					frame.pending_key.reset();
					optional_ptr<const CostContext> prior_child;
					if (frame.previous && candidate.expression == frame.previous->expression &&
					    frame.children.size() == frame.previous->children.size()) {
						prior_child = frame.previous->children[index].get();
					}
					StartSeed(*frame.child, progress, prior_child);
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
				progress.pending = PrepareCostContext(context, frame.id, candidate, frame.children, true);
			}
			auto &plan = progress.pending;
			if (plan && candidate.op->Enforce(context.key->required, plan->properties,
			                                  context.key->environment.topology) == cbo::Enforcement::SATISFIED) {
				if (!mandatory && budget.DeadlineReached()) {
					return false;
				}
				const auto mode = mandatory ? PricingMode::MANDATORY_SEED : PricingMode::OPTIONAL_SEED;
				CostAndRankPlan(context, plan, progress.frontier, mode);
				if (plan->state != CostContextState::COSTED) {
					return false;
				}
				progress.frontier = {};
			}
			if (candidate.complete_for_template && !context.prepared_seed) {
				if (plan && plan == context.seed_plan) {
					candidate.prepared_seed_id = plan->id;
				}
				context.prepared_seed = make_uniq<SearchCandidate>(std::move(candidate));
			}
			plan.reset();
			frame.Advance();
		}
		return true;
	}

	bool NeedsIncumbentRecovery() const {
		const auto &best = contexts[root_context.index]->best;
		return invalidated_cost && (!best || best->cost.total > *invalidated_cost);
	}

	class ExpressionOptimizationJob final : public SearchJob {
	public:
		ExpressionOptimizationJob(State &search, OptimizationContextId context, SearchCandidate candidate,
		                          bool refined_input = false)
		    : search(search), context(context), candidate(std::move(candidate)), refined_input(refined_input) {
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
					refinement = candidate.op->Refinement();
					if (refinement && (refinement->slot >= order.size() || !refinement->start)) {
						throw InternalException("Invalid physical input refinement");
					}
					if (order.size() != search.memo.GetChildGroups(candidate.physical_expression).size()) {
						throw InternalException("CBO implementation child arity mismatch");
					}
					children.resize(order.size());
					initialized = true;
				}
				if (!candidate.pricing) {
					auto input = search.CostForContext(candidate.cost, *owner.key);
					CostEstimate lower;
					try {
						lower = search.costs.GetLowerBound(input, owner.key->environment.resources, {},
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
						                       : search.MakeChildContextKey(candidate, inputs[child_index], child_index,
						                                                    *owner.key, children);
						auto child = search.FindOrCreateContext(std::move(key), false, owner);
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
						if (!search.SeedChild(choice.context, seed_progress)) {
							return SearchJobResult::YIELD;
						}
						choice.seed_pending = false;
					}
					if (child.state != OptimizationContextState::OPTIMIZED) {
						// The other inputs are fixed. Keep the selected plan, never an iterator into a live frontier.
						// Early refinement can launch another input search. Reserve it for lost plans.
						const bool observe = depth + 1 == order.size() &&
						                     (!refinement || choice.observing || search.NeedsIncumbentRecovery());
						if (choice.observing && child.best && child.best != child.seed_plan) {
							if (!visited) {
								visited = make_uniq<unordered_set<idx_t>>();
							}
							if (visited->insert(child.best->id.index).second) {
								SelectChild(child.best);
								continue;
							}
						}
						auto task = search.EnsureContextTask(choice.context);
						if (!search.scheduler->AddDependency(GetTaskId(), task, observe)) {
							return SearchJobResult::YIELD;
						}
						choice.observing = observe;
						child_visit = false;
						return SearchJobResult::YIELD;
					}
					child_visit = false;
					if (!choice.position) {
						choice.position = child.frontier.cbegin();
					}
					if (*choice.position == child.frontier.cend()) {
						visited.reset();
						choices.pop_back();
						if (!depth) {
							return Complete();
						}
						depth--;
						children[order[depth]].reset();
						++*choices.back().position;
						continue;
					}
					SelectChild(**choice.position);
				}
			}
			if (phase == ExpressionOptimizationState::CHILDREN_OPTIMIZED) {
				// The seed already satisfied this request and entered the frontier with these exact children.
				const auto &seed = owner.seed_plan;
				if (candidate.complete_for_template && !refined_input && seed &&
				    (!candidate.pricing || candidate.op->ReusesSeed()) &&
				    seed->physical_expression == candidate.physical_expression &&
				    seed->optimization_request == candidate.optimization_request &&
				    seed->id == candidate.prepared_seed_id && seed->children == children) {
					priced = true;
					SetPhase(ExpressionOptimizationState::ENFORCED_PROPERTIES_CHECKED);
					return SearchJobResult::YIELD;
				}
				if (!pending) {
					auto prepared = search.PrepareCostContext(owner, context, candidate, children, false, costing);
					if (search.budget.IsExhausted()) {
						return SearchJobResult::YIELD;
					}
					pending = std::move(prepared);
				}
				if (!pending) {
					return NextCombination();
				}
				const auto enforcement =
				    candidate.op->Enforce(owner.key->required, pending->properties, owner.key->environment.topology);
				if (enforcement == cbo::Enforcement::PROHIBITED) {
					pending.reset();
					return NextCombination();
				}
				if (enforcement == cbo::Enforcement::REQUIRED) {
					if (enforcers.empty()) {
						auto batch = search.implementations.GetEnforcers(*pending, search.budget, preparation);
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
				// Propagate a live child improvement before rotating through completed frontiers.
				if (choices.empty() || choices.back().position) {
					return SearchJobResult::YIELD;
				}
				search.CheckStable();
			}
			if (phase == ExpressionOptimizationState::ENFORCED_PROPERTIES_CHECKED) {
				if (!priced) {
					search.CostAndRankPlan(owner, pending, frontier);
					if (search.budget.IsExhausted()) {
						return SearchJobResult::YIELD;
					}
					frontier = {};
					priced = true;
				}
				if (pending && pending == owner.best &&
				    !search.scheduler->NotifyProgress(owner.optimization_task, next_waiter)) {
					return SearchJobResult::YIELD;
				}
				// Reusing the seed price still requires deriving child requests from the selected plan.
				const auto &selection = pending ? *pending : *owner.seed_plan;
				if (!refined_input && refinement && selection.IsExecutable()) {
					if (!refined_request) {
						if (!refining) {
							refining = refinement->start(search.memo, search.statistics);
						}
						auto request = refining->Next(selection, search.budget);
						search.CheckStable();
						if (search.budget.IsExhausted()) {
							return SearchJobResult::YIELD;
						}
						if (request) {
							refined_request = make_uniq<RequiredProperties>(std::move(*request));
						}
					}
					refining.reset();
					if (refined_request && !ScheduleRefinement()) {
						return SearchJobResult::YIELD;
					}
				}
				priced = false;
				next_waiter = 0;
				pending.reset();
				if (phase == ExpressionOptimizationState::OPTIMIZING_REFINED_INPUT) {
					return SearchJobResult::YIELD;
				}
				SetPhase(ExpressionOptimizationState::SELF_OPTIMIZED);
				return SearchJobResult::YIELD;
			}
			if (phase == ExpressionOptimizationState::OPTIMIZING_REFINED_INPUT) {
				SetPhase(ExpressionOptimizationState::SELF_OPTIMIZED);
				return SearchJobResult::YIELD;
			}
			if (phase == ExpressionOptimizationState::SELF_OPTIMIZED) {
				return NextCombination();
			}
			return SearchJobResult::COMPLETED;
		}

	private:
		bool ScheduleRefinement() {
			while (next_request < refined_requests.size()) {
				if (!search.budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				auto duplicate = refined_requests[next_request++] == *refined_request;
				already_scheduled = already_scheduled || duplicate;
			}
			if (!already_scheduled) {
				if (!refined_task) {
					if (!search.budget.TryConsumeWork(SearchWork::GENERATE)) {
						return false;
					}
					auto refined = candidate;
					refined.refined_input = make_pair(refinement->slot, *refined_request);
					refined_task = search.scheduler->ScheduleJob(
					    {SearchTaskType::REFINE_INPUT, context.index, search.next_refinement++, search.scheduler_run},
					    make_uniq<ExpressionOptimizationJob>(search, context, std::move(refined), true));
				}
				if (!search.scheduler->AddDependency(GetTaskId(), *refined_task)) {
					return false;
				}
				refined_requests.push_back(std::move(*refined_request));
				refined_task.reset();
				SetPhase(ExpressionOptimizationState::OPTIMIZING_REFINED_INPUT);
			}
			refined_request.reset();
			next_request = 0;
			already_scheduled = false;
			return true;
		}

		struct Choice {
			OptimizationContextId context;
			optional<OptimizationContext::Frontier::const_iterator> position;
			bool seed_pending;
			bool observing = false;
			double lower = 0;
		};
		void SelectChild(const shared_ptr<const CostContext> &plan) {
			if (!plan || plan->context != choices[depth].context) {
				throw InternalException("CBO frontier child belongs to a different optimization context");
			}
			if (visited && choices[depth].position && visited->count(plan->id.index)) {
				++*choices[depth].position;
				return;
			}
			auto objective = search.contexts[context.index]->cost_objective;
			if (objective.IsValid() && order.size() > 1) {
				// Only add increasing slots. Regrouping floating-point costs could round above the full price.
				auto &choice = choices[depth];
				auto prefix = depth && order[depth - 1] < order[depth] ? choices[depth - 1].lower : 0.0;
				choice.lower = plan->cost.AddToChildCost(prefix);
				const auto &best = search.contexts[objective.index]->best;
				if (best && !best->cost.deferred_admission && choice.lower > best->cost.total) {
					if (choice.position) {
						++*choice.position;
					}
					child_visit = false;
					return;
				}
			}
			children[order[depth]] = plan;
			depth++;
			child_visit = false;
		}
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
			if (choices.back().position) {
				++*choices.back().position;
			}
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
		optional<cbo::InputRefinement> refinement;
		unique_ptr<cbo::InputRefinementTask> refining;
		bool refined_input;
		vector<RequiredProperties> refined_requests;
		unique_ptr<RequiredProperties> refined_request;
		optional<SearchTaskId> refined_task;
		idx_t next_request = 0;
		bool already_scheduled = false;
		bool initialized = false;
		bool priced = false;
		idx_t next_waiter = 0;
		unique_ptr<unordered_set<idx_t>> visited;
		FrontierCursor frontier;
		RequestCursor preparation;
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
				auto group = root ? search.root_group : search.contexts[context.index]->key->group;
				if (search.jobs.GetState(group) < MemoState::IMPLEMENTED) {
					auto task = search.jobs.ScheduleImplementation(*search.scheduler, group);
					if (!search.scheduler->AddDependency(GetTaskId(), task)) {
						return SearchJobResult::YIELD;
					}
					return SearchJobResult::YIELD;
				}
				if (root) {
					search.RebindRoot(RootPhase::IMPLEMENTED);
					context = search.root_context;
					auto &owner = *search.contexts[context.index];
					owner.optimization_task = GetTaskId();
					owner.task_run = search.scheduler_run;
					search.optimization_started = true;
				}
				search.CheckStable();
				auto &owner = *search.contexts[context.index];
				search.jobs.BeginOptimization(owner.key->group);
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
							// The expression job still optimizes children and prices every new selection.
							batch.candidates.push_back(std::move(*owner.prepared_seed));
							owner.prepared_seed.reset();
						} else {
							preparation.stage = owner.key->stage.index;
							batch = search.implementations.PrepareCandidate(
							    physical, owner.key->required, owner.key->environment, search.budget, preparation);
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
							    candidate.op->OptimizationRequests(owner.key->required, candidate.children.size());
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
					                   context.index, next_expression++, search.scheduler_run};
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
			while (auto id = search.memo.NextPhysicalGroupExpression(owner.key->group, next_member, search.budget)) {
				auto &physical = search.memo.GetPhysicalExpression(*id);
				if (!physical.enforcer && physical.implementation_version == owner.key->implementations) {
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
			search.jobs.CompleteOptimization(owner.key->group);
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
		RequestCursor preparation;
		vector<SearchCandidate> pending_candidates;
		vector<SearchCandidate> candidate_heap;
		idx_t next_expression = 0;
	};

	SearchTaskId EnsureContextTask(OptimizationContextId id, bool root = false) {
		auto &owner = *contexts[id.index];
		if (owner.task_run != scheduler_run) {
			owner.optimization_task = scheduler->ScheduleJob(
			    {SearchTaskType::OPTIMIZE, root ? DConstants::INVALID_INDEX : id.index, 0, scheduler_run},
			    make_uniq<GroupOptimizationJob>(*this, id, root));
			owner.task_run = scheduler_run;
		}
		return owner.optimization_task;
	}

	OptimizationContextId BindRoot(GroupId group, RequiredProperties required, const SearchEnvironment &environment,
	                               SearchStageId stage, OptimizationInputs inputs, bool defer_seed = false) {
		SynchronizeInputs(false);
		auto id = *FindOrCreateContext(
		    MakeContextKey(group, std::move(required), environment, stage, std::move(inputs)), true);
		if (!defer_seed) {
			SeedRoot(id);
		}
		return id;
	}

	SearchResult RunScheduler(const SearchStage &stage, bool resume) {
		suspended_revision.reset();
		if (resume || contexts[root_context.index]->state != OptimizationContextState::OPTIMIZED ||
		    jobs.GetState(root_group) < MemoState::IMPLEMENTED) {
			SearchBudget::WorkScope work(budget, stage.optional_work_limit,
			                             SearchBudget::WorkScope::LimitMode::STOP_SEARCH, stage.time_limit_ms);
			if (!resume) {
				scheduler = make_uniq<SearchScheduler>(budget, 100000, collect_trace ? &events : nullptr,
				                                       stage.id.index, profile);
				scheduler_run++;
				scheduler->ScheduleJob({SearchTaskType::MAIN, 0, 0, scheduler_run}, make_uniq<MainJob>(*this));
			}
			auto result = scheduler->ExecuteTasks();
			if (result == SchedulerResult::BUDGET_EXHAUSTED) {
				if (!optimization_started) {
					RebindRoot(!work.IsSearchStopped() || stage.id == final_stage ? RootPhase::FINAL_ATTEMPT
					                                                              : RootPhase::STOPPED);
				}
				if (work.IsSearchStopped()) {
					suspended_revision = memo.GetRevision();
				}
				auto best = contexts[root_context.index]->best;
				const auto outcome =
				    work.IsTimedOut()
				        ? (best ? SearchOutcome::STAGE_TIMEOUT_WITH_PLAN : SearchOutcome::STAGE_TIMEOUT_WITHOUT_PLAN)
				    : work.IsSearchStopped()
				        ? (best ? SearchOutcome::STAGE_LIMIT_WITH_PLAN : SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN)
				        : (best ? SearchOutcome::BUDGET_WITH_PLAN : SearchOutcome::BUDGET_WITHOUT_PLAN);
				return {outcome, std::move(best)};
			}
		}
		CheckStable();
		auto best = contexts[root_context.index]->best;
		return {best ? SearchOutcome::COMPLETED : SearchOutcome::NO_FEASIBLE_PLAN, std::move(best)};
	}
};

SearchEngine::SearchEngine(Memo &memo, NativeStatisticsProvider &statistics, SearchBudget &budget,
                           PhysicalCandidateProvider &implementations, bool enable_pruning, idx_t maximum_contexts,
                           optional_ptr<NativeRuleSearch> rules, bool collect_trace,
                           optional_ptr<SearchTaskProfile> profile, CostHistory history)
    : state(make_uniq<State>(memo, statistics, budget, implementations, enable_pruning, maximum_contexts, rules,
                             collect_trace, profile, history)) {
}

SearchEngine::~SearchEngine() = default;

shared_ptr<const CostContext> SearchEngine::CreateIncumbent(GroupId group, RequiredProperties required,
                                                            SearchEnvironment environment, SearchStageId stage,
                                                            OptimizationInputs inputs) {
	return state->Run([&] {
		auto id = state->BindRoot(group, std::move(required), environment, stage, std::move(inputs));
		return state->contexts[id.index]->best;
	});
}

SearchResult SearchEngine::Optimize(GroupId group, RequiredProperties required, SearchEnvironment environment,
                                    SearchStageId stage, OptimizationInputs inputs) {
	return OptimizeStages(group, std::move(required), {{stage}}, environment, std::move(inputs));
}

SearchResult SearchEngine::OptimizeStage(GroupId group, RequiredProperties required, SearchEnvironment environment,
                                         const SearchStage &stage, const vector<bool> &exploration_rules,
                                         OptimizationInputs inputs) {
	// The root implementation job has finished all logical and physical children before pricing begins.
	if (stage.resume_pricing && !state->stage_results.empty() && state->optimization_started &&
	    state->suspended_revision && *state->suspended_revision == state->memo.GetRevision()) {
		auto prior = state->stage_results.back().result.outcome;
		if (prior == SearchOutcome::STAGE_LIMIT_WITH_PLAN || prior == SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN) {
			state->CheckStable();
			return state->RunScheduler(stage, true);
		}
	}
	state->jobs.Prepare(stage.id.index, exploration_rules);
	// RebindRoot seeds the current Memo even on an early stop. Timed stages need their seed before the clock.
	const bool defer_seed = !stage.time_limit_ms && !state->stage_results.empty() &&
	                        state->stage_results.back().result.best && state->jobs.HasExplorationRules() &&
	                        state->jobs.GetState(group) < MemoState::IMPLEMENTED;
	auto id = state->BindRoot(group, std::move(required), environment, stage.id, std::move(inputs), defer_seed);
	// Resume only the same request on the same Memo revision.
	const bool resume = state->scheduler && state->suspended_revision &&
	                    *state->suspended_revision == state->memo.GetRevision() && state->root_context == id &&
	                    state->root_group == group;
	state->root_group = group;
	state->root_context = id;
	if (!resume) {
		state->optimization_started = false;
		if (state->stage_results.empty()) {
			state->invalidated_cost.reset();
		}
	}
	return state->RunScheduler(stage, resume);
}

SearchResult SearchEngine::OptimizeStages(GroupId group, RequiredProperties required,
                                          const vector<SearchStage> sequence, SearchEnvironment environment,
                                          OptimizationInputs inputs, StagePricing pricing) {
	return state->Run([&]() -> SearchResult {
		ValidateStages(sequence, state->budget, [&](const SearchStage &stage) {
			auto enabled = state->jobs.SelectExplorationRules(stage.exploration_rules);
			auto entry = state->frozen_stage_rules.try_emplace(stage.id.index, std::move(enabled));
			if (!entry.second && entry.first->second != enabled) {
				throw InvalidInputException("Cannot change a frozen CBO stage rule policy");
			}
		});
		state->stage_results.clear();
		state->completed_root.reset();
		state->final_stage = sequence.back().id;
		shared_ptr<const CostContext> best;
		bool limited = false;
		bool timed_out = false;
		for (const auto &stage : sequence) {
			const auto &exploration_rules = state->frozen_stage_rules.at(stage.id.index);
			const auto before = state->budget.GetConsumedWork();
			const bool last = stage.id == state->final_stage;
			auto result = OptimizeStage(group, last ? std::move(required) : required, environment, stage,
			                            exploration_rules, last ? std::move(inputs) : inputs);
			const auto used = state->budget.GetConsumedWork() - before;
			timed_out = timed_out || result.outcome == SearchOutcome::STAGE_TIMEOUT_WITH_PLAN ||
			            result.outcome == SearchOutcome::STAGE_TIMEOUT_WITHOUT_PLAN;
			limited = limited || result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN ||
			          result.outcome == SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN;
			state->budget.CheckInterrupt();
			auto statistics_version = state->statistics.GetVersion();
			auto implementation_version = state->implementations.GetVersion();
			auto current = [&](const shared_ptr<const CostContext> &plan) {
				return plan && plan->IsExecutable() && plan->key->statistics == statistics_version &&
				       plan->key->implementations == implementation_version;
			};
			if (best && !current(best)) {
				if (!state->invalidated_cost || best->cost.total < *state->invalidated_cost) {
					state->invalidated_cost = best->cost.total;
				}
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
			state->completed_root.reset();
			if (pricing == StagePricing::INVARIANT && result.outcome == SearchOutcome::COMPLETED && result.best) {
				state->completed_root = State::CompletedRoot {result.best->context, state->memo.GetRevision(),
				                                              state->memo.GetExpressionCount()};
			}
			// Pricing recovery can reuse the previous stage's jobs but never requests exploration.
			const auto &active_rules = stage.resume_pricing ? exploration_rules : state->jobs.GetExplorationRules();
			state->stage_results.push_back({stage.id, result, active_rules, used});
			if (result.outcome == SearchOutcome::BUDGET_WITH_PLAN ||
			    result.outcome == SearchOutcome::BUDGET_WITHOUT_PLAN) {
				return {best ? SearchOutcome::BUDGET_WITH_PLAN : SearchOutcome::BUDGET_WITHOUT_PLAN, std::move(best)};
			}
			if (stage.cost_threshold && best && best->cost.total <= *stage.cost_threshold) {
				return {SearchOutcome::COST_THRESHOLD_WITH_PLAN, std::move(best)};
			}
			if (stage.stop_on_completion && result.outcome == SearchOutcome::COMPLETED) {
				break;
			}
		}
		if (timed_out) {
			return {best ? SearchOutcome::STAGE_TIMEOUT_WITH_PLAN : SearchOutcome::STAGE_TIMEOUT_WITHOUT_PLAN,
			        std::move(best)};
		}
		const auto outcome =
		    limited ? (best ? SearchOutcome::STAGE_LIMIT_WITH_PLAN : SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN)
		            : (best ? SearchOutcome::COMPLETED : SearchOutcome::NO_FEASIBLE_PLAN);
		return {outcome, std::move(best)};
	});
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
