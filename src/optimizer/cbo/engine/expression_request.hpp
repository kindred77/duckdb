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
	optional<SearchCandidate> Build(const PhysicalExpressionDescriptor &physical, const vector<GroupId> &children,
	                                const RequiredProperties &required, const SearchEnvironment &environment,
	                                NativeCandidateWork &work, optional_ptr<RequestProgress> resume = nullptr);
};

} // namespace cbo
} // namespace duckdb
