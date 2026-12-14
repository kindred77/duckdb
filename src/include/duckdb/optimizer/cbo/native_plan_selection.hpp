#pragma once

#include "duckdb/optimizer/cbo/physical_candidate.hpp"

#include <functional>
#include <variant>

namespace duckdb {
class Binder;

struct NativeSelectedPlan {
	unique_ptr<LogicalOperator> logical;
	vector<NativePhysicalPlanRecipe> recipes;
	idx_t unordered_offset_warnings = 0;
};

using NativeSelectedProgram =
    std::variant<std::monostate, shared_ptr<const TableScanPlan>, shared_ptr<const NativeCTEParameters>,
                 shared_ptr<const NativeWindowRecipe>, shared_ptr<const NativeSampleRecipe>,
                 shared_ptr<const NativeTableInOutInputPlan>, shared_ptr<const NativeLimitedDistinctPlan>,
                 shared_ptr<const NativeTopNRecipe>, shared_ptr<const NativeTopKeyRecipe>>;

//! Owned physical node with resolved native bindings when extracted with a binder.
struct NativeSelectedPhysicalNode {
	NativePhysicalImplementation implementation;
	PhysicalOperatorId physical_operator;
	unique_ptr<LogicalOperator> local_operator;
	vector<unique_ptr<NativeSelectedPhysicalNode>> children;
	vector<BoundOrderByNode> enforced_keys;
	NativeSelectedProgram program;
	vector<ColumnBinding> output_bindings;
	vector<LogicalType> output_types;
	vector<ColumnBinding> bound_outputs;
	vector<idx_t> output_positions;
	bool single_source;
	bool layout = false;
	bool warn_unordered_offset = false;
	//! Derived from the complete native subtree before execution construction consumes expressions.
	bool repeatable = false;
	bool subtree_has_side_effects = false;
	bool explain_single_plan = false;
	//! Query-local provenance for diagnostics.
	idx_t source_stage;
	idx_t source_cost_context;
	idx_t estimated_cardinality;
	double selected_cost;
	bool enforcer;
};

//! An owned statement selection and any warnings to emit on an early result.
struct NativePhysicalSelection {
	unique_ptr<NativeSelectedPhysicalNode> root;
	idx_t unordered_offset_warnings = 0;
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
	//! Prepare an assembled subtree while its selected root is still owned.
	static unique_ptr<NativeSelectedPhysicalNode>
	WithLogicalView(unique_ptr<NativeSelectedPhysicalNode> root,
	                const std::function<void(NativeSelectedPhysicalNode &, LogicalOperator &)> &inspect,
	                const std::function<void()> &checkpoint);
	static NativeSelectedPlan Extract(const Memo &memo, GroupId root, const CostContext &selected,
	                                  const NativePhysicalCandidateProvider &provider, SearchBudget &budget,
	                                  Binder &binder);
};
} // namespace duckdb
