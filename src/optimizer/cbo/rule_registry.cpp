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
      scheduler(budget), sink(memo, budget) {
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

SchedulerResult NativeRuleSearch::Explore() {
	if (failed) {
		throw InternalException("Cannot resume failed native rule search");
	}
	if (running) {
		throw InternalException("Cannot resume running native rule search");
	}
	budget.CheckInterrupt();
	running = true;
	try {
		for (;;) {
			auto version = memo.GetVersion();
			vector<bool> enabled;
			for (auto &rule : registry.rules) {
				enabled.push_back(IsRuleEnabled(rule));
			}
			if (explored_version == version && explored_rules == enabled) {
				running = false;
				return SchedulerResult::COMPLETED;
			}
			auto revision = next_revision++;
			for (idx_t r = 0; r < registry.rules.size(); r++) {
				if (!enabled[r]) {
					continue;
				}
				for (idx_t g = 0; g < memo.GetGroupCount(); g++) {
					if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
						running = false;
						return SchedulerResult::BUDGET_EXHAUSTED;
					}
					auto group = GroupId(g);
					if (memo.ResolveGroup(group) != group) {
						continue;
					}
					for (auto expression : memo.GetLogicalGroupExpressions(group)) {
						if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
							running = false;
							return SchedulerResult::BUDGET_EXHAUSTED;
						}
						scheduler.ScheduleJob({SearchTaskType::EXPLORE, expression.index, r, revision},
						                      make_uniq<TransformationJob>(*this, expression, RuleId(r)));
					}
				}
			}
			auto result = scheduler.ExecuteTasks();
			if (result != SchedulerResult::COMPLETED) {
				running = false;
				return result;
			}
			explored_version = version;
			explored_rules = std::move(enabled);
		}
	} catch (...) {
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
