#pragma once

#include "duckdb/optimizer/cbo/physical_candidate.hpp"

namespace duckdb {
class Binder;

struct NativeSelectedPlan {
	unique_ptr<LogicalOperator> logical;
	vector<NativePhysicalPlanRecipe> recipes;
	idx_t unordered_offset_warnings = 0;
};

//! Owned physical node before native column binding.
struct NativeSelectedPhysicalNode {
	NativePhysicalImplementation implementation;
	PhysicalOperatorId physical_operator;
	unique_ptr<LogicalOperator> local_operator;
	vector<unique_ptr<NativeSelectedPhysicalNode>> children;
	vector<BoundOrderByNode> enforced_keys;
	shared_ptr<const TableScanPlan> scan_program;
	vector<ColumnBinding> output_bindings;
	vector<LogicalType> output_types;
	//! Query-local provenance for diagnostics.
	idx_t source_stage;
	idx_t source_cost_context;
	idx_t estimated_cardinality;
	double selected_cost;
	bool enforcer;
};

//! Materializes one fixed selection for logical inspection or native physical construction.
class NativePlanSelection {
public:
	static unique_ptr<NativeSelectedPhysicalNode> ExtractPhysicalTree(const Memo &memo, GroupId root,
	                                                                  const CostContext &selected,
	                                                                  const NativePhysicalCandidateProvider &provider,
	                                                                  SearchBudget &budget);

	static NativeSelectedPlan Extract(const Memo &memo, GroupId root, const CostContext &selected,
	                                  const NativePhysicalCandidateProvider &provider, SearchBudget &budget,
	                                  Binder &binder);
};
} // namespace duckdb
