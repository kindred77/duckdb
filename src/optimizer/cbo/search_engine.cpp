#include "duckdb/optimizer/cbo/search_engine.hpp"
#include "duckdb/optimizer/cbo/memo_search.hpp"
#include "duckdb/optimizer/cbo/rule_registry.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/unordered_set.hpp"

#include <algorithm>
#include <cmath>

namespace duckdb {

bool CostContext::OwnsStatistics() const {
	return statistics && (statistics != group_statistics || baseline_statistics != group_statistics);
}

void CostContext::RefineStatistics(const PlanStatistics &pair, SearchBudget &budget) {
	budget.RecordMandatoryWork();
	if (state != CostContextState::COSTING || !group_statistics || !pair.current || !pair.baseline) {
		throw InternalException("CBO physical statistics require a complete costing pair");
	}
	for (auto &view : {pair.current, pair.baseline}) {
		if (!(view->version == key.statistics) || view->group != key.group ||
		    view->bindings != group_statistics->bindings || view->columns.size() != group_statistics->columns.size() ||
		    !std::isfinite(view->width_bytes) || view->width_bytes < 0) {
			throw InvalidInputException("CBO physical statistics change their request identity or layout");
		}
		for (idx_t i = 0; i < view->columns.size(); i++) {
			budget.RecordMandatoryWork();
			if (!view->columns[i].type.EqualsIncludingCollation(group_statistics->columns[i].type)) {
				throw InvalidInputException("CBO physical statistics change their output type");
			}
		}
	}
	auto current = *pair.current == *group_statistics ? group_statistics : pair.current;
	auto baseline = *pair.baseline == *group_statistics ? group_statistics : pair.baseline;
	statistics = std::move(current);
	baseline_statistics = std::move(baseline);
}

void CostContext::DeriveStatistics(const Memo &memo, NativeStatisticsProvider &provider, SearchBudget &budget) {
	budget.RecordMandatoryWork();
	if (!(key.statistics == provider.GetVersion())) {
		throw InvalidInputException("CBO plan statistics belong to a different query or Memo version");
	}
	if (statistics || baseline_statistics) {
		if (!statistics || !baseline_statistics) {
			throw InternalException("CBO cost context has a partial statistics pair");
		}
		return;
	}
	if (state != CostContextState::COSTING) {
		throw InternalException("CBO statistics require a costing context");
	}
	if (!memo.GetCorrelatedColumns(key.group).empty()) {
		throw NotImplementedException("Native correlated plan statistics require a dedicated outer-input service");
	}
	auto canonical = provider.GetGroupStatisticsSnapshot(key.group);
	vector<shared_ptr<const NativeStatisticsSnapshot>> current_children;
	vector<shared_ptr<const NativeStatisticsSnapshot>> baseline_children;
	bool needs_new = derive_plan_statistics;
	bool child_delta = false;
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
		child_delta = child_delta || (child->statistics != child->baseline_statistics &&
		                              !(*child->statistics == *child->baseline_statistics));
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
		baseline = provider.GetPlanStatisticsSnapshot(expression, key.group, baseline_children);
		current = child_delta ? provider.GetPlanStatisticsSnapshot(expression, key.group, current_children) : baseline;
		if (*current == *canonical) {
			current = canonical;
		}
		if (*baseline == *canonical) {
			baseline = canonical;
		}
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

static bool SameStatisticsSnapshot(const shared_ptr<const NativeStatisticsSnapshot> &left,
                                   const shared_ptr<const NativeStatisticsSnapshot> &right) {
	return left == right || (left && right && *left == *right);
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

bool OptimizationInputs::operator==(const OptimizationInputs &other) const {
	return relational == other.relational && outer_statistics == other.outer_statistics &&
	       cte_statistics == other.cte_statistics;
}

bool OptimizationContextKey::operator==(const OptimizationContextKey &other) const {
	return group == other.group && required == other.required && statistics == other.statistics &&
	       implementations == other.implementations && environment == other.environment && stage == other.stage &&
	       inputs == other.inputs;
}

namespace {
bool DominatesMemory(const CostEstimate &left, const CostEstimate &right) {
	if (left.peak_memory_bytes > right.peak_memory_bytes) {
		return false;
	}
	if ((left.reclaimable_memory_bytes || right.reclaimable_memory_bytes) &&
	    left.peak_memory_bytes != right.peak_memory_bytes) {
		// Different peaks can induce different pinned allocations in an ancestor.
		return false;
	}
	return left.peak_memory_bytes - left.reclaimable_memory_bytes <=
	       right.peak_memory_bytes - right.reclaimable_memory_bytes;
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
	struct Evaluation {
		struct Choice {
			OptimizationContextId context;
			idx_t position = 0;
		};
		SearchCandidate candidate;
		SearchTaskId task;
		bool initialized = false;
		bool complete = false;
		vector<Choice> choices;
		vector<shared_ptr<const CostContext>> children;
	};
	struct Context : public OptimizationContext {
		shared_ptr<const CostContext> seed_plan;
		vector<shared_ptr<const CostContext>> frontier;
		bool seeded = false;
		bool seed_active = false;
		bool initialized = false;
		bool batch_complete = true;
		idx_t current = 0;
		idx_t task_run = DConstants::INVALID_INDEX;
		SearchTaskId task;
		vector<unique_ptr<Evaluation>> evaluations;
	};

	State(Memo &memo, NativeStatisticsProvider &statistics, SearchBudget &budget,
	      PhysicalCandidateProvider &implementations, bool pruning, idx_t maximum, optional_ptr<NativeRuleSearch> rules)
	    : memo(memo), statistics(statistics), budget(budget), implementations(implementations), pruning(pruning),
	      maximum(maximum), requests(memo),
	      owned_jobs(rules ? nullptr : make_uniq<MemoSearch>(memo, budget, nullptr, &implementations)),
	      jobs(rules ? rules->GetMemoSearch() : *owned_jobs) {
		jobs.SetImplementations(implementations);
		if (!maximum || maximum > 100000) {
			throw InvalidInputException("CBO context limit must be between 1 and 100000");
		}
	}
	Memo &memo;
	NativeStatisticsProvider &statistics;
	SearchBudget &budget;
	PhysicalCandidateProvider &implementations;
	NativeCostModel costs;
	bool pruning;
	idx_t maximum;
	bool running = false;
	bool failed = false;
	optional<StatisticsVersion> statistics_version;
	idx_t implementation_version = 0;
	idx_t run = 0;
	idx_t cost_context_count = 0;
	idx_t pruned = 0;
	idx_t frontier_comparisons = 0;
	vector<unique_ptr<Context>> contexts;
	MemoRequestRegistry requests;
	unique_ptr<MemoSearch> owned_jobs;
	MemoSearch &jobs;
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
			contexts.clear();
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
			contexts.clear();
			statistics_version = version;
			implementation_version = provider_version;
		}
		auto &request = *root_request;
		root_context = *GetContext(
		    MakeKey(request.group, request.required, request.environment, request.stage, request.inputs), true);
		Seed(root_context, true);
		if (contexts[root_context.index]->state != OptimizationContextState::OPTIMIZED) {
			contexts[root_context.index]->state = OptimizationContextState::OPTIMIZING;
		}
	}

	class MainJob final : public SearchJob {
	public:
		explicit MainJob(State &search) : search(search) {
		}
		SearchJobResult Execute() override {
			if (!implementation_scheduled) {
				auto task = search.jobs.ScheduleImplementation(*search.scheduler, search.root_request->group);
				if (!search.scheduler->AddDependency(GetTaskId(), task)) {
					return SearchJobResult::YIELD;
				}
				implementation_scheduled = true;
				return SearchJobResult::YIELD;
			}
			if (!optimization_scheduled) {
				search.RefreshRoot();
				search.optimization_started = true;
				auto task = search.EnsureContextTask(search.root_context);
				if (!search.scheduler->AddDependency(GetTaskId(), task)) {
					return SearchJobResult::YIELD;
				}
				optimization_scheduled = true;
				return SearchJobResult::YIELD;
			}
			search.CheckStable();
			return SearchJobResult::COMPLETED;
		}

	private:
		State &search;
		bool implementation_scheduled = false;
		bool optimization_scheduled = false;
	};

	void ValidateStatisticsSnapshot(const shared_ptr<const NativeStatisticsSnapshot> &snapshot) {
		budget.RecordMandatoryWork();
		if (!snapshot || !(snapshot->version == *statistics_version)) {
			throw InvalidInputException("CBO statistics snapshot belongs to a different query or Memo version");
		}
		auto canonical = memo.ResolveGroup(snapshot->group);
		const auto &bindings = memo.GetOriginalOutputBindings(snapshot->group);
		const auto &types = memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(canonical)).GetOperator().types;
		auto mapping = memo.GetGroupSlotMapping(snapshot->group, canonical, [&]() { budget.RecordMandatoryWork(); });
		if (snapshot->bindings != bindings || snapshot->columns.size() != bindings.size() ||
		    !std::isfinite(snapshot->width_bytes) || snapshot->width_bytes < 0 ||
		    (snapshot->rows.IsValid() && snapshot->rows.GetIndex() != snapshot->estimated_rows)) {
			throw InvalidInputException("CBO statistics snapshot has an invalid output layout or estimate");
		}
		for (idx_t i = 0; i < mapping.size(); i++) {
			budget.RecordMandatoryWork();
			auto &column = snapshot->columns[i];
			if (!column.type.EqualsIncludingCollation(types[mapping[i]]) ||
			    (column.statistics && !column.statistics->GetType().EqualsIncludingCollation(column.type))) {
				throw InvalidInputException("CBO statistics snapshot changes its native column type");
			}
		}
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

	void ValidateStatisticsInputs(GroupId group, const RequiredProperties &required, OptimizationInputs &inputs) {
		if (inputs.outer_statistics.size() > memo.GetMaximumNodes() ||
		    inputs.cte_statistics.size() > memo.GetMaximumNodes()) {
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
						matched = matched || (input.selected->bindings[i] == column.binding &&
						                      input.selected->columns[i].type.EqualsIncludingCollation(column.type));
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
		auto mapping = memo.GetGroupSlotMapping(group, canonical, [&]() { budget.RecordMandatoryWork(); });
		auto remap = [&](idx_t slot) {
			if (slot >= mapping.size()) {
				throw InvalidInputException("CBO request refers to an invalid output slot");
			}
			return mapping[slot];
		};
		for (auto &column : required.columns) {
			column.slot = remap(column.slot);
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
		const auto &types = memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(canonical)).GetOperator().types;
		for (auto &column : inputs.relational.statistics_columns) {
			budget.RecordMandatoryWork();
			column.slot = remap(column.slot);
			if (!column.type.EqualsIncludingCollation(types[column.slot])) {
				throw InvalidInputException("CBO relational statistics request changes a column type");
			}
		}
		auto &columns = inputs.relational.statistics_columns;
		std::sort(columns.begin(), columns.end(),
		          [](const PropertyColumn &left, const PropertyColumn &right) { return left.slot < right.slot; });
		columns.erase(std::unique(columns.begin(), columns.end()), columns.end());
		ValidateStatisticsInputs(canonical, required, inputs);
		return {canonical, std::move(required), *statistics_version, implementation_version, environment,
		        stage,     std::move(inputs)};
	}

	optional<OptimizationContextId> GetContext(OptimizationContextKey key, bool mandatory) {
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
		auto context = make_uniq<Context>();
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

	void ValidateCandidate(const Context &context, const SearchCandidate &candidate) {
		budget.RecordMandatoryWork();
		if (!candidate.implementation.IsValid() || !candidate.physical_operator.IsValid() ||
		    !candidate.expression.IsValid() || (!candidate.derive && !candidate.finalize) ||
		    (!candidate.children.empty() && !candidate.child_request) ||
		    memo.ResolveGroup(memo.GetExpressionGroup(candidate.expression)) != context.key.group) {
			throw InternalException("Invalid CBO implementation descriptor");
		}
		if (!candidate.finalize && candidate.children.size() != candidate.cost.inputs.size()) {
			throw InternalException("CBO implementation child arity mismatch");
		}
	}

	bool RegisterPhysicalExpression(Context &context, SearchCandidate &candidate, bool mandatory) {
		if (!candidate.executable) {
			return true;
		}
		ValidateCandidate(context, candidate);
		PhysicalExpressionDescriptor physical;
		physical.origin = candidate.expression;
		physical.implementation = candidate.physical_operator;
		physical.implementation_version = context.key.implementations;
		physical.enforcer = candidate.enforcer;
		if (candidate.enforcer) {
			physical.order = context.key.required.order;
		}
		auto inserted = memo.InsertPhysicalExpression(std::move(physical), candidate.children, [&]() {
			if (mandatory) {
				budget.RecordMandatoryWork();
				return true;
			}
			return budget.TryConsumeWork(SearchWork::INSERT);
		});
		if (!inserted) {
			return false;
		}
		candidate.physical_expression = inserted->expression;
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

	bool PreferPlan(const shared_ptr<const CostContext> &left, const shared_ptr<const CostContext> &right,
	                bool mandatory) {
		if (right && left->cost.memory_check_deferred != right->cost.memory_check_deferred) {
			return !left->cost.memory_check_deferred;
		}
		if (!right || left->cost.total != right->cost.total) {
			return !right || left->cost.total < right->cost.total;
		}
		vector<pair<shared_ptr<const CostContext>, shared_ptr<const CostContext>>> pending {{left, right}};
		unordered_map<idx_t, unordered_set<idx_t>> visited;
		idx_t compared = 0;
		while (!pending.empty()) {
			if (mandatory) {
				budget.RecordMandatoryWork();
			} else if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			auto plans = std::move(pending.back());
			pending.pop_back();
			if (plans.first == plans.second || !visited[plans.first->id.index].insert(plans.second->id.index).second) {
				continue;
			}
			if (++compared > 100000) {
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

	bool Dominates(const shared_ptr<const CostContext> &left, const shared_ptr<const CostContext> &right,
	               bool mandatory) {
		if (!(left->properties == right->properties) || left->cost.total > right->cost.total ||
		    (left->cost.memory_check_deferred && !right->cost.memory_check_deferred) ||
		    !DominatesMemory(left->cost, right->cost) ||
		    (left->cost.memory_is_estimate && !right->cost.memory_is_estimate)) {
			return false;
		}
		return left->cost.total < right->cost.total || !PreferPlan(right, left, mandatory);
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

	shared_ptr<CostContext> BeginCosting(Context &context, OptimizationContextId id, const SearchCandidate &candidate,
	                                     const vector<shared_ptr<const CostContext>> &children) {
		if (cost_context_count >= 100000) {
			throw InvalidInputException("CBO cost context limit exceeded");
		}
		auto cost = make_shared_ptr<CostContext>();
		cost->id = CostContextId(cost_context_count++);
		cost->context = id;
		cost->key = context.key;
		cost->implementation = candidate.implementation;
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

	void PublishCost(Context &context, const shared_ptr<CostContext> &record, CostEstimate cost, bool pruned = false) {
		record->cost = std::move(cost);
		record->pruned = pruned;
		record->state = CostContextState::COSTED;
		context.cost_contexts.push_back(record);
	}

	void Submit(Context &context, OptimizationContextId id, const SearchCandidate &candidate,
	            const vector<shared_ptr<const CostContext>> &children, bool initial = false) {
		auto plan = BeginCosting(context, id, candidate, children);
		plan->DeriveStatistics(memo, statistics, budget);
		FinalizedCandidate finalized;
		if (candidate.finalize) {
			auto result = candidate.finalize(*plan, budget, initial);
			CheckStable();
			if (!result) {
				return;
			}
			finalized = std::move(*result);
			if (!finalized.implementation.IsValid()) {
				throw InternalException("Invalid finalized implementation identity");
			}
		} else {
			finalized.implementation = candidate.implementation;
			finalized.properties = candidate.derive(context.key.required, ChildPropertyReferences(children));
			finalized.cost = candidate.cost;
			CheckStable();
		}
		if (finalized.statistics) {
			plan->RefineStatistics(*finalized.statistics, budget);
		}
		plan->implementation = finalized.implementation;
		plan->properties = std::move(finalized.properties);
		auto &properties = plan->properties;
		properties.Validate(context.key.environment.topology);
		auto &types =
		    memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(context.key.group)).GetOperator().types;
		for (auto &column : properties.columns) {
			if (column.slot >= types.size() || !column.type.EqualsIncludingCollation(types[column.slot])) {
				throw InternalException("CBO implementation derived an invalid output schema");
			}
		}
		if (!properties.Satisfies(context.key.required, context.key.environment.topology)) {
			return;
		}
		vector<CostEstimate> child_costs;
		for (auto &child : children) {
			child_costs.push_back(child->cost);
		}
		plan->input = CostForContext(std::move(finalized.cost), context.key);
		auto &input = plan->input;
		if (pruning && !initial) {
			auto lower = costs.GetLowerBound(input, context.key.environment.resources);
			auto reclaimable_children =
			    std::any_of(child_costs.begin(), child_costs.end(), [](const CostEstimate &child) {
				    return child.reclaimable_memory_bytes > 0 || child.memory_check_deferred;
			    });
			for (auto &incumbent : context.frontier) {
				if (!VisitFrontier(false)) {
					return;
				}
				if (!reclaimable_children && !incumbent->cost.reclaimable_memory_bytes &&
				    !incumbent->cost.memory_check_deferred && !lower.memory_check_deferred &&
				    !lower.reclaimable_memory_bytes && incumbent->properties == properties &&
				    incumbent->cost.total < lower.total &&
				    incumbent->cost.peak_memory_bytes <= lower.peak_memory_bytes &&
				    (!incumbent->cost.memory_is_estimate || lower.memory_is_estimate)) {
					PublishCost(context, plan, lower, true);
					pruned++;
					return;
				}
			}
		}
		auto cost = costs.Estimate(input, context.key.environment.resources, child_costs);
		PublishCost(context, plan, cost);
		if (!cost.feasible) {
			return;
		}
		if (initial && PreferPlan(plan, context.seed_plan, true)) {
			context.seed_plan = plan;
		}
		if (PreferPlan(plan, context.best, initial)) {
			context.best = plan;
		}
		if (!initial && budget.IsExhausted()) {
			return;
		}
		for (auto &incumbent : context.frontier) {
			if (!VisitFrontier(initial)) {
				return;
			}
			if (Dominates(incumbent, plan, initial) || (!initial && budget.IsExhausted())) {
				return;
			}
		}
		vector<shared_ptr<const CostContext>> retained;
		for (auto &other : context.frontier) {
			if (!VisitFrontier(initial)) {
				return;
			}
			auto dominated = Dominates(plan, other, initial);
			if (!initial && budget.IsExhausted()) {
				return;
			}
			if (!dominated) {
				retained.push_back(other);
			}
		}
		retained.push_back(std::move(plan));
		context.frontier = std::move(retained);
	}

	void Seed(OptimizationContextId id, bool mandatory, idx_t depth = 0) {
		CheckStable();
		budget.RecordMandatoryWork();
		if (depth >= 1000) {
			throw InvalidInputException("CBO incumbent dependency depth exceeded");
		}
		auto &context = *contexts[id.index];
		if (context.seeded) {
			return;
		}
		if (context.seed_active) {
			throw InternalException("CBO incumbent has cyclic child contexts");
		}
		context.seed_active = true;
		auto candidates =
		    implementations.GetSeedCandidates(context.key.group, context.key.required, context.key.environment, budget);
		CheckStable();
		for (auto &candidate : candidates) {
			budget.RecordMandatoryWork();
			if (!candidate.executable) {
				continue;
			}
			ValidateCandidate(context, candidate);
			if (!RegisterPhysicalExpression(context, candidate, true)) {
				break;
			}
			const auto &physical_children = memo.GetChildGroups(candidate.physical_expression);
			vector<shared_ptr<const CostContext>> children;
			bool feasible = true;
			for (idx_t i = 0; i < physical_children.size(); i++) {
				auto request = candidate.child_request(i, context.key, children);
				CheckStable();
				auto child =
				    GetContext(MakeKey(physical_children[i], std::move(request.required),
				                       request.environment ? *request.environment : context.key.environment,
				                       context.key.stage, ChildInputs(context.key, request, candidate.enforcer)),
				               mandatory);
				if (!child) {
					feasible = false;
					break;
				}
				Seed(*child, mandatory, depth + 1);
				auto &child_context = *contexts[child->index];
				auto child_plan = child_context.seed_plan ? child_context.seed_plan : child_context.best;
				if (!child_plan) {
					feasible = false;
					break;
				}
				children.push_back(std::move(child_plan));
			}
			if (feasible) {
				Submit(context, id, candidate, children, true);
			}
		}

		context.seed_active = false;
		context.seeded = !budget.IsExhausted() || mandatory;
	}

	SearchTaskId EnsureContextTask(OptimizationContextId id) {
		auto &context = *contexts[id.index];
		if (context.task_run == run) {
			return context.task;
		}
		context.task_run = run;
		context.state = OptimizationContextState::OPTIMIZING;
		context.task = scheduler->ScheduleTask({SearchTaskType::OPTIMIZE, id.index, 0, run},
		                                       [this, id]() { return StepContext(id); });
		return context.task;
	}

	bool StepEvaluation(OptimizationContextId id, idx_t ordinal) {
		CheckStable();
		auto &context = *contexts[id.index];
		auto &evaluation = *context.evaluations[ordinal];
		auto &candidate = evaluation.candidate;
		if (!evaluation.initialized) {
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			evaluation.initialized = true;
			if (!candidate.executable) {
				evaluation.complete = true;
				return true;
			}
			ValidateCandidate(context, candidate);
			if (!candidate.finalize) {
				auto input = CostForContext(candidate.cost, context.key);
				auto lower = costs.GetLowerBound(input, context.key.environment.resources);
				if (!lower.feasible) {
					auto record = BeginCosting(context, id, candidate, {});
					record->input = std::move(input);
					PublishCost(context, record, lower, true);
					pruned++;
					evaluation.complete = true;
					return true;
				}
			}
		}
		const auto &physical_children = memo.GetChildGroups(candidate.physical_expression);
		while (true) {
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			auto depth = evaluation.children.size();
			if (depth == physical_children.size()) {
				Submit(context, id, candidate, evaluation.children);
				if (!depth) {
					evaluation.complete = true;
					return true;
				}
				evaluation.children.pop_back();
				evaluation.choices.back().position++;
				continue;
			}
			if (evaluation.choices.size() == depth) {
				auto request = candidate.child_request(depth, context.key, evaluation.children);
				CheckStable();
				auto child =
				    GetContext(MakeKey(physical_children[depth], std::move(request.required),
				                       request.environment ? *request.environment : context.key.environment,
				                       context.key.stage, ChildInputs(context.key, request, candidate.enforcer)),
				               false);
				if (!child) {
					return false;
				}
				evaluation.choices.push_back({*child, 0});
				Seed(*child, false);
				if (budget.IsExhausted()) {
					return false;
				}
			}
			auto &choice = evaluation.choices[depth];
			auto child_id = choice.context;
			auto &child = *contexts[child_id.index];
			if (child.state != OptimizationContextState::OPTIMIZED) {
				auto task = EnsureContextTask(child_id);
				if (!scheduler->AddDependency(evaluation.task, task)) {
					return false;
				}
				return false;
			}
			if (choice.position >= child.frontier.size()) {
				evaluation.choices.pop_back();
				if (!depth) {
					evaluation.complete = true;
					return true;
				}
				evaluation.children.pop_back();
				evaluation.choices.back().position++;
				continue;
			}
			evaluation.children.push_back(child.frontier[choice.position]);
		}
	}

	bool StepContext(OptimizationContextId id) {
		CheckStable();
		auto &context = *contexts[id.index];
		if (context.state == OptimizationContextState::OPTIMIZED) {
			return true;
		}
		if (!context.initialized) {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
				return false;
			}
			SearchCandidateBatch batch;
			for (auto physical : memo.GetGroupExpressions(context.key.group)) {
				if (memo.IsLogicalExpression(physical)) {
					continue;
				}
				auto &descriptor = memo.GetPhysicalExpression(physical);
				if (descriptor.enforcer || descriptor.implementation_version != context.key.implementations) {
					continue;
				}
				auto prepared =
				    implementations.PrepareCandidate(physical, context.key.required, context.key.environment, budget);
				for (auto &candidate : prepared.candidates) {
					if (candidate.physical_expression != physical || candidate.expression != descriptor.origin ||
					    candidate.physical_operator != descriptor.implementation ||
					    candidate.children != memo.GetChildGroups(physical)) {
						throw InternalException("Prepared CBO candidate differs from its implementation template");
					}
					batch.candidates.push_back(std::move(candidate));
				}
				if (!prepared.complete) {
					batch.complete = false;
					break;
				}
			}
			if (batch.complete) {
				auto enforcers = implementations.GetEnforcers(context.key.group, context.key.required,
				                                              context.key.environment, budget);
				for (auto &candidate : enforcers.candidates) {
					if (!candidate.enforcer) {
						throw InternalException("CBO enforcer factory returned a regular implementation");
					}
					batch.candidates.push_back(std::move(candidate));
				}
				batch.complete = enforcers.complete;
			}
			CheckStable();
			if (batch.candidates.size() > 100000) {
				throw InvalidInputException("CBO implementation candidate limit exceeded");
			}
			std::sort(batch.candidates.begin(), batch.candidates.end(),
			          [](const SearchCandidate &left, const SearchCandidate &right) {
				          if (left.implementation != right.implementation) {
					          return left.implementation.index < right.implementation.index;
				          }
				          return left.expression != right.expression
				                     ? left.expression.index < right.expression.index
				                     : left.optimization_request < right.optimization_request;
			          });
			for (auto &candidate : batch.candidates) {
				budget.RecordMandatoryWork();
				if (!context.evaluations.empty()) {
					auto &last = context.evaluations.back()->candidate;
					if (last.implementation == candidate.implementation && last.expression == candidate.expression &&
					    last.optimization_request == candidate.optimization_request) {
						throw InternalException("Duplicate CBO implementation candidate");
					}
				}
				if (candidate.enforcer && !RegisterPhysicalExpression(context, candidate, false)) {
					return false;
				}
				auto evaluation = make_uniq<Evaluation>();
				evaluation->candidate = std::move(candidate);
				context.evaluations.push_back(std::move(evaluation));
			}
			context.initialized = true;
			context.batch_complete = batch.complete;
		}
		while (context.current < context.evaluations.size()) {
			auto ordinal = context.current;
			auto &evaluation = *context.evaluations[ordinal];
			if (evaluation.complete) {
				context.current++;
				continue;
			}
			if (!evaluation.task.IsValid()) {
				auto type = evaluation.candidate.enforcer ? SearchTaskType::ENFORCE : SearchTaskType::OPTIMIZE;
				evaluation.task = scheduler->ScheduleTask(
				    {type, id.index, ordinal + 1, run}, [this, id, ordinal]() { return StepEvaluation(id, ordinal); });
			}
			if (!scheduler->AddDependency(context.task, evaluation.task)) {
				return false;
			}
			return false;
		}
		if (!context.batch_complete) {
			if (budget.IsExhausted()) {
				return false;
			}
			throw InternalException("Incomplete CBO candidate enumeration without exhausted budget");
		}
		context.state = OptimizationContextState::OPTIMIZED;
		return true;
	}

	OptimizationContextId Begin(GroupId group, RequiredProperties required, const SearchEnvironment &environment,
	                            SearchStageId stage, OptimizationInputs inputs) {
		if (failed || running) {
			throw InternalException("Cannot reuse a failed CBO search or reenter a running search");
		}
		running = true;
		Synchronize();
		auto id = *GetContext(MakeKey(group, std::move(required), environment, stage, std::move(inputs)), true);
		Seed(id, true);
		return id;
	}
};

SearchEngine::SearchEngine(Memo &memo, NativeStatisticsProvider &statistics, SearchBudget &budget,
                           PhysicalCandidateProvider &implementations, bool enable_pruning, idx_t maximum_contexts,
                           optional_ptr<NativeRuleSearch> rules)
    : state(make_uniq<State>(memo, statistics, budget, implementations, enable_pruning, maximum_contexts, rules)) {
}

SearchEngine::~SearchEngine() = default;

shared_ptr<const CostContext> SearchEngine::CreateIncumbent(GroupId group, RequiredProperties required,
                                                            SearchEnvironment environment, SearchStageId stage,
                                                            OptimizationInputs inputs) {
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
	try {
		state->jobs.Prepare(stage.index);
		auto id = state->Begin(group, required, environment, stage, inputs);
		state->root_request = State::RootRequest {group, std::move(required), environment, stage, std::move(inputs)};
		state->root_context = id;
		state->optimization_started = false;
		if (state->contexts[id.index]->state != OptimizationContextState::OPTIMIZED ||
		    state->jobs.GetState(group) != MemoState::IMPLEMENTED) {
			state->contexts[id.index]->state = OptimizationContextState::OPTIMIZING;
			state->scheduler = make_uniq<SearchScheduler>(state->budget);
			state->run++;
			state->scheduler->ScheduleJob({SearchTaskType::MAIN, 0, 0, state->run}, make_uniq<State::MainJob>(*state));
			auto result = state->scheduler->ExecuteTasks();
			if (result == SchedulerResult::BUDGET_EXHAUSTED) {
				if (!state->optimization_started) {
					state->RefreshRoot();
				}
				auto best = state->contexts[state->root_context.index]->best;
				state->running = false;
				return {best ? SearchOutcome::BUDGET_WITH_PLAN : SearchOutcome::BUDGET_WITHOUT_PLAN, std::move(best)};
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

const OptimizationContext &SearchEngine::GetOptimizationContext(OptimizationContextId id) const {
	if (!id.IsValid() || id.index >= state->contexts.size()) {
		throw InternalException("Optimization context ID does not belong to this search");
	}
	return *state->contexts[id.index];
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
