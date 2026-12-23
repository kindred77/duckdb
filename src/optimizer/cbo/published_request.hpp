#pragma once
#include "input_requirements.hpp"

namespace duckdb {
namespace cbo {

struct PublishedRequest {
	SearchSnapshot &query;
	InputRequirements &requirements;
	RecipeCatalog &recipes;
	SearchCandidate PreparePublication(const PhysicalExpressionDescriptor &descriptor, NativeCandidateWork &work,
	                                   InputLayout &layout, const RequiredProperties &required);
};

} // namespace cbo
} // namespace duckdb
