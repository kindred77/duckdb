#include "duckdb/optimizer/cbo/rule_registry.hpp"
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
	if (rule.dependency == NativeRuleDependency::BINDING_EXPRESSIONS && !rule.pattern.IsFullySpecified()) {
		throw InvalidInputException("Binding-only rules require a fully specified pattern");
	}
	auto id = RuleId(rules.size());
	rules.push_back(std::move(rule));
	return id;
}

void NativeRuleRegistry::Freeze() {
	frozen = true;
}

NativeRuleSearch::NativeRuleSearch(Optimizer &optimizer_p, Memo &memo_p, SearchBudget &budget_p,
                                   NativeRuleRegistry &registry_p, optional<NativeRulePolicy> policy_p)
    : optimizer(optimizer_p), memo(memo_p), budget(budget_p), registry(registry_p), policy(std::move(policy_p)),
      scheduler(budget), sink(memo, budget), exploration(memo) {
	registry.Freeze();
}

bool NativeRuleSearch::IsRuleEnabled(const NativeRuleDefinition &rule) const {
	if (policy) {
		return rule.category == NativeRuleClass::EXPLORE && policy->enabled &&
		       (!rule.option || !policy->disabled.count(*rule.option));
	}
	return rule.category == NativeRuleClass::EXPLORE && Settings::Get<EnableOptimizerSetting>(optimizer.context) &&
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

bool NativeRuleSearch::ApplyRule(GroupExpressionId expression, RuleId rule_id) {
	auto group = memo.ResolveGroup(memo.GetExpressionGroup(expression));
	auto &rule = registry.rules[rule_id.index];
	if (!IsRuleEnabled(rule)) {
		return true;
	}
	NativeRuleContext context {optimizer, memo, budget};
	if (policy) {
		context.policy = *policy;
	}
	vector<NativeCandidateEmitter::Candidate> staged;
	vector<vector<idx_t>> completed_bindings;
	const bool once = rule.dependency == NativeRuleDependency::BINDING_EXPRESSIONS ||
	                  rule.dependency == NativeRuleDependency::BINDING_REGION ||
	                  rule.dependency == NativeRuleDependency::BINDING_LAYOUTS;
	auto result =
	    NativeRuleAdapter::EnumerateBindings(memo, expression, rule.pattern, budget, [&](const MemoBinding &binding) {
		    vector<idx_t> binding_key {rule_id.index};
		    if (once) {
			    if (!BuildBindingKey(binding, binding_key)) {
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
			    rule.generate(binding, context, emit);
			    trigger.candidates = emit.candidates.size();
			    if (once && trigger.candidates && !budget.IsExhausted()) {
				    completed_bindings.push_back(std::move(binding_key));
			    }
			    for (auto &candidate : emit.candidates) {
				    staged.push_back(std::move(candidate));
			    }
		    }
		    trigger.completed = !budget.IsExhausted();
		    return trigger.completed;
	    });
	if (result != MemoMatchResult::COMPLETED) {
		return false;
	}
	for (auto &candidate : staged) {
		if (candidate.plan) {
			if (!sink.InsertPlanCandidate(rule_id, candidate.source, group, std::move(*candidate.plan),
			                              std::move(candidate.output_mapping))) {
				return false;
			}
		} else if (!sink.InsertCandidate(rule_id, candidate.source, group, std::move(candidate.snapshot),
		                                 std::move(candidate.children), std::move(candidate.output_mapping))) {
			return false;
		}
	}
	for (auto &key : completed_bindings) {
		generated_bindings.insert(std::move(key));
	}
	return true;
}

class NativeRuleSearch::TransformationJob final : public SearchJob {
public:
	TransformationJob(NativeRuleSearch &search, GroupExpressionId expression, RuleId rule)
	    : search(search), expression(expression), rule(rule) {
	}
	SearchJobResult Execute() override {
		return search.ApplyRule(expression, rule) ? SearchJobResult::COMPLETED : SearchJobResult::YIELD;
	}

private:
	NativeRuleSearch &search;
	GroupExpressionId expression;
	RuleId rule;
};

class NativeRuleSearch::ExpressionExplorationJob final : public SearchJob {
public:
	ExpressionExplorationJob(NativeRuleSearch &search, GroupExpressionId expression)
	    : search(search), expression(expression) {
	}

	SearchJobResult Execute() override {
		auto &memo = search.memo;
		auto &states = search.exploration;
		if (states.GetState(expression) == ExplorationState::EXPLORED) {
			return SearchJobResult::COMPLETED;
		}
		if (version != memo.GetVersion()) {
			version = memo.GetVersion();
			state = State::INITIALIZED;
			children_scheduled = false;
			transformations_scheduled = false;
		}
		if (state == State::INITIALIZED) {
			if (!children_scheduled) {
				states.SetState(expression, ExplorationState::EXPLORING);
				for (auto child : memo.GetChildGroups(expression)) {
					if (!search.budget.TryConsumeWork(SearchWork::CONTEXT) ||
					    !search.scheduler.AddDependency(GetTaskId(), search.ScheduleGroup(child))) {
						return SearchJobResult::YIELD;
					}
				}
				children_scheduled = true;
				return SearchJobResult::YIELD;
			}
			state = State::CHILDREN_EXPLORED;
		}
		if (state == State::CHILDREN_EXPLORED) {
			if (!transformations_scheduled) {
				for (idx_t r = 0; r < search.enabled_rules.size(); r++) {
					if (!search.enabled_rules[r]) {
						continue;
					}
					if (!search.budget.TryConsumeWork(SearchWork::CONTEXT)) {
						return SearchJobResult::YIELD;
					}
					auto task = search.scheduler.ScheduleJob(
					    {SearchTaskType::TRANSFORM, expression.index, r, search.CurrentRevision()},
					    make_uniq<TransformationJob>(search, expression, RuleId(r)));
					if (!search.scheduler.AddDependency(GetTaskId(), task)) {
						return SearchJobResult::YIELD;
					}
				}
				transformations_scheduled = true;
				return SearchJobResult::YIELD;
			}
			state = State::SELF_EXPLORED;
		}
		states.SetState(expression, ExplorationState::EXPLORED);
		return SearchJobResult::COMPLETED;
	}

private:
	enum class State : uint8_t { INITIALIZED, CHILDREN_EXPLORED, SELF_EXPLORED };
	NativeRuleSearch &search;
	GroupExpressionId expression;
	idx_t version = DConstants::INVALID_INDEX;
	State state = State::INITIALIZED;
	bool children_scheduled = false;
	bool transformations_scheduled = false;
};

class NativeRuleSearch::GroupExplorationJob final : public SearchJob {
public:
	GroupExplorationJob(NativeRuleSearch &search, GroupId group) : search(search), group(group) {
	}

	SearchJobResult Execute() override {
		auto &memo = search.memo;
		group = memo.ResolveGroup(group);
		if (search.exploration.GetState(group) == ExplorationState::EXPLORED) {
			return SearchJobResult::COMPLETED;
		}
		if (version != memo.GetVersion()) {
			version = memo.GetVersion();
			state = State::INITIALIZED;
		}
		if (state == State::INITIALIZED) {
			search.exploration.SetState(group, ExplorationState::EXPLORING);
			for (auto expression : memo.GetLogicalGroupExpressions(group)) {
				if (!search.budget.TryConsumeWork(SearchWork::CONTEXT) ||
				    !search.scheduler.AddDependency(GetTaskId(), search.ScheduleExpression(expression))) {
					return SearchJobResult::YIELD;
				}
			}
			state = State::EXPLORING_CHILDREN;
			return SearchJobResult::YIELD;
		}
		search.exploration.SetState(group, ExplorationState::EXPLORED);
		return SearchJobResult::COMPLETED;
	}

private:
	enum class State : uint8_t { INITIALIZED, EXPLORING_CHILDREN };
	NativeRuleSearch &search;
	GroupId group;
	idx_t version = DConstants::INVALID_INDEX;
	State state = State::INITIALIZED;
};

class NativeRuleSearch::ExplorationJob final : public SearchJob {
public:
	explicit ExplorationJob(NativeRuleSearch &search) : search(search) {
	}

	SearchJobResult Execute() override {
		auto &memo = search.memo;
		if (version == memo.GetVersion()) {
			return SearchJobResult::COMPLETED;
		}
		version = memo.GetVersion();
		for (idx_t g = 0; g < memo.GetGroupCount(); g++) {
			auto group = GroupId(g);
			if (memo.ResolveGroup(group) != group) {
				continue;
			}
			if (!search.budget.TryConsumeWork(SearchWork::CONTEXT) ||
			    !search.scheduler.AddDependency(GetTaskId(), search.ScheduleGroup(group))) {
				return SearchJobResult::YIELD;
			}
		}
		return SearchJobResult::YIELD;
	}

private:
	NativeRuleSearch &search;
	idx_t version = DConstants::INVALID_INDEX;
};

idx_t NativeRuleSearch::CurrentRevision() {
	auto version = memo.GetVersion();
	auto entry = revisions.find(version);
	if (entry != revisions.end()) {
		return entry->second;
	}
	if (next_revision == DConstants::INVALID_INDEX) {
		throw InvalidInputException("Native exploration revision exhausted");
	}
	auto revision = next_revision++;
	revisions.emplace(version, revision);
	return revision;
}

SearchTaskId NativeRuleSearch::ScheduleGroup(GroupId group) {
	group = memo.ResolveGroup(group);
	return scheduler.ScheduleJob({SearchTaskType::EXPLORE_GROUP, group.index, 0, CurrentRevision()},
	                             make_uniq<GroupExplorationJob>(*this, group));
}

SearchTaskId NativeRuleSearch::ScheduleExpression(GroupExpressionId expression) {
	return scheduler.ScheduleJob({SearchTaskType::EXPLORE_EXPRESSION, expression.index, 0, CurrentRevision()},
	                             make_uniq<ExpressionExplorationJob>(*this, expression));
}

SchedulerResult NativeRuleSearch::Explore(optional<GroupId> root) {
	if (failed) {
		throw InternalException("Cannot resume failed native rule search");
	}
	if (running) {
		throw InternalException("Cannot resume running native rule search");
	}
	budget.CheckInterrupt();
	running = true;
	try {
		if (root) {
			root = memo.ResolveGroup(*root);
		}
		vector<bool> enabled;
		for (auto &rule : registry.rules) {
			enabled.push_back(IsRuleEnabled(rule));
		}
		if (enabled_rules != enabled) {
			exploration.Clear();
			revisions.clear();
			enabled_rules = std::move(enabled);
		}
		if (std::none_of(enabled_rules.begin(), enabled_rules.end(), [](bool enabled) { return enabled; })) {
			running = false;
			return SchedulerResult::COMPLETED;
		}
		if (root && exploration.GetState(*root) == ExplorationState::EXPLORED) {
			running = false;
			return SchedulerResult::COMPLETED;
		}
		if (root) {
			ScheduleGroup(*root);
		} else {
			scheduler.ScheduleJob({SearchTaskType::EXPLORE, 0, 0, CurrentRevision()}, make_uniq<ExplorationJob>(*this));
		}
		auto result = scheduler.ExecuteTasks();
		running = false;
		return result;
	} catch (...) {
		exploration.Clear();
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
