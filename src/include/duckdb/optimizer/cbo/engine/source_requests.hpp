#pragma once
#include "duckdb/optimizer/cbo/cost/cost_preparation.hpp"

namespace duckdb {
namespace cbo {

PhysicalSourceCapabilities DescribeSources(const cbo::PhysicalOperator &definition,
                                           const vector<PhysicalSourceCapabilities> &children);
struct SourceRequests {
	using Refine = std::function<void(idx_t, const RequiredProperties &, RequiredProperties &)>;
	struct Alternative {
		PhysicalOperatorId family;
		Refine refine;
	};
	GroupExpressionId expression;
	const RequiredProperties &required;
	const SearchEnvironment &environment;
	NativeCandidateWork &work;
	CostMetadata &metadata;
	bool preserve_insertion_order;
	idx_t &descriptors;
	idx_t width;
	vector<Alternative> alternatives;

	void Add(Refine refine = {}, PhysicalOperatorId family = PhysicalOperatorId()) {
		work.Step();
		if (width > 100000 - descriptors) {
			throw InvalidInputException("Native source request alternatives exceed their limit");
		}
		descriptors += width;
		alternatives.push_back({family, std::move(refine)});
	}
	bool Satisfies(PhysicalSourceCapabilities capabilities, bool single) const;
	static void Forward(idx_t slot, const RequiredProperties &parent, RequiredProperties &child);
};
} // namespace cbo
} // namespace duckdb
