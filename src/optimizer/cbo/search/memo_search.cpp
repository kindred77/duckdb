#include "duckdb/optimizer/cbo/search/memo_search.hpp"
#include "duckdb/optimizer/cbo/search/physical_insertion.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "duckdb/optimizer/cbo/engine/search_engine.hpp"
#include "duckdb/optimizer/cbo/operators/physical_operator.hpp"
#include "duckdb/common/map.hpp"
#include "duckdb/common/unordered_set.hpp"

#include <algorithm>

namespace duckdb {

struct MemoSearch::State {
	using Version = pair<idx_t, idx_t>;
	struct MatchingRules {
		// The first matched entries pass the shape check. The unread suffix starts at next_rule.
		optional<vector<RuleId>> candidates;
		idx_t matched = 0;
		idx_t next_rule = 0;
	};
	State(Memo &memo, SearchBudget &budget, optional_ptr<NativeRuleSearch> rules,
	      optional_ptr<PhysicalCandidateProvider> implementations)
	    : memo(memo), budget(budget), rules(rules), implementations(implementations), lifecycle(memo, budget) {
	}
	Memo &memo;
	SearchBudget &budget;
	optional_ptr<NativeRuleSearch> rules;
	optional_ptr<PhysicalCandidateProvider> implementations;
	MemoSearchRegistry lifecycle;
	cbo::TransformSet stage_rules;
	vector<bool> enabled;
	bool has_exploration_rules = false;
	map<pair<LogicalOperatorType, idx_t>, MatchingRules> matching_rules;
	//! Only identities whose immutable root attributes narrow their shape's rule list.
	unordered_map<idx_t, vector<RuleId>> eligible_rules;
	unordered_set<idx_t> drained_initial_expressions;
	unordered_set<idx_t> global_expressions;
	unordered_map<idx_t, set<idx_t>> statistics_rules;
	map<Version, idx_t> revisions;
	idx_t next_revision = 0;
	idx_t exploration_scope = 0;
	optional<idx_t> stage;
	optional<idx_t> provider_version;
	Version observed_memo_version {DConstants::INVALID_INDEX, DConstants::INVALID_INDEX};

	bool CanReuseExploration() const {
		return !budget.HasThrowingWorkLimit() && has_exploration_rules;
	}

	void ValidateScope() {
		if (rules) {
			rules->ValidateExplorationScope();
		}
	}

	void RecordDependencies(idx_t identity, RuleId rule) {
		if (rules->HasGlobalExplorationDependency(rule)) {
			global_expressions.insert(identity);
		} else if (rules->HasStatisticsExplorationDependency(rule) && !global_expressions.count(identity)) {
			statistics_rules[identity].insert(rule.index);
		}
	}

	Version CurrentVersion() const {
		return {memo.GetVersion(), memo.GetRevision()};
	}

	idx_t Revision() {
		auto entry = revisions.find(CurrentVersion());
		if (entry != revisions.end()) {
			return entry->second;
		}
		if (next_revision == DConstants::INVALID_INDEX) {
			throw InvalidInputException("Memo search revision exhausted");
		}
		auto revision = next_revision++;
		revisions.emplace(CurrentVersion(), revision);
		return revision;
	}

	idx_t RulePosition(RuleId rule) const {
		return idx_t(*rules->registry.GetExplorationRule(rule).id);
	}
	struct RuleVisit {
		idx_t next = 0;
		bool initialized = false;
		optional<RuleId> pending;
	};

	template <class CALLBACK>
	bool VisitMatchingRules(GroupExpressionId expression, CALLBACK &&visit, RuleVisit &cursor) {
		const bool cacheable = CanReuseExploration();
		if (!cursor.initialized && cacheable && !budget.TryConsumeWork(SearchWork::CONTEXT)) {
			return false;
		}
		cursor.initialized = true;
		// Resume the visitor before charging for another root match.
		if (cursor.pending) {
			if (budget.DeadlineReached() || !visit(*cursor.pending)) {
				return false;
			}
			cursor.next = RulePosition(*cursor.pending) + 1;
			cursor.pending = nullopt;
		}
		auto visit_eligible = [&](RuleId rule) {
			if (!visit(rule)) {
				cursor.pending = rule;
				return false;
			}
			cursor.next = RulePosition(rule) + 1;
			return true;
		};
		const auto identity = memo.GetLogicalExpressionIdentity(expression);
		auto earlier = [this](RuleId rule, idx_t index) {
			return RulePosition(rule) < index;
		};
		if (cacheable) {
			auto entry = eligible_rules.find(identity);
			if (entry != eligible_rules.end()) {
				const auto &eligible = entry->second;
				auto first = std::lower_bound(eligible.begin(), eligible.end(), cursor.next, earlier);
				for (auto rule = first; rule != eligible.end(); ++rule) {
					if (!budget.TryConsumeWork(SearchWork::CONTEXT) || !visit_eligible(*rule)) {
						return false;
					}
				}
				return true;
			}
		}
		if (!rules) {
			return true;
		}
		auto key =
		    make_pair(memo.GetOperatorSnapshot(expression).GetOperator().type, memo.GetChildGroups(expression).size());
		const auto first_rule = cursor.next;
		MatchingRules uncached;

		auto &matching = cacheable ? matching_rules[key] : uncached;
		if (!matching.candidates) {
			matching.candidates = rules->registry.ExplorationCandidates(key.first, stage_rules);
		}
		auto &candidates = *matching.candidates;
		optional<vector<RuleId>> narrowed;
		auto apply = [&](RuleId rule, idx_t prefix) {
			if (rules->RootEligible(expression, rule)) {
				if (cacheable) {
					RecordDependencies(identity, rule);
				}
				if (narrowed) {
					narrowed->push_back(rule);
				}
				return visit_eligible(rule);
			}
			// Only publish a complete pass. A resumed suffix cannot certify its prefix.
			if (cacheable && !first_rule && !narrowed) {
				narrowed.emplace(candidates.begin(), candidates.begin() + prefix);
			}
			cursor.next = RulePosition(rule) + 1;
			return true;
		};
		auto end = candidates.begin() + matching.matched;
		auto first = std::lower_bound(candidates.begin(), end, first_rule, earlier);
		for (auto rule = first; rule != end; ++rule) {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT) || !apply(*rule, rule - candidates.begin())) {
				return false;
			}
		}
		while (matching.next_rule < candidates.size()) {
			auto rule = candidates[matching.next_rule];
			if (RulePosition(rule) < first_rule && !cacheable) {
				matching.next_rule++;
				continue;
			}
			if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
				return false;
			}
			const auto applies = rules->RuleMatchesShape(key.first, key.second, rule);
			const auto prefix = matching.matched;
			if (applies && cacheable) {
				candidates[matching.matched++] = rule;
			}
			// Keep root matching progress even if the expression's visitor stops.
			matching.next_rule++;
			if (applies && RulePosition(rule) >= first_rule && !apply(rule, prefix)) {
				return false;
			}
		}
		if (narrowed) {
			eligible_rules.emplace(identity, std::move(*narrowed));
		}
		return true;
	}

	// A visit and its dependency can land in different stages. Reset both on revision changes.
	struct InputCursor {
		idx_t next = 0;
		bool charged = false;

		bool Enter(SearchBudget &budget) {
			if (charged) {
				return !budget.DeadlineReached();
			}
			charged = budget.TryConsumeWork(SearchWork::CONTEXT);
			return charged;
		}
		void Advance() {
			next++;
			charged = false;
		}
	};

	// A dependency can stop after reading its member. Keep that member until the edge is linked.
	struct MemberCursor {
		idx_t position = 0;
		optional<GroupExpressionId> pending;

		optional<GroupExpressionId> Read(State &search, GroupId group) {
			if (!pending) {
				pending = search.memo.NextLogicalGroupExpression(group, position, search.budget, SearchWork::CONTEXT);
			} else if (search.budget.DeadlineReached()) {
				return nullopt;
			}
			return pending;
		}
	};

	struct CompletionProof {
		Version version {DConstants::INVALID_INDEX, DConstants::INVALID_INDEX};
		map<idx_t, GroupPropertyVersion> dependencies;
		InputCursor input;
		optional_idx next_dependency;
		idx_t next_statistics_rule = 0;
		NativeRuleSearch::ExplorationDependencyProgress statistics_progress;
		optional_idx application_revision;

		void Prepare(Version current, optional_idx publication = {}) {
			if (version != current || (application_revision.IsValid() && application_revision != publication)) {
				*this = CompletionProof();
				version = current;
			}
		}
	};

	template <class INPUT>
	optional<bool> CollectLocalProofs(const vector<INPUT> &inputs, CompletionProof &proof) {
		for (; proof.input.next < inputs.size(); proof.input.Advance()) {
			if (!proof.input.Enter(budget)) {
				return nullopt;
			}
			auto input = inputs[proof.input.next];
			if (lifecycle.HasGlobalExplorationDependency(input)) {
				return false;
			}
			if (!lifecycle.AppendExplorationDependencies(input, proof.dependencies, proof.next_dependency)) {
				return nullopt;
			}
		}
		return true;
	}

	bool CompleteExpression(GroupExpressionId expression, CompletionProof &proof) {
		proof.Prepare(CurrentVersion(), rules ? optional_idx(rules->application_revision) : optional_idx());
		auto identity = memo.GetLogicalExpressionIdentity(expression);
		bool global = !CanReuseExploration() || global_expressions.count(identity);
		if (!global) {
			auto local = CollectLocalProofs(memo.GetChildGroups(expression), proof);
			if (!local) {
				return false;
			}
			global = !*local;
		}
		auto statistics = statistics_rules.find(identity);
		if (!global && statistics != statistics_rules.end()) {
			proof.application_revision = rules->application_revision;
			const auto &rule_ids = statistics->second;
			for (auto rule = rule_ids.lower_bound(proof.next_statistics_rule); rule != rule_ids.end(); ++rule) {
				auto complete = rules->AppendExplorationDependencies(expression, RuleId(*rule), proof.dependencies,
				                                                     proof.statistics_progress);
				if (!complete) {
					return false;
				}
				if (!*complete) {
					global = true;
					break;
				}
				proof.next_statistics_rule = *rule + 1;
			}
		}
		if (global) {
			proof.dependencies.clear();
		}
		auto current = lifecycle.GetState(expression);
		if (current < MemoState::EXPLORED) {
			if (current == MemoState::UNEXPLORED) {
				lifecycle.SetState(expression, MemoState::EXPLORING);
			}
			lifecycle.CompleteExploration(expression, global, std::move(proof.dependencies));
		}
		drained_initial_expressions.insert(identity);
		return true;
	}

	bool CompleteGroup(GroupId group, const vector<GroupExpressionId> &members, CompletionProof &proof,
	                   bool require_local_proofs = false) {
		proof.Prepare(CurrentVersion());
		bool global = !CanReuseExploration();
		if (!global) {
			auto local = CollectLocalProofs(members, proof);
			if (!local) {
				return false;
			}
			global = !*local;
		}
		if (global) {
			if (require_local_proofs) {
				return false;
			}
			proof.dependencies.clear();
		}
		if (require_local_proofs) {
			// Carry a drained group into the current revision only after revalidating its members.
			lifecycle.SetState(group, MemoState::EXPLORING);
		}
		lifecycle.CompleteExploration(group, global, std::move(proof.dependencies));
		return true;
	}

	struct InputValidation {
		Version version {DConstants::INVALID_INDEX, DConstants::INVALID_INDEX};
		idx_t next_child = 0;
		bool owner_checked = false;

		void Refresh(Version current) {
			if (version != current) {
				version = current;
				next_child = 0;
				owner_checked = false;
			}
		}
	};

	bool ExploredInputsMatch(GroupExpressionId expression, GroupPropertyVersion properties, InputValidation &progress) {
		if (!CanReuseExploration()) {
			return false;
		}
		progress.Refresh(CurrentVersion());
		if (!progress.owner_checked) {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT) ||
			    !(properties == memo.GetLogicalPropertiesVersion(memo.GetExpressionGroup(expression)))) {
				return false;
			}
			progress.owner_checked = true;
		}
		return HasExploredChildren(expression, progress);
	}

	bool HasExploredChildren(GroupExpressionId expression, InputValidation &progress) {
		ValidateScope();
		// A stage may be shorter than the input list. Only reuse a checked prefix in the same Memo revision.
		progress.Refresh(CurrentVersion());
		const auto &children = memo.GetChildGroups(expression);
		for (; progress.next_child < children.size(); progress.next_child++) {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT) ||
			    lifecycle.GetState(children[progress.next_child]) < MemoState::EXPLORED) {
				return false;
			}
		}
		return true;
	}

	class TransformationJob final : public SearchJob {
	public:
		TransformationJob(State &search, SearchScheduler &scheduler, GroupExpressionId expression, RuleId rule,
		                  optional<NativeRuleSearch::ApplicationCheck> checked)
		    : search(search), scheduler(scheduler), expression(expression), rule(rule), checked(checked),
		      identity(search.memo.GetLogicalExpressionIdentity(expression)), version(search.CurrentVersion()),
		      properties(search.memo.GetLogicalPropertiesVersion(search.memo.GetExpressionGroup(expression))) {
		}
		SearchJobResult Execute() override {
			if (application) {
				auto result = search.rules->ResumePublication(application);
				if (result) {
					scheduler.RecordState(GetTaskId(), static_cast<idx_t>(*result));
					return *result == NativeRuleResult::BUDGET_EXHAUSTED ? SearchJobResult::YIELD
					                                                     : SearchJobResult::COMPLETED;
				}
			}
			if (!search.memo.IsCurrentLogicalExpression(expression, identity)) {
				return SearchJobResult::COMPLETED;
			}
			if (version != search.CurrentVersion() && !CanUseCurrentInputs()) {
				// Revalidation may stop between the owner and its children.
				return search.budget.IsExhausted() ? SearchJobResult::YIELD : SearchJobResult::COMPLETED;
			}
			auto result = search.rules->ApplyRule(expression, rule, search.stage.value_or(0), checked, application);
			scheduler.RecordState(GetTaskId(), static_cast<idx_t>(result));
			return result == NativeRuleResult::BUDGET_EXHAUSTED ? SearchJobResult::YIELD : SearchJobResult::COMPLETED;
		}

	private:
		bool CanUseCurrentInputs() {
			return !search.rules->HasGlobalExplorationDependency(rule) &&
			       !search.rules->HasStatisticsExplorationDependency(rule) &&
			       search.ExploredInputsMatch(expression, properties, validation);
		}

		State &search;
		SearchScheduler &scheduler;
		GroupExpressionId expression;
		RuleId rule;
		const optional<NativeRuleSearch::ApplicationCheck> checked;
		const idx_t identity;
		const Version version;
		const GroupPropertyVersion properties;
		InputValidation validation;
		unique_ptr<NativeRuleSearch::ApplicationProgress> application;
	};

	class ExpressionExplorationJob final : public SearchJob {
	public:
		ExpressionExplorationJob(State &search, SearchScheduler &scheduler, GroupExpressionId expression)
		    : search(search), scheduler(scheduler), expression(expression),
		      identity(search.memo.GetLogicalExpressionIdentity(expression)) {
		}
		bool CanResumeScheduling() const override {
			return version == search.CurrentVersion() && phase != Phase::FINALIZE;
		}
		SearchJobResult Execute() override {
			if (!search.memo.IsCurrentLogicalExpression(expression, identity) ||
			    search.lifecycle.GetState(expression) >= MemoState::EXPLORED) {
				return SearchJobResult::COMPLETED;
			}
			const auto current_version = search.CurrentVersion();
			if (version != current_version) {
				if (phase == Phase::FINALIZE) {
					const bool completed = HaveCurrentRuleApplications();
					if (search.budget.IsExhausted()) {
						return SearchJobResult::YIELD;
					}
					if (!completed || current_version != search.CurrentVersion()) {
						// The group completes late bindings after these initial jobs drain.
						search.drained_initial_expressions.insert(identity);
						return SearchJobResult::COMPLETED;
					}
				} else if (phase == Phase::TRANSFORMS &&
				           (!search.CanReuseExploration() || !search.HasExploredChildren(expression, validation))) {
					if (search.budget.IsExhausted()) {
						return SearchJobResult::YIELD;
					}
					phase = Phase::CHILDREN;
				}
				if (phase == Phase::CHILDREN) {
					child_cursor = {};
				}
				rule_visit = RuleVisit();
				version = current_version;
			}
			if (phase == Phase::CHILDREN) {
				search.ValidateScope();
				search.lifecycle.SetState(expression, MemoState::EXPLORING);
				if (!search.RequireChildExploration(scheduler, GetTaskId(), expression, child_cursor)) {
					return SearchJobResult::YIELD;
				}
				phase = Phase::TRANSFORMS;
				return SearchJobResult::YIELD;
			}
			if (phase == Phase::TRANSFORMS && search.has_exploration_rules) {
				// Rule applications belong to the owner seen at dispatch, after the children have drained.
				properties = search.memo.GetLogicalPropertiesVersion(search.memo.GetExpressionGroup(expression));
				auto schedule = [&](RuleId rule) {
					optional<NativeRuleSearch::ApplicationCheck> checked;
					auto complete = search.rules->CanSkipApplication(expression, rule, checked);
					if (!complete) {
						return false;
					}
					if (*complete) {
						return true;
					}
					auto task = scheduler.ScheduleJob(
					    {SearchTaskType::TRANSFORM, expression.index, rule.index, search.Revision()},
					    make_uniq<TransformationJob>(search, scheduler, expression, rule, checked));
					return scheduler.AddDependency(GetTaskId(), task);
				};
				if (!search.VisitMatchingRules(expression, schedule, rule_visit)) {
					return SearchJobResult::YIELD;
				}
				phase = Phase::FINALIZE;
				return SearchJobResult::YIELD;
			}
			return search.CompleteExpression(expression, completion) ? SearchJobResult::COMPLETED
			                                                         : SearchJobResult::YIELD;
		}

	private:
		bool HaveCurrentRuleApplications() {
			// A root predicate can reject more rules than fit in one stage before the first application check.
			if (validation.version != search.CurrentVersion() ||
			    checked_revision != search.rules->application_revision) {
				rule_visit = RuleVisit();
				checked_revision = search.rules->application_revision;
			}
			if (search.global_expressions.count(identity) ||
			    !search.ExploredInputsMatch(expression, properties, validation)) {
				return false;
			}
			return search.VisitMatchingRules(
			    expression,
			    [&](RuleId rule) {
				    if (search.rules->HasGlobalExplorationDependency(rule)) {
					    return false;
				    }
				    auto complete = search.rules->CanSkipApplication(expression, rule);
				    return complete && *complete;
			    },
			    rule_visit);
		}

		enum class Phase : uint8_t { CHILDREN, TRANSFORMS, FINALIZE };
		State &search;
		SearchScheduler &scheduler;
		GroupExpressionId expression;
		const idx_t identity;
		Version version {DConstants::INVALID_INDEX, DConstants::INVALID_INDEX};
		GroupPropertyVersion properties {DConstants::INVALID_INDEX, DConstants::INVALID_INDEX};
		Phase phase = Phase::CHILDREN;
		InputCursor child_cursor;
		RuleVisit rule_visit;
		idx_t checked_revision = DConstants::INVALID_INDEX;
		InputValidation validation;
		CompletionProof completion;
	};

	struct GroupJobTarget {
		GroupJobTarget(const Memo &memo, GroupId group)
		    : group(group), identity(memo.GetLogicalMembersVersion(group).group_identity) {
		}

		optional<GroupId> Resolve(const Memo &memo) const {
			if (group.index >= memo.GetGroupCount() ||
			    memo.GetLogicalMembersVersion(group).group_identity != identity) {
				return nullopt;
			}
			return memo.ResolveGroup(group);
		}

	private:
		GroupId group;
		idx_t identity;
	};

	class GroupExplorationJob final : public SearchJob {
	public:
		GroupExplorationJob(State &search, SearchScheduler &scheduler, GroupId group,
		                    GroupPropertyVersion queued_properties)
		    : search(search), scheduler(scheduler), target(search.memo, group), queued_properties(queued_properties) {
		}
		bool CanResumeScheduling() const override {
			return version == search.CurrentVersion() && phase != Phase::LATE_BINDINGS;
		}
		SearchJobResult Execute() override {
			search.ValidateScope();
			if (application) {
				const auto rule = application->rule;
				auto result = search.rules->ResumePublication(application);
				if (result) {
					scheduler.RecordState(GetTaskId(), static_cast<idx_t>(*result));
					if (*result == NativeRuleResult::BUDGET_EXHAUSTED) {
						return SearchJobResult::YIELD;
					}
					rule_visit.pending = nullopt;
					rule_visit.next = search.RulePosition(rule) + 1;
				}
			}
			auto resolved = target.Resolve(search.memo);
			if (!resolved) {
				return SearchJobResult::COMPLETED;
			}
			const auto group = *resolved;
			if (search.lifecycle.GetState(group) >= MemoState::EXPLORED) {
				return SearchJobResult::COMPLETED;
			}
			const auto current_version = search.CurrentVersion();
			if (version != current_version) {
				const auto properties = search.memo.GetLogicalPropertiesVersion(group);
				if (!(queued_properties == properties)) {
					scheduler.ReleasePendingJob(GetTaskId());
				}
				if (phase != Phase::MEMBERS && next_expression == late_expressions.size() && member_properties &&
				    *member_properties == properties && search.CompleteGroup(group, members, group_completion, true)) {
					return SearchJobResult::COMPLETED;
				}
				const bool resume_late_bindings = CanResumeLateBindings(properties);
				if (search.budget.IsExhausted()) {
					return SearchJobResult::YIELD;
				}
				version = current_version;
				group_completion = CompletionProof();
				if (resume_late_bindings) {
					search.lifecycle.SetState(group, MemoState::EXPLORING);
				} else {
					phase = Phase::MEMBERS;
					member_cursor = {};
					members.clear();
					next_expression = 0;
					late_expressions.clear();
				}
				next_child_expression = 0;
				child_cursor = {};
				// A partially visited rule list must consult application history in the new revision.
				rule_visit = RuleVisit();
				application.reset();
			}
			if (phase == Phase::MEMBERS) {
				search.lifecycle.SetState(group, MemoState::EXPLORING);
				member_properties = search.memo.GetLogicalPropertiesVersion(group);
				while (auto member = member_cursor.Read(search, group)) {
					auto expression = *member;
					auto identity = search.memo.GetLogicalExpressionIdentity(expression);
					if (search.drained_initial_expressions.count(identity)) {
						if (!search.lifecycle.HasCurrentExpressionExploration(expression)) {
							late_expressions.push_back(expression);
						}
					} else {
						auto task = scheduler.ScheduleJob(
						    {SearchTaskType::EXPLORE_EXPRESSION, expression.index, 0, search.Revision()},
						    make_uniq<ExpressionExplorationJob>(search, scheduler, expression));
						if (!scheduler.AddDependency(GetTaskId(), task)) {
							return SearchJobResult::YIELD;
						}
					}
					members.push_back(expression);
					member_cursor.pending = nullopt;
				}
				if (search.budget.IsExhausted()) {
					return SearchJobResult::YIELD;
				}
				phase = Phase::LATE_CHILDREN;
				return SearchJobResult::YIELD;
			}
			if (phase == Phase::LATE_CHILDREN && !late_expressions.empty()) {
				for (; next_child_expression < late_expressions.size(); next_child_expression++) {
					if (!search.RequireChildExploration(scheduler, GetTaskId(), late_expressions[next_child_expression],
					                                    child_cursor)) {
						return SearchJobResult::YIELD;
					}
					child_cursor = {};
				}
				phase = Phase::LATE_BINDINGS;
				return SearchJobResult::YIELD;
			}
			while (next_expression < late_expressions.size()) {
				auto expression = late_expressions[next_expression];
				auto apply = [&](RuleId rule) {
					optional<NativeRuleSearch::ApplicationCheck> checked;
					auto complete = search.rules->CanSkipApplication(expression, rule, checked);
					if (!complete) {
						return false;
					}
					if (*complete) {
						application.reset();
					} else {
						auto result =
						    search.rules->ApplyRule(expression, rule, search.stage.value_or(0), checked, application);
						scheduler.RecordState(GetTaskId(), static_cast<idx_t>(result));
						if (result == NativeRuleResult::BUDGET_EXHAUSTED) {
							return false;
						}
					}
					return version == search.CurrentVersion();
				};
				if (!search.VisitMatchingRules(expression, apply, rule_visit)) {
					return SearchJobResult::YIELD;
				}
				if (!search.CompleteExpression(expression, expression_completion)) {
					return SearchJobResult::YIELD;
				}
				expression_completion = CompletionProof();
				next_expression++;
				rule_visit = RuleVisit();
			}
			return version == search.CurrentVersion() && search.CompleteGroup(group, members, group_completion)
			           ? SearchJobResult::COMPLETED
			           : SearchJobResult::YIELD;
		}

	private:
		bool CanResumeLateBindings(GroupPropertyVersion properties) {
			if (phase == Phase::MEMBERS || next_expression == late_expressions.size() || !member_properties ||
			    !(*member_properties == properties) || !search.CanReuseExploration()) {
				return false;
			}
			// A later insertion invalidates both the member walk and any partially validated child list.
			if (validation.version != search.CurrentVersion()) {
				validation.Refresh(search.CurrentVersion());
				validation_cursor = {};
				pending = next_expression;
			}
			for (; validation_cursor.next < members.size(); validation_cursor.Advance()) {
				auto expression = members[validation_cursor.next];
				if (!validation_cursor.Enter(search.budget)) {
					return false;
				}
				if (pending < late_expressions.size() && expression == late_expressions[pending]) {
					// The group's version covers membership, including expressions owned by merged groups.
					if (phase == Phase::LATE_BINDINGS && !search.HasExploredChildren(expression, validation)) {
						return false;
					}
					validation.next_child = 0;
					pending++;
				} else if (!search.lifecycle.HasCurrentExpressionExploration(expression)) {
					return false;
				}
			}
			return pending == late_expressions.size();
		}

		enum class Phase : uint8_t { MEMBERS, LATE_CHILDREN, LATE_BINDINGS };
		State &search;
		SearchScheduler &scheduler;
		GroupJobTarget target;
		const GroupPropertyVersion queued_properties;
		Version version {DConstants::INVALID_INDEX, DConstants::INVALID_INDEX};
		Phase phase = Phase::MEMBERS;
		optional<GroupPropertyVersion> member_properties;
		vector<GroupExpressionId> members;
		vector<GroupExpressionId> late_expressions;
		MemberCursor member_cursor;
		idx_t next_child_expression = 0;
		InputCursor child_cursor;
		idx_t next_expression = 0;
		RuleVisit rule_visit;
		InputValidation validation;
		InputCursor validation_cursor;
		idx_t pending = 0;
		CompletionProof group_completion;
		CompletionProof expression_completion;
		unique_ptr<NativeRuleSearch::ApplicationProgress> application;
	};

	class AllExplorationJob final : public SearchJob {
	public:
		AllExplorationJob(State &search, SearchScheduler &scheduler) : search(search), scheduler(scheduler) {
		}
		bool CanResumeScheduling() const override {
			return version == search.CurrentVersion() && (group_cursor.next < search.memo.GetGroupCount());
		}
		SearchJobResult Execute() override {
			search.ValidateScope();
			const auto current_version = search.CurrentVersion();
			const auto group_count = search.memo.GetGroupCount();
			if (version != current_version) {
				version = current_version;
				group_cursor = {};
			} else if (group_cursor.next == group_count) {
				return SearchJobResult::COMPLETED;
			}
			for (; group_cursor.next < group_count; group_cursor.Advance()) {
				auto group = GroupId(group_cursor.next);
				if (search.memo.ResolveGroup(group) != group) {
					if (!group_cursor.Enter(search.budget)) {
						return SearchJobResult::YIELD;
					}
					continue;
				}
				if (!search.RequireExploration(scheduler, GetTaskId(), group, group_cursor)) {
					return SearchJobResult::YIELD;
				}
			}
			return SearchJobResult::YIELD;
		}

	private:
		State &search;
		SearchScheduler &scheduler;
		Version version {DConstants::INVALID_INDEX, DConstants::INVALID_INDEX};
		InputCursor group_cursor;
	};

	class ImplementationTransformationJob final : public SearchJob {
	public:
		ImplementationTransformationJob(State &search, GroupExpressionId expression)
		    : search(search), expression(expression), identity(search.memo.GetLogicalExpressionIdentity(expression)),
		      version(search.CurrentVersion()) {
		}
		SearchJobResult Execute() override {
			if (version != search.CurrentVersion() || !search.memo.IsCurrentLogicalExpression(expression, identity)) {
				return SearchJobResult::COMPLETED;
			}
			for (;;) {
				if (!generated) {
					const auto current = search.implementations->GetVersion();
					if (provider_version && *provider_version != current) {
						throw InternalException("Inputs changed during CBO implementation");
					}
					provider_version = current;
					cursor.stage = search.stage.value_or(0);
					generated =
					    search.implementations->AppendImplementationTemplates(expression, search.budget, cursor);
					if (search.CurrentVersion() != version || search.implementations->GetVersion() != current) {
						throw InternalException("Inputs changed during CBO implementation");
					}
					if (cursor.expressions.size() > ImplementationTemplate::MAX_TEMPLATES - cursor.released) {
						throw InvalidInputException("CBO implementation template limit exceeded");
					}
					if (!generated) {
						if (!search.budget.IsExhausted()) {
							throw InternalException("Incomplete implementation templates without exhausted budget");
						}
						return SearchJobResult::YIELD;
					}
				}
				while (next < cursor.expressions.size()) {
					auto &entry = cursor.expressions[next];
					if (entry.physical.origin != expression || entry.physical.enforcer ||
					    entry.physical.implementation_version != search.implementations->GetVersion()) {
						throw InternalException("Invalid CBO implementation template");
					}
					auto inserted = insertion.Insert(search.memo, search.budget, entry.physical, entry.children);
					if (!inserted) {
						return SearchJobResult::YIELD;
					}
					next++;
				}
				const bool more = cursor.more_rules;
				cursor.ReleaseRule();
				if (!more) {
					return SearchJobResult::COMPLETED;
				}
				generated = false;
				next = 0;
			}
		}

	private:
		State &search;
		GroupExpressionId expression;
		const idx_t identity;
		ImplementationTemplateCursor cursor;
		optional<idx_t> provider_version;
		bool generated = false;
		idx_t next = 0;
		PhysicalInsertionProgress insertion;
		const Version version;
	};

	class ExpressionImplementationJob final : public SearchJob {
	public:
		ExpressionImplementationJob(State &search, SearchScheduler &scheduler, GroupExpressionId expression)
		    : search(search), scheduler(scheduler), expression(expression),
		      identity(search.memo.GetLogicalExpressionIdentity(expression)) {
		}
		bool CanResumeScheduling() const override {
			return version == search.CurrentVersion() &&
			       (phase == Phase::LOGICAL_CHILDREN || phase == Phase::PHYSICAL_CHILDREN);
		}
		SearchJobResult Execute() override {
			if (!search.memo.IsCurrentLogicalExpression(expression, identity)) {
				return SearchJobResult::COMPLETED;
			}
			const auto state = search.lifecycle.GetState(expression);
			if (state == MemoState::IMPLEMENTED) {
				return SearchJobResult::COMPLETED;
			}
			const auto current_version = search.CurrentVersion();
			if (version != current_version) {
				version = current_version;
				phase = Phase::LOGICAL_CHILDREN;
				child_cursor = {};
				previous_physical = GroupExpressionId();
			}
			if (state < MemoState::EXPLORED && (phase == Phase::LOGICAL_CHILDREN || phase == Phase::TRANSFORMS)) {
				auto task =
				    scheduler.ScheduleJob({SearchTaskType::EXPLORE_EXPRESSION, expression.index, 0, search.Revision()},
				                          make_uniq<ExpressionExplorationJob>(search, scheduler, expression));
				scheduler.AddDependency(GetTaskId(), task);
				return SearchJobResult::YIELD;
			}
			if (phase == Phase::LOGICAL_CHILDREN) {
				search.lifecycle.SetState(expression, MemoState::IMPLEMENTING);
				if (ScheduleChildren(expression)) {
					phase = Phase::TRANSFORMS;
				}
				return SearchJobResult::YIELD;
			}
			if (phase == Phase::TRANSFORMS) {
				auto task =
				    scheduler.ScheduleJob({SearchTaskType::IMPLEMENT_TRANSFORM, expression.index, 0, search.Revision()},
				                          make_uniq<ImplementationTransformationJob>(search, expression));
				if (scheduler.AddDependency(GetTaskId(), task)) {
					phase = Phase::PHYSICAL_CHILDREN;
				}
				return SearchJobResult::YIELD;
			}
			if (phase == Phase::PHYSICAL_CHILDREN) {
				while (auto id = search.memo.NextImplementation(expression, previous_physical)) {
					if (!ScheduleChildren(*id)) {
						return SearchJobResult::YIELD;
					}
					previous_physical = *id;
				}
				phase = Phase::FINALIZE;
				return SearchJobResult::YIELD;
			}
			search.lifecycle.SetState(expression, MemoState::IMPLEMENTED);
			return SearchJobResult::COMPLETED;
		}

	private:
		bool ScheduleChildren(GroupExpressionId source) {
			const auto &children = search.memo.GetChildGroups(source);
			// Original input slots have already been implemented by the logical child pass.
			if (source != expression &&
			    (children.empty() || search.memo.GetPhysicalExpression(source).op->RequiresOriginalInputs())) {
				return search.budget.TryConsumeWork(SearchWork::CONTEXT);
			}
			for (; child_cursor.next < children.size(); child_cursor.Advance()) {
				if (!child_cursor.Enter(search.budget) ||
				    !scheduler.AddDependency(GetTaskId(),
				                             search.ImplementGroup(scheduler, children[child_cursor.next]))) {
					return false;
				}
			}
			child_cursor = {};
			return true;
		}

		enum class Phase : uint8_t { LOGICAL_CHILDREN, TRANSFORMS, PHYSICAL_CHILDREN, FINALIZE };
		State &search;
		SearchScheduler &scheduler;
		GroupExpressionId expression;
		const idx_t identity;
		Version version {DConstants::INVALID_INDEX, DConstants::INVALID_INDEX};
		Phase phase = Phase::LOGICAL_CHILDREN;
		InputCursor child_cursor;
		GroupExpressionId previous_physical;
	};

	class GroupImplementationJob final : public SearchJob {
	public:
		GroupImplementationJob(State &search, SearchScheduler &scheduler, GroupId group)
		    : search(search), scheduler(scheduler), target(search.memo, group) {
		}
		bool CanResumeScheduling() const override {
			return version == search.CurrentVersion() && !expressions_scheduled;
		}
		SearchJobResult Execute() override {
			auto resolved = target.Resolve(search.memo);
			if (!resolved) {
				return SearchJobResult::COMPLETED;
			}
			const auto group = *resolved;
			if (search.lifecycle.GetState(group) >= MemoState::IMPLEMENTED) {
				return SearchJobResult::COMPLETED;
			}
			if (version != search.CurrentVersion()) {
				version = search.CurrentVersion();
				expressions_scheduled = false;
				member_cursor = {};
			}
			if (search.lifecycle.GetState(group) < MemoState::EXPLORED) {
				scheduler.AddDependency(GetTaskId(), search.ExploreGroup(scheduler, group));
				return SearchJobResult::YIELD;
			}
			if (!expressions_scheduled) {
				search.lifecycle.SetState(group, MemoState::IMPLEMENTING);
				while (auto member = member_cursor.Read(search, group)) {
					auto expression = *member;
					auto task = scheduler.ScheduleJob(
					    {SearchTaskType::IMPLEMENT_EXPRESSION, expression.index, 0, search.Revision()},
					    make_uniq<ExpressionImplementationJob>(search, scheduler, expression));
					if (!scheduler.AddDependency(GetTaskId(), task)) {
						return SearchJobResult::YIELD;
					}
					member_cursor.pending = nullopt;
				}
				if (search.budget.IsExhausted()) {
					return SearchJobResult::YIELD;
				}
				expressions_scheduled = true;
				return SearchJobResult::YIELD;
			}
			search.lifecycle.SetState(group, MemoState::IMPLEMENTED);
			return SearchJobResult::COMPLETED;
		}

	private:
		State &search;
		SearchScheduler &scheduler;
		GroupJobTarget target;
		Version version {DConstants::INVALID_INDEX, DConstants::INVALID_INDEX};
		bool expressions_scheduled = false;
		MemberCursor member_cursor;
	};

	bool RequireChildExploration(SearchScheduler &scheduler, SearchTaskId parent, GroupExpressionId expression,
	                             InputCursor &cursor) {
		const auto &children = memo.GetChildGroups(expression);
		for (; cursor.next < children.size(); cursor.Advance()) {
			if (!RequireExploration(scheduler, parent, children[cursor.next], cursor)) {
				return false;
			}
		}
		return true;
	}

	bool RequireExploration(SearchScheduler &scheduler, SearchTaskId parent, GroupId group, InputCursor &cursor) {
		if (!cursor.Enter(budget)) {
			return false;
		}
		if (CanReuseExploration() && lifecycle.GetState(group) >= MemoState::EXPLORED) {
			return true;
		}
		return !budget.IsExhausted() && scheduler.AddDependency(parent, ExploreGroup(scheduler, group));
	}

	SearchTaskId ExploreGroup(SearchScheduler &scheduler, GroupId group) {
		group = memo.ResolveGroup(group);
		const auto properties = memo.GetLogicalPropertiesVersion(group);
		optional<SearchTaskKey> pending_key;
		if (CanReuseExploration()) {
			// A pending job can be shared while its reachable group dependencies remain unchanged.
			pending_key = SearchTaskKey {SearchTaskType::EXPLORE_GROUP, properties.group_identity, exploration_scope,
			                             properties.revision};
		}
		return scheduler.ScheduleJob({SearchTaskType::EXPLORE_GROUP, group.index, 0, Revision()},
		                             make_uniq<GroupExplorationJob>(*this, scheduler, group, properties), pending_key);
	}
	SearchTaskId ImplementGroup(SearchScheduler &scheduler, GroupId group) {
		if (!implementations) {
			throw InternalException("Memo implementation requires a physical factory");
		}
		group = memo.ResolveGroup(group);
		return scheduler.ScheduleJob({SearchTaskType::IMPLEMENT_GROUP, group.index, 0, Revision()},
		                             make_uniq<GroupImplementationJob>(*this, scheduler, group));
	}
};

MemoSearch::MemoSearch(Memo &memo, SearchBudget &budget, optional_ptr<NativeRuleSearch> rules,
                       optional_ptr<PhysicalCandidateProvider> implementations)
    : state(make_uniq<State>(memo, budget, rules, implementations)) {
}
MemoSearch::~MemoSearch() = default;
idx_t MemoSearch::GetExplorationRuleCount() const {
	return state->rules ? state->rules->registry.GetRuleCount() : 0;
}

vector<bool> MemoSearch::RuleMask(const vector<RuleId> &selection, idx_t rule_count, SearchBudget &budget) {
	vector<bool> selected(rule_count, false);
	for (auto rule : selection) {
		budget.RecordMandatoryWork();
		if (!rule.IsValid() || rule.index >= selected.size() || selected[rule.index]) {
			throw InvalidInputException("CBO stage requires valid unique exploration rule IDs");
		}
		selected[rule.index] = true;
	}
	return selected;
}

vector<bool> MemoSearch::SelectExplorationRules(const optional<vector<RuleId>> &selection) const {
	if (!selection) {
		return state->rules ? state->rules->GetEnabledExplorationRules() : vector<bool>();
	}
	auto selected = RuleMask(*selection, GetExplorationRuleCount(), state->budget);
	// Check duplicates before disabling any explicitly selected rule.
	for (auto rule : *selection) {
		selected[rule.index] = state->rules->IsRuleEnabled(state->rules->registry.GetExplorationRule(rule));
	}
	return selected;
}

void MemoSearch::Prepare(idx_t stage, optional<vector<bool>> exploration_rules) {
	state->ValidateScope();
	const bool supplied = exploration_rules.has_value();
	auto enabled = supplied ? std::move(*exploration_rules) : SelectExplorationRules(nullopt);
	if (enabled.size() != GetExplorationRuleCount()) {
		throw InvalidInputException("CBO stage exploration mask belongs to a different rule registry");
	}
	cbo::TransformSet stage_rules;
	bool active = false;
	for (idx_t i = 0; i < enabled.size(); i++) {
		if (!enabled[i]) {
			continue;
		}
		const auto &rule = state->rules->registry.GetExplorationRule(RuleId(i));
		if (!rule.AllowsStage(stage) || (supplied && !state->rules->IsRuleEnabled(rule))) {
			enabled[i] = false;
			continue;
		}
		stage_rules.Include(*rule.id);
		active = true;
	}
	auto version = state->implementations ? optional<idx_t>(state->implementations->GetVersion()) : nullopt;
	const bool semantics_changed =
	    state->provider_version != version && state->observed_memo_version == state->CurrentVersion();
	if (state->enabled != enabled || state->stage != optional<idx_t>(stage) || semantics_changed) {
		Clear();
	}
	state->has_exploration_rules = active;
	state->stage_rules = std::move(stage_rules);
	state->enabled = std::move(enabled);
	state->stage = stage;
	state->provider_version = version;
	state->observed_memo_version = state->CurrentVersion();
}
const vector<bool> &MemoSearch::GetExplorationRules() const {
	return state->enabled;
}
bool MemoSearch::HasExplorationRules() const {
	return state->has_exploration_rules;
}
idx_t MemoSearch::GetExplorationStage() const {
	return state->stage.value_or(0);
}
MemoState MemoSearch::GetState(GroupId group) const {
	state->ValidateScope();
	return state->lifecycle.GetState(group);
}
SearchTaskId MemoSearch::ScheduleExploration(SearchScheduler &scheduler, GroupId group) {
	state->ValidateScope();
	return state->ExploreGroup(scheduler, group);
}
SearchTaskId MemoSearch::ScheduleAllExploration(SearchScheduler &scheduler) {
	state->ValidateScope();
	return scheduler.ScheduleJob({SearchTaskType::EXPLORE, 0, 0, state->Revision()},
	                             make_uniq<State::AllExplorationJob>(*state, scheduler));
}
SearchTaskId MemoSearch::ScheduleImplementation(SearchScheduler &scheduler, GroupId group) {
	return state->ImplementGroup(scheduler, group);
}
void MemoSearch::BeginOptimization(GroupId group) {
	auto current = state->lifecycle.GetState(group);
	if (current < MemoState::IMPLEMENTED) {
		throw InternalException("Cannot optimize an unimplemented Memo group");
	}
	if (current == MemoState::IMPLEMENTED) {
		state->lifecycle.SetState(group, MemoState::OPTIMIZING);
	}
}
void MemoSearch::CompleteOptimization(GroupId group) {
	if (state->lifecycle.GetState(group) == MemoState::OPTIMIZING) {
		state->lifecycle.SetState(group, MemoState::OPTIMIZED);
	}
}
void MemoSearch::Clear() noexcept {
	state->lifecycle.Clear();
	state->exploration_scope = state->next_revision;
	state->revisions.clear();
	state->matching_rules.clear();
	state->eligible_rules.clear();
	state->drained_initial_expressions.clear();
	state->global_expressions.clear();
	state->statistics_rules.clear();
	if (state->rules) {
		state->rules->ResetApplications();
	}
}

} // namespace duckdb
