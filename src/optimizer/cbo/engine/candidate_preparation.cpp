#include "candidate_preparation.hpp"
#include "duckdb/optimizer/cbo/operators/published.hpp"

namespace duckdb {
namespace cbo {

SearchCandidateBatch CandidatePreparation::Prepare(GroupId group, GroupExpressionId physical_expression,
                                                   const RequiredProperties &required,
                                                   const SearchEnvironment &environment, SearchBudget &budget,
                                                   optional_ptr<RequestCursor> cursor) {
	NativeCandidateWork work {budget, false};
	SearchCandidateBatch result;
	auto saved = cursor ? unique_ptr_cast<RequestCursor::State, Preparation>(std::move(cursor->progress)) : nullptr;
	const auto version = query.GetVersion();
	if (saved &&
	    (saved->group != group || saved->version != version || saved->physical != physical_expression ||
	     saved->budget.get() != &budget || !(saved->required == required) || !(saved->environment == environment))) {
		saved.reset();
	}
	const bool resumable = cursor && budget.HasLocalLimit() && !budget.HasThrowingWorkLimit();
	idx_t validated = saved ? saved->validated : 0;
	optional<Preparation> scratch;
	optional_ptr<Preparation> progress;
	if (saved) {
		progress = *saved;
	} else if (resumable) {
		scratch.emplace();
		progress = *scratch;
	}
	try {
		optional_ptr<const PhysicalExpressionDescriptor> physical;
		if (physical_expression.IsValid()) {
			physical = query.memo.GetPhysicalExpression(physical_expression);
			if (physical->implementation_version != version) {
				throw InternalException("Invalid native implementation template");
			}
		}
		if (!inputs.SupportsRequest(group, required, environment, work, validated)) {
			return result;
		}
		optional<SearchCandidate> candidate;

		auto published = physical && physical->op ? physical->op->TryCast<PublishedOperator>() : nullptr;
		// Producer bindings affect selected costs, but are not inputs to the physical template.
		const bool reusable = cursor && !saved && !budget.HasLocalLimit() && physical && !published &&
		                      !physical->enforcer && !query.memo.GetChildGroups(physical_expression).empty();
		const bool repeated = reusable && !templates.try_emplace(physical_expression.index).second;
		const auto registrations = recipes.RegistrationCount();
		if (repeated) {
			auto &cached = templates.at(physical_expression.index);
			if (cached &&
			    cached->Matches(version, query.statistics.GetVersion(), required, environment, cursor->stage)) {
				work.Step();
				result.candidates = cached->candidates;
				return result;
			}
		}
		if (published) {
			const auto &stages = published->snapshot->stages;
			if (stages && !stages->count(cursor ? cursor->stage : 0)) {
				return result;
			}
			InputLayout temporary;
			candidate = PreparePublication(*physical, work, progress ? progress->request.slots : temporary, required);
		} else if (!physical || physical->enforcer) {
			if (physical && (!physical->op || !physical->op->EnforcedOrder() || !(physical->order == required.order))) {
				throw InternalException("Foreign native enforcer template");
			}
			candidate = Sort(group, required, environment, work, progress ? &progress->enforcement : nullptr);
			if (candidate && physical) {
				if (!candidate->op->Matches(*physical->op)) {
					throw InternalException("Foreign native order definition");
				}
				candidate->op = physical->op;
			}
		} else {
			candidate = Build(*physical, query.memo.GetChildGroups(physical_expression), required, environment, work,
			                  progress ? &progress->request : nullptr);
		}
		if (candidate) {
			if (physical) {
				if (candidate->enforcer != physical->enforcer ||
				    candidate->physical_operator != physical->implementation ||
				    candidate->children != query.memo.GetChildGroups(physical_expression)) {
					throw InternalException("Native recipe differs from its implementation template");
				}
				candidate->physical_expression = physical_expression;
			}
			result.candidates.push_back(std::move(*candidate));
		}
		if (repeated && registrations == recipes.RegistrationCount()) {
			templates.at(physical_expression.index) = make_uniq<PreparedTemplate>(PreparedTemplate {
			    version, query.statistics.GetVersion(), required, environment, result.candidates, cursor->stage});
		}
	} catch (const NativeCandidateBudgetExhausted &) {
		if (resumable) {
			if (!saved) {
				saved = make_uniq<Preparation>(std::move(*scratch));
				saved->group = group;
				saved->version = version;
				saved->physical = physical_expression;
				saved->budget = budget;
				saved->required = required;
				saved->environment = environment;
			}
			saved->validated = validated;
			cursor->progress = std::move(saved);
		}
		result.complete = false;
	}
	return result;
}

} // namespace cbo
} // namespace duckdb
