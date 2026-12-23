#pragma once
#include "recipe_builder.hpp"
#include "request_properties.hpp"

namespace duckdb {
namespace cbo {

struct ExpressionRequest {
	SearchSnapshot &query;
	InputRequirements &inputs;
	RequestProperties &properties_task;
	RecipeBuilder &builder;
	CostRelation EstimateRelation(const NativeStatisticsEstimate &estimate);
	CostRelation RepresentativeRelation(GroupId group);
	optional<SearchCandidate> Build(GroupExpressionId expression, NativePhysicalImplementation implementation,
	                                const RequiredProperties &required, const SearchEnvironment &environment,
	                                NativeCandidateWork &work,
	                                PhysicalOperatorId requested_family = PhysicalOperatorId(),
	                                optional_ptr<RequestProgress> resume = nullptr,
	                                GroupExpressionId physical = GroupExpressionId());
};

} // namespace cbo
} // namespace duckdb
