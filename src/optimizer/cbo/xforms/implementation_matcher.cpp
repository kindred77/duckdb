#include "implementation_matcher.hpp"
#include "duckdb/optimizer/cbo/operators/physical_access.hpp"
#include "duckdb/optimizer/cbo/operators/published.hpp"
#include <algorithm>

namespace duckdb {
namespace cbo {

bool ImplementationMatcher::MatchesInputs(const cbo::ImplementationRule &rule, GroupExpressionId expression,
                                          NativeCandidateWork &work) {
	const auto &children = query.memo.GetChildGroups(expression);
	if (!rule.first_input && !rule.requires_staged_input) {
		return true;
	}
	if (children.empty()) {
		return !rule.requires_staged_input;
	}
	auto group = query.memo.ResolveGroup(children[0]);
	if (rule.first_input &&
	    !rule.first_input(
	        query.memo.GetOperatorSnapshot(expression).GetOperator(),
	        query.memo.GetOperatorSnapshot(query.memo.GetRepresentativeExpressionId(group)).GetOperator())) {
		return false;
	}
	if (!rule.requires_staged_input) {
		return true;
	}
	if (cached_version != query.GetMemoVersion()) {
		staged_inputs.clear();
		cached_version = query.GetMemoVersion();
	}
	auto &check = staged_inputs[group.index];
	if (profile) {
		auto &metrics = work.mandatory ? profile->seeds : profile->implementations;
		metrics.peak_groups = MaxValue<idx_t>(metrics.peak_groups, staged_inputs.size());
	}
	if (check.supported.has_value()) {
		return *check.supported;
	}
	while (auto member = work.NextMember(query.memo, group, check.next)) {
		if (profile) {
			++(work.mandatory ? profile->seeds : profile->implementations).members;
		}
		if (PhysicalStagedFilter::SupportsInput(query.memo.GetOperatorSnapshot(*member).GetOperator())) {
			check.supported = true;
			return true;
		}
	}
	check.supported = false;
	return false;
}

void ImplementationMatcher::RecordOutput(const NativeCandidateWork &work, idx_t pending) {
	if (profile) {
		auto &metrics = work.mandatory ? profile->seeds : profile->implementations;
		++metrics.outputs;
		metrics.peak_batch = MaxValue<idx_t>(metrics.peak_batch, pending);
	}
}

bool ImplementationMatcher::Eligible(const ImplementationRule &rule, GroupExpressionId expression,
                                     NativeCandidateWork &work) {
	const auto &op = query.memo.GetOperatorSnapshot(expression).GetOperator();
	return query.registry.Compatible(rule, query.memo, expression) &&
	       rule.Matches(op, query.memo.GetChildGroups(expression).size()) && MatchesInputs(rule, expression, work) &&
	       (!rule.eligible || rule.eligible(query.metadata, expression, work));
}

struct ImplementationMatcher::Traversal final : ImplementationTemplateCursor::State {
	Traversal(GroupExpressionId expression, idx_t version, SearchBudget &budget, idx_t stage)
	    : expression(expression), version(version), budget(budget), stage(stage) {
	}
	GroupExpressionId expression;
	idx_t version;
	reference<SearchBudget> budget;
	idx_t stage;
	idx_t next_rule = 0;
	unique_ptr<NativeBindingCursor> bindings;
	optional<MemoBinding> binding;
	BindingSummary summary;
	idx_t outputs = 0;
	idx_t next_result = 0;
	optional<PublishedMatch> match;
	optional_ptr<const SeedVisitor> visit;
	bool accepted = false;
	bool started = false;
	bool eligible = false;
	bool checked = false;
};

void ImplementationMatcher::VisitSeeds(GroupExpressionId expression, NativeCandidateWork &work,
                                       const SeedVisitor &visit, PhysicalOperatorId preferred) {
	D_ASSERT(work.mandatory);
	ImplementationTemplateCursor batch;
	const auto &op = query.memo.GetOperatorSnapshot(expression).GetOperator();
	auto entries = query.registry.ImplementationCandidates(op.type);
	if (preferred.IsValid() && entries.size() > 1) {
		for (auto it = entries.begin(); it != entries.end(); ++it) {
			work.Step();
			if (it->get().Produces(preferred)) {
				std::rotate(entries.begin(), it, it + 1);
				break;
			}
		}
	}
	for (auto entry : entries) {
		const auto &rule = entry.get();
		if (rule.publication) {
			continue;
		}
		if (profile) {
			++profile->seeds.rules;
		}
		if (!Eligible(rule, expression, work)) {
			continue;
		}
		Traversal progress(expression, query.GetVersion(), work.budget, 0);
		progress.visit = visit;
		if (!AppendBindings(rule, progress, work, batch)) {
			throw InternalException("Mandatory implementation stopped before a seed decision");
		}
		if (progress.accepted) {
			return;
		}
	}
}

bool ImplementationMatcher::MatchPublication(const ImplementationRule &definition, Traversal &progress,
                                             NativeCandidateWork &work) {
	const auto &family = *definition.publication;
	const auto &rule = family.Transform(definition.publication_transform);
	const auto &binding = *progress.binding;
	vector<GroupExpressionId> path;
	vector<shared_ptr<const NativeOperatorSnapshot>> semantics;
	vector<reference<const LogicalOperator>> operators;
	reference<const MemoBinding> step(binding);
	for (auto type : rule.pattern) {
		auto current = step.get().expression;
		if (!current.IsValid()) {
			throw InternalException("Missing concrete publication binding");
		}
		auto snapshot = query.memo.GetOperatorSnapshotOwner(current);
		const auto &logical = snapshot->GetOperator();
		const auto &inputs = query.memo.GetChildGroups(current);
		if (logical.type != type || inputs.size() != family.Inputs().size() || logical.HasLocalSideEffects() ||
		    !step.get().OutputMapping(query.memo).IsIdentity()) {
			return false;
		}
		for (auto input : inputs) {
			if (!query.memo.HasSameOutputCoordinates(input, query.memo.ResolveGroup(input))) {
				return false;
			}
		}
		const auto &scalar = snapshot->GetScalarProperties([&]() { work.Step(); });
		if (!scalar.supported_bindings || !scalar.can_push_order || scalar.has_expression_barrier ||
		    scalar.requires_ordered_execution) {
			return false;
		}
		// This ABI accepts transparent interior layouts only.
		if (!path.empty() && (snapshot->GetOutputBindings() != snapshot->GetChildOutputBindings()[0] ||
		                      semantics.back()->GetChildOutputBindings()[0] != snapshot->GetOutputBindings() ||
		                      logical.types != snapshot->GetChildOutputTypes()[0])) {
			return false;
		}
		path.push_back(current);
		semantics.push_back(snapshot);
		operators.emplace_back(logical);
		if (path.size() < rule.pattern.size()) {
			step = step.get().children.at(0);
		}
	}
	if (!rule.supports(operators)) {
		return false;
	}
	progress.match = PublishedMatch {definition.publication, 0, std::move(path), std::move(semantics),
	                                 definition.publication_transform};
	return true;
}

bool ImplementationMatcher::AppendBindings(const ImplementationRule &rule, Traversal &progress,
                                           NativeCandidateWork &work, ImplementationTemplateCursor &cursor) {
	const bool traverse = rule.pattern.RequiresTraversal();
	if (traverse && !progress.bindings) {
		progress.bindings = make_uniq<NativeBindingCursor>(query.memo, progress.expression, rule.pattern, work.budget,
		                                                   1000, NativeBindingCursor::ReadCallback {}, work.mandatory);
	}

	for (;;) {
		if (!progress.binding && !traverse) {
			progress.binding = MemoBinding::BindGroupLeaves(query.memo, progress.expression);
		}
		if (!progress.binding) {
			MemoBinding binding;
			auto result = progress.bindings->Next(binding);
			if (result == MemoBindingResult::BUDGET_EXHAUSTED) {
				return false;
			}
			if (result == MemoBindingResult::EXHAUSTED) {
				return true;
			}
			progress.binding = std::move(binding);
		}
		if (!progress.checked) {
			const bool accepted = (!rule.legal_binding || rule.legal_binding(query.memo, *progress.binding)) &&
			                      (!rule.publication || MatchPublication(rule, progress, work));
			if (!accepted) {
				rule.binding_policy.Finish(progress.summary, *progress.binding, false, 0);
				progress.binding = nullopt;
				if (!traverse) {
					return true;
				}
				continue;
			}
			progress.checked = true;
		}
		if (!rule.publication) {
			for (;;) {
				work.Step();
				auto result = rule.Next(query.memo, *progress.binding, progress.next_result);
				if (result.value) {
					cursor.CheckCapacity();
					result.value->physical.implementation_version = progress.version;
					cursor.expressions.push_back(std::move(*result.value));
					++progress.outputs;
					RecordOutput(work, cursor.expressions.size());
				}
				++progress.next_result;
				if (!result.more) {
					break;
				}
			}
		} else {
			const auto &versions = rule.publication->versions;
			for (; progress.next_result < versions.size(); ++progress.next_result) {
				auto index = progress.next_result;
				work.Step();
				if (!versions[index].model) {
					continue;
				}
				cursor.CheckCapacity();
				auto &match = *progress.match;
				match.version_index = index;
				auto op = rule.publication->Instantiate(match);
				if (!op || op->family != rule.family || !op->CostModel() || op->EnforcedOrder() ||
				    op->snapshot != rule.publication || &op->version != &versions[index] || op->path != match.path) {
					throw InternalException("Publication changed its selected snapshot, binding or version");
				}
				ImplementationTemplate result;
				result.children = op->Inputs(query.memo, progress.expression);
				result.physical.op = std::move(op);
				result.physical.source_transform = rule.id;
				result.physical.origin = progress.expression;
				result.physical.implementation = rule.family;
				result.physical.implementation_version = progress.version;
				cursor.expressions.push_back(std::move(result));
				++progress.outputs;
				RecordOutput(work, cursor.expressions.size());
			}
		}
		if (progress.visit && !cursor.expressions.empty()) {
			progress.accepted = (*progress.visit)(cursor.expressions);
			cursor.ReleaseRule();
			if (progress.accepted) {
				return true;
			}
		}
		progress.checked = false;
		const bool more = rule.binding_policy.Finish(progress.summary, *progress.binding, true, progress.outputs);
		progress.outputs = 0;
		progress.match = nullopt;
		progress.next_result = 0;
		progress.binding = nullopt;
		if (!more || !traverse) {
			return true;
		}
	}
}

bool ImplementationMatcher::AppendImplementationTemplates(GroupExpressionId expression, SearchBudget &budget,
                                                          ImplementationTemplateCursor &cursor) {
	const auto version = query.GetVersion();
	if (!cursor.progress) {
		cursor.progress = make_uniq<Traversal>(expression, version, budget, cursor.stage);
	}
	auto &progress = static_cast<Traversal &>(*cursor.progress);
	if (progress.expression != expression || progress.version != version || &progress.budget.get() != &budget ||
	    progress.stage != cursor.stage) {
		throw InternalException("Invalid implementation cursor scope");
	}
	NativeCandidateWork work {budget, false};
	const auto &op = query.memo.GetOperatorSnapshot(expression).GetOperator();
	auto candidates = query.registry.ImplementationCandidates(op.type, cursor.stage);
	try {
		for (; progress.next_rule < candidates.size(); ++progress.next_rule) {
			const auto &rule = candidates[progress.next_rule].get();
			if (!progress.started && profile) {
				++profile->implementations.rules;
				progress.started = true;
			}
			if (!progress.eligible) {
				if (!Eligible(rule, expression, work)) {
					progress.started = false;
					continue;
				}
				progress.eligible = true;
			}
			if (!AppendBindings(rule, progress, work, cursor)) {
				return false;
			}
			progress.bindings.reset();
			progress.summary = {};
			progress.eligible = false;
			progress.started = false;
			if (progress.next_rule + 1 < candidates.size() && !cursor.expressions.empty()) {
				++progress.next_rule;
				cursor.more_rules = true;
				return true;
			}
		}
	} catch (const NativeCandidateBudgetExhausted &) {
		return false;
	}
	cursor.progress.reset();
	return true;
}

} // namespace cbo
} // namespace duckdb
