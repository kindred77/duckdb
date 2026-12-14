#pragma once

#include "duckdb/optimizer/cbo/physical_candidate.hpp"

#include <functional>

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
	shared_ptr<const NativeCTEParameters> cte_parameters;
	vector<ColumnBinding> output_bindings;
	vector<LogicalType> output_types;
	vector<ColumnBinding> bound_outputs;
	vector<idx_t> output_positions;
	bool single_source;
	bool layout = false;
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
	                                                                  SearchBudget &budget,
	                                                                  optional_ptr<Binder> binder = nullptr);

	//! Consume the node-local semantics as an ordinary logical tree for inspection.
	static unique_ptr<LogicalOperator> ConsumeLogicalTree(unique_ptr<NativeSelectedPhysicalNode> root,
	                                                      const std::function<void()> &checkpoint);
	//! Run a native whole-tree operation that preserves each node and child slot.
	static unique_ptr<NativeSelectedPhysicalNode> WithLogicalView(unique_ptr<NativeSelectedPhysicalNode> root,
	                                                              const std::function<void(LogicalOperator &)> &inspect,
	                                                              const std::function<void()> &checkpoint);
	static NativeSelectedPlan Extract(const Memo &memo, GroupId root, const CostContext &selected,
	                                  const NativePhysicalCandidateProvider &provider, SearchBudget &budget,
	                                  Binder &binder);
};
} // namespace duckdb
