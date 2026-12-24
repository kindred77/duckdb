#pragma once
#include "../cost/order_cost.hpp"
#include "recipe_builder.hpp"

namespace duckdb {
namespace cbo {

struct EnforcementProgress {
	OrderEnforcement sort;
	unique_ptr<PendingRecipe> completion;
	Memo::SlotMappingProgress walk;
};

struct OrderEnforcer {
	SearchSnapshot &query;
	InputRequirements &inputs;
	RecipeBuilder &builder;
	optional<SearchCandidate> Sort(GroupId group, const RequiredProperties &required,
	                               const SearchEnvironment &environment, NativeCandidateWork &work,
	                               optional_ptr<EnforcementProgress> resume = nullptr);
};

} // namespace cbo
} // namespace duckdb
