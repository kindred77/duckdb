#pragma once
#include "recipe_catalog.hpp"

namespace duckdb {
namespace cbo {

PhysicalSourceCapabilities DescribeSelectedSources(SearchSnapshot &query, const RecipeCatalog &recipes,
                                                   const CostContext &input, SearchBudget &budget, bool initial);

} // namespace cbo
} // namespace duckdb
