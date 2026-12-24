#pragma once
#include "../engine/recipe_catalog.hpp"
#include "duckdb/optimizer/cbo/cost/cost_preparation.hpp"

namespace duckdb {
namespace cbo {

struct SelectedCost {
	SearchSnapshot &query;
	RecipeCatalog &recipes;
	void FinalizePlanCost(SearchCandidate &candidate, NativePhysicalImplementation implementation,
	                      double expression_work, const SearchEnvironment &environment, NativeCandidateWork &work,
	                      shared_ptr<const cbo::CostProgram> pricing = nullptr);
};

} // namespace cbo
} // namespace duckdb
