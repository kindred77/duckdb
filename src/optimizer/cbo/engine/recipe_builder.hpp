#pragma once
#include "../cost/selected_cost.hpp"
#include "input_requirements.hpp"

namespace duckdb {
namespace cbo {

struct RecipeBuilder {
	RecipeCatalog &recipes;
	SelectedCost &cost;
	InputRequirements &inputs;
	SearchCandidate CompleteCandidate(PendingRecipe &&completion, NativePhysicalImplementation implementation,
	                                  const RequiredProperties &required, const SearchEnvironment &environment,
	                                  NativeCandidateWork &work, optional_ptr<unique_ptr<PendingRecipe>> pending,
	                                  optional_ptr<Memo::SlotMappingProgress> walk);
	SearchCandidate CompleteCandidate(PendingRecipe &cursor, NativePhysicalImplementation implementation,
	                                  const RequiredProperties &required, const SearchEnvironment &environment,
	                                  NativeCandidateWork &work, optional_ptr<Memo::SlotMappingProgress> walk);
};

} // namespace cbo
} // namespace duckdb
