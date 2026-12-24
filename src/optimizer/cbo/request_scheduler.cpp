#include "request_scheduler.hpp"
#include "duckdb/optimizer/cbo/operators/published.hpp"

namespace duckdb {
namespace cbo {

SearchCandidateBatch RequestScheduler::Prepare(GroupId group, GroupExpressionId physical_expression,
                                               const RequiredProperties &required, const SearchEnvironment &environment,
                                               SearchBudget &budget, optional_ptr<RequestCursor> cursor) {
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

		if (physical && physical->op && physical->op->TryCast<cbo::PublishedOperator>()) {
			const auto &published_op = *physical->op->TryCast<cbo::PublishedOperator>();
			const auto &stages = published_op.snapshot->stages;
			if (stages && !stages->count(cursor ? cursor->stage : 0)) {
				return result;
			}
			InputLayout temporary;
			candidate =
			    published.PreparePublication(*physical, work, progress ? progress->request.slots : temporary, required);
		} else if (!physical || physical->enforcer) {
			if (physical && (!physical->op || !physical->op->EnforcedOrder() || !(physical->order == required.order))) {
				throw InternalException("Foreign native enforcer template");
			}
			candidate = enforcer.Sort(group, required, environment, work, progress ? &progress->enforcement : nullptr);
			if (candidate && physical) {
				if (!candidate->op->Matches(*physical->op)) {
					throw InternalException("Foreign native order definition");
				}
				candidate->op = physical->op;
			}
		} else {
			auto expression = physical->origin;
			auto rule = query.registry.FindImplementation(physical->implementation);
			if (!rule || !rule->native) {
				throw InternalException("Foreign native implementation template");
			}
			auto implementation = *rule->native;
			auto alternatives = rules.Implementations(expression, work);
			if (std::find(alternatives.begin(), alternatives.end(), implementation) == alternatives.end()) {
				throw InternalException("Foreign native implementation template");
			}
			candidate =
			    expressions.Build(expression, implementation, required, environment, work, physical->implementation,
			                      progress ? &progress->request : nullptr, physical_expression);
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
