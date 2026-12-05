#pragma once

#include "duckdb/optimizer/cbo/physical_candidate.hpp"

namespace duckdb {
class Binder;

struct NativeSelectedPlan {
	unique_ptr<LogicalOperator> logical;
	vector<NativePhysicalPlanRecipe> recipes;
};

//! Materializes one fixed selection for logical inspection or native physical construction.
class NativePlanSelection {
public:
	static NativeSelectedPlan Extract(const Memo &memo, GroupId root, const BestPlan &selected,
	                                  const NativePhysicalCandidateProvider &provider, SearchBudget &budget,
	                                  Binder &binder);
};
} // namespace duckdb
