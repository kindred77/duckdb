#include "duckdb/optimizer/cbo/rule_registry.hpp"
#include "duckdb/optimizer/cbo/memo_search.hpp"
#include "duckdb/optimizer/cbo/statistics_provider.hpp"
#include "duckdb/optimizer/cbo/native_filter_properties.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/common/types/hash.hpp"

namespace duckdb {

bool NativeRuleContext::OptimizerDisabled(OptimizerType type) const {
	if (policy) {
		return !policy->enabled || policy->disabled.count(type);
	}
	return optimizer.OptimizerDisabled(type);
}

NativeCandidateEmitter::NativeCandidateEmitter(SearchBudget &budget_p, GroupExpressionId source_p)
    : budget(budget_p), source(source_p) {
}

bool NativeCandidateEmitter::EmitCandidate(unique_ptr<NativeOperatorSnapshot> snapshot, vector<GroupId> children,
                                           vector<idx_t> output_mapping) {
	if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
		return false;
	}
	if (!snapshot || !source.IsValid()) {
		throw InternalException("Native rule candidate requires an operator and source expression");
	}
	candidates.push_back({source, std::move(snapshot), std::move(children), std::move(output_mapping), nullopt});
	return true;
}

bool NativeCandidateEmitter::EmitPlanCandidate(NativeCandidatePlan plan, vector<idx_t> output_mapping) {
	plan.GetRootSnapshot();
	if (!source.IsValid()) {
		throw InternalException("Native plan candidate requires a source expression");
	}
	for (idx_t i = 0; i < plan.GetExpressionCount(); i++) {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			return false;
		}
	}
	candidates.push_back({source, nullptr, {}, std::move(output_mapping), std::move(plan)});
	return true;
}

RuleId NativeRuleRegistry::RegisterRule(NativeRuleDefinition rule) {
	if (frozen) {
		throw InternalException("Native rule registry is frozen");
	}
	if (rule.name.empty()) {
		throw InvalidInputException("Native rule requires a name");
	}
	for (auto &existing : rules) {
		if (existing.name == rule.name) {
			throw InvalidInputException("Native rule %s already registered", rule.name);
		}
	}
	if (!rule.legal || !rule.generate) {
		throw InvalidInputException("Native rule requires legality and generation callbacks");
	}
	if (rule.remaining_work_divisor && *rule.remaining_work_divisor < 2) {
		throw InvalidInputException("Native rule work share requires a divisor of at least two");
	}
	if (rule.dependency == NativeRuleDependency::BINDING_EXPRESSIONS && !rule.pattern.IsFullySpecified()) {
		throw InvalidInputException("Binding-only rules require a fully specified pattern");
	}
	auto id = RuleId(rules.size());
	rules.push_back(std::move(rule));
	return id;
}

idx_t NativeRuleRegistry::GetRuleCount() const {
	return rules.size();
}

void NativeRuleRegistry::Freeze() {
	frozen = true;
}

NativeRuleSearch::NativeRuleSearch(Optimizer &optimizer_p, Memo &memo_p, SearchBudget &budget_p,
                                   NativeRuleRegistry &registry_p, optional<NativeRulePolicy> policy_p)
    : optimizer(optimizer_p), memo(memo_p), budget(budget_p), registry(registry_p), policy(std::move(policy_p)),
      scheduler(budget), sink(memo, budget), jobs(make_uniq<MemoSearch>(memo, budget, this)) {
	registry.Freeze();
}

bool NativeRuleSearch::IsRuleEnabled(const NativeRuleDefinition &rule) const {
	if (policy) {
		return policy->enabled && (!rule.option || !policy->disabled.count(*rule.option));
	}
	return Settings::Get<EnableOptimizerSetting>(optimizer.context) &&
	       (!rule.option || !optimizer.OptimizerDisabled(*rule.option));
}

idx_t NativeRuleSearch::BindingKeyHash::operator()(const vector<idx_t> &key) const {
	hash_t hash = 0;
	for (auto value : key) {
		hash = CombineHash(hash, value);
	}
	return hash;
}

bool NativeRuleSearch::BuildBindingKey(const MemoBinding &binding, vector<idx_t> &key) {
	vector<reference<const MemoBinding>> pending {binding};
	while (!pending.empty()) {
		if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
			return false;
		}
		auto &current = pending.back().get();
		pending.pop_back();
		key.push_back(current.group.index);
		key.push_back(current.expression.index);
		key.push_back(current.children.size());
		for (idx_t i = current.children.size(); i > 0; i--) {
			pending.push_back(current.children[i - 1]);
		}
	}
	return true;
}

bool NativeRuleSearch::BuildStatisticsKey(const MemoBinding &binding, vector<idx_t> &key) {
	vector<reference<const MemoBinding>> bindings {binding};
	vector<GroupId> pending;
	while (!bindings.empty()) {
		if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
			return false;
		}
		auto &node = bindings.back().get();
		bindings.pop_back();
		pending.push_back(node.group);
		for (auto &child : node.children) {
			bindings.push_back(child);
		}
	}
	unordered_set<idx_t> visited;
	unique_ptr<NativeStatisticsProvider> statistics;
	while (!pending.empty()) {
		if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
			return false;
		}
		auto input = pending.back();
		pending.pop_back();
		auto group = memo.ResolveGroup(input);
		key.push_back(input.index);
		key.push_back(group.index);
		if (!visited.insert(group.index).second) {
			key.push_back(DConstants::INVALID_INDEX);
			continue;
		}
		auto expression = memo.GetRepresentativeExpressionId(group);
		key.push_back(expression.index);
		auto slots = memo.GetOutputSlotMapping(input);
		key.push_back(slots.size());
		for (auto slot : slots) {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
				return false;
			}
			key.push_back(slot);
		}
		auto &children = memo.GetChildGroups(expression);
		key.push_back(children.size());
		for (auto child : children) {
			pending.push_back(child);
		}
		const bool consumer =
		    memo.GetOperatorSnapshot(expression).GetOperator().type == LogicalOperatorType::LOGICAL_CTE_REF;
		key.push_back(consumer);
		if (consumer) {
			if (!statistics) {
				statistics = make_uniq<NativeStatisticsProvider>(optimizer.context, memo, budget);
			}
			pending.push_back(statistics->GetCTEProducerGroup(expression));
		}
	}
	return true;
}

bool NativeRuleSearch::BuildFilterPropertiesKey(const MemoBinding &binding, vector<idx_t> &key) {
	vector<reference<const MemoBinding>> pending {binding};
	while (!pending.empty()) {
		if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
			return false;
		}
		auto &current = pending.back().get();
		pending.pop_back();
		if (!current.expression.IsValid()) {
			if (!filter_properties->AppendDependencyKey(current.group, key)) {
				return false;
			}
		}
		for (auto &child : current.children) {
			pending.push_back(child);
		}
	}
	return true;
}

bool NativeRuleSearch::RuleMatchesRoot(GroupExpressionId expression, RuleId rule) const {
	return registry.rules[rule.index].pattern.CanMatchRoot(memo.GetOperatorSnapshot(expression).GetOperator().type,
	                                                       memo.GetChildGroups(expression).size());
}

NativeRuleResult NativeRuleSearch::ApplyRule(GroupExpressionId expression, RuleId rule_id) {
	if (applying) {
		throw InternalException("Cannot reenter native rule application");
	}
	struct ApplicationGuard {
		explicit ApplicationGuard(bool &active) : active(active) {
			active = true;
		}
		~ApplicationGuard() {
			active = false;
		}
		bool &active;
	} guard(applying);
	auto group = memo.ResolveGroup(memo.GetExpressionGroup(expression));
	auto &rule = registry.rules[rule_id.index];
	if (!IsRuleEnabled(rule)) {
		return NativeRuleResult::COMPLETED;
	}
	NativeRuleContext context {optimizer, memo, budget};
	if (rule.dependency == NativeRuleDependency::BINDING_FILTER_PROPERTIES) {
		if (!filter_properties) {
			filter_properties = make_uniq<NativeFilterProperties>(optimizer, memo, budget);
		}
		context.filter_properties = *filter_properties;
	}
	if (policy) {
		context.policy = *policy;
	}
	budget.CheckInterrupt();
	if (!RuleMatchesRoot(expression, rule_id) || (rule.promise && !rule.promise(expression, context))) {
		budget.CheckInterrupt();
		return NativeRuleResult::COMPLETED;
	}
	if (budget.IsExhausted()) {
		return NativeRuleResult::BUDGET_EXHAUSTED;
	}
	auto binding_limit = rule.binding_limit;
	if (policy && policy->binding_limit && (!binding_limit || *policy->binding_limit < *binding_limit)) {
		binding_limit = *policy->binding_limit;
	}
	if (binding_limit && !*binding_limit) {
		return NativeRuleResult::BINDING_LIMIT;
	}
	vector<NativeCandidateEmitter::Candidate> staged;
	vector<vector<idx_t>> completed_bindings;
	const bool once = rule.dependency == NativeRuleDependency::BINDING_EXPRESSIONS ||
	                  rule.dependency == NativeRuleDependency::BINDING_REGION ||
	                  rule.dependency == NativeRuleDependency::BINDING_LAYOUTS ||
	                  rule.dependency == NativeRuleDependency::BINDING_STATISTICS ||
	                  rule.dependency == NativeRuleDependency::BINDING_FILTER_PROPERTIES;
	auto work_limit = rule.work_limit;
	auto bound_work = [&](idx_t limit) {
		if (!work_limit || limit < *work_limit) {
			work_limit = limit;
		}
	};
	if (policy && policy->work_limit) {
		bound_work(*policy->work_limit);
	}
	if (rule.remaining_work_divisor) {
		bound_work(budget.GetRemainingWork() / *rule.remaining_work_divisor);
	}
	NativeRuleResult stop = NativeRuleResult::COMPLETED;
	{
		SearchBudget::WorkScope work(budget, work_limit);
		auto apply_binding = [&](const MemoBinding &binding) {
			vector<idx_t> binding_key {rule_id.index};
			if (once) {
				if (!BuildBindingKey(binding, binding_key)) {
					return false;
				}
				if (rule.dependency == NativeRuleDependency::BINDING_STATISTICS &&
				    !BuildStatisticsKey(binding, binding_key)) {
					return false;
				}
				if (rule.dependency == NativeRuleDependency::BINDING_FILTER_PROPERTIES &&
				    !BuildFilterPropertiesKey(binding, binding_key)) {
					return false;
				}
				if (generated_bindings.find(binding_key) != generated_bindings.end()) {
					return true;
				}
			}
			auto trigger_index = triggers.size();
			triggers.push_back({rule_id, group, binding.expression, memo.GetVersion()});
			auto &trigger = triggers[trigger_index];
			trigger.legal = rule.legal(binding, context);
			if (trigger.legal) {
				if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				NativeCandidateEmitter emit(budget, binding.expression);
				auto stage = [&]() {
					trigger.candidates = emit.candidates.size();
					for (auto &candidate : emit.candidates) {
						staged.push_back(std::move(candidate));
					}
				};
				try {
					rule.generate(binding, context, emit);
				} catch (const SearchBudget::WorkLimitReached &limit) {
					if (work.OwnsLimit(limit)) {
						stage();
					}
					throw;
				}
				stage();
			}
			trigger.completed = !budget.IsExhausted();
			if (once && trigger.completed) {
				completed_bindings.push_back(std::move(binding_key));
			}
			return trigger.completed;
		};
		idx_t bindings = 0;
		bool limited = false;
		try {
			auto result = NativeRuleAdapter::EnumerateBindings(
			    memo, expression, rule.pattern, budget, [&](const MemoBinding &binding) {
				    bindings++;
				    if (!apply_binding(binding)) {
					    return false;
				    }
				    limited = binding_limit && bindings >= *binding_limit;
				    return !limited;
			    });
			if (result == MemoMatchResult::BUDGET_EXHAUSTED) {
				return NativeRuleResult::BUDGET_EXHAUSTED;
			}
			if (result == MemoMatchResult::STOPPED && !limited) {
				throw InternalException("Native rule stopped without a limit or exhausted budget");
			}
			if (limited) {
				stop = NativeRuleResult::BINDING_LIMIT;
			}
		} catch (const SearchBudget::WorkLimitReached &limit) {
			if (!work.OwnsLimit(limit)) {
				throw;
			}
			stop = NativeRuleResult::WORK_LIMIT;
		}
	}
	for (auto &candidate : staged) {
		if (candidate.plan) {
			if (!sink.InsertPlanCandidate(rule_id, candidate.source, group, std::move(*candidate.plan),
			                              std::move(candidate.output_mapping))) {
				return NativeRuleResult::BUDGET_EXHAUSTED;
			}
		} else if (!sink.InsertCandidate(rule_id, candidate.source, group, std::move(candidate.snapshot),
		                                 std::move(candidate.children), std::move(candidate.output_mapping))) {
			return NativeRuleResult::BUDGET_EXHAUSTED;
		}
	}
	for (auto &key : completed_bindings) {
		generated_bindings.insert(std::move(key));
	}
	return stop;
}

NativeRuleSearch::~NativeRuleSearch() = default;

vector<bool> NativeRuleSearch::GetEnabledExplorationRules() const {
	vector<bool> enabled;
	for (auto &rule : registry.rules) {
		enabled.push_back(IsRuleEnabled(rule));
	}
	return enabled;
}

void NativeRuleSearch::ValidateSession(const Memo &session_memo, const SearchBudget &session_budget) const {
	if (&memo != &session_memo || &budget != &session_budget) {
		throw InvalidInputException("Native rule search belongs to another CBO session");
	}
	if (failed || running || applying) {
		throw InternalException("Native rule search session is unavailable");
	}
}

MemoSearch &NativeRuleSearch::GetMemoSearch() {
	return *jobs;
}

SchedulerResult NativeRuleSearch::Explore(optional<GroupId> root) {
	if (failed) {
		throw InternalException("Cannot resume failed native rule search");
	}
	if (running || applying) {
		throw InternalException("Cannot resume running native rule search");
	}
	budget.CheckInterrupt();
	running = true;
	try {
		jobs->Prepare();
		if (root) {
			root = memo.ResolveGroup(*root);
		}
		if (!jobs->HasExplorationRules() || (root && jobs->GetState(*root) >= MemoState::EXPLORED)) {
			running = false;
			return SchedulerResult::COMPLETED;
		}
		if (root) {
			jobs->ScheduleExploration(scheduler, *root);
		} else {
			jobs->ScheduleAllExploration(scheduler);
		}
		auto result = scheduler.ExecuteTasks();
		running = false;
		return result;
	} catch (...) {
		jobs->Clear();
		failed = true;
		running = false;
		throw;
	}
}

const vector<NativeCandidateRecord> &NativeRuleSearch::GetCandidateRecords() const {
	return sink.GetCandidateRecords();
}

const vector<NativeRuleTrigger> &NativeRuleSearch::GetRuleTriggers() const {
	return triggers;
}

} // namespace duckdb
