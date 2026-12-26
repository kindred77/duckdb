#include "candidate_preparation.hpp"

namespace duckdb {
namespace cbo {

SearchCandidate CandidatePreparation::CompleteCandidate(PendingRecipe &&completion,
                                                        NativePhysicalImplementation implementation,
                                                        const RequiredProperties &required,
                                                        const SearchEnvironment &environment, NativeCandidateWork &work,
                                                        optional_ptr<unique_ptr<PendingRecipe>> pending,
                                                        optional_ptr<Memo::SlotMappingProgress> walk) {
	try {
		return CompleteCandidate(completion, implementation, required, environment, work, walk);
	} catch (const NativeCandidateBudgetExhausted &) {
		if (pending) {
			*pending = make_uniq<PendingRecipe>(std::move(completion));
		}
		throw;
	}
}

SearchCandidate CandidatePreparation::CompleteCandidate(PendingRecipe &cursor,
                                                        NativePhysicalImplementation implementation,
                                                        const RequiredProperties &required,
                                                        const SearchEnvironment &environment, NativeCandidateWork &work,
                                                        optional_ptr<Memo::SlotMappingProgress> walk) {
	auto &result = cursor.candidate;
	const auto expression = result.expression;
	if (!result.parameters) {
		BindNativeParameters(result,
		                     recipes.Register(expression, implementation,
		                                      result.enforcer ? required.order : OrderSpec(), cursor.estimated_rows,
		                                      work, std::move(cursor.program), result.op, cursor.registration));
	}
	if (!cursor.cost_ready) {
		cost.FinalizePlanCost(result, implementation, double(cursor.expression_count), environment, work,
		                      cursor.pricing);
		cursor.cost_ready = true;
	}
	// All earlier mappings are complete. Reuse the walk for the reverse statistics coordinates.
	inputs.PrepareStatisticsRequests(result, work, walk);
	result.complete_for_template = !result.enforcer && !HasSourceRequest(required) && result.op->ReusesSeed();
	result.executable = true;
	return std::move(result);
}

} // namespace cbo
} // namespace duckdb
