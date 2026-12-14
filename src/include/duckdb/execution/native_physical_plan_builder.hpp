//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/native_physical_plan_builder.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/enums/cte_materialize.hpp"
#include "duckdb/common/enums/cte_execution_policy.hpp"
#include "duckdb/common/enums/order_preservation_type.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/planner/logical_operator.hpp"

namespace duckdb {
class NativeLimitedDistinctPlan;
struct NativeSelectedPhysicalNode;
class ClientContext;
class LogicalDependencyList;
class PhysicalOperator;
class PhysicalPlan;
class PhysicalPlanGenerator;
class NativeWindowRecipe;
class NativeSampleRecipe;
class NativeTopNRecipe;
class NativeTopKeyRecipe;
class TableScanPlan;
class NativeTableInOutInputPlan;
class LogicalMaterializedCTE;
class LogicalComparisonJoin;
class LogicalAggregate;

//! Frozen CTE execution policy and constructor assumptions.
struct NativeCTEParameters {
	idx_t threads;
	bool preserve_insertion_order;
	vector<LogicalType> producer_types;
	CTEMaterialize materialize;
	CTEExecutionPolicy execution_policy;
	optional<OrderPreservationType> producer_source_order;
	optional<bool> producer_batch_index;

	static shared_ptr<const NativeCTEParameters>
	Freeze(ClientContext &context, vector<LogicalType> producer_types, CTEMaterialize materialize,
	       optional<OrderPreservationType> producer_source_order = nullopt,
	       optional<bool> producer_batch_index = nullopt,
	       CTEExecutionPolicy execution_policy = CTEExecutionPolicy::ADAPTIVE);
	void Validate(ClientContext &context, const LogicalMaterializedCTE &op) const;
	void ValidateProducer(PhysicalOperator &producer) const;
};

enum class NativePhysicalImplementation : uint8_t {
	TABLE_SCAN,
	DUMMY_SCAN,
	FILTER,
	PROJECTION,
	HASH_JOIN,
	NESTED_LOOP_JOIN,
	HASH_AGGREGATE,
	PERFECT_HASH_AGGREGATE,
	PARTITIONED_AGGREGATE,
	UNGROUPED_AGGREGATE,
	ORDER,
	EXPLAIN,
	PREPARE,
	COLUMN_DATA_SCAN,
	STREAMING_LIMIT,
	TOP_N,
	CROSS_PRODUCT,
	EMPTY_RESULT,
	UNNEST,
	UNION_ALL,
	UNION_DISTINCT,
	EXCEPT_ALL,
	EXCEPT_DISTINCT,
	INTERSECT_ALL,
	INTERSECT_DISTINCT,
	WINDOW,
	SAMPLE,
	SAMPLE_SCAN,
	TOP_KEY_FILTER,
	MATERIALIZED_CTE,
	STAGED_TABLE_SCAN,
	STAGED_FILTER,
	TABLE_IN_OUT,
	LIMITED_DISTINCT,
};

struct NativePhysicalPlanRecipe {
	vector<idx_t> path;
	NativePhysicalImplementation implementation;
	bool single_source = false;
	shared_ptr<const NativeWindowRecipe> window_program;
	shared_ptr<const NativeSampleRecipe> sample_program;
	shared_ptr<const NativeTopNRecipe> top_n_program;
	shared_ptr<const NativeTopKeyRecipe> top_key_program;
	shared_ptr<const NativeCTEParameters> cte_parameters;
	shared_ptr<const TableScanPlan> scan_program;
	shared_ptr<const NativeTableInOutInputPlan> table_in_out_program;
	shared_ptr<const NativeLimitedDistinctPlan> limited_distinct_program;
};

//! Constructs an already selected graph using the native planner's arena and lifecycle.
class NativePhysicalPlanBuilder {
	friend class PhysicalPlanGenerator;

public:
	static bool IsSupported(const LogicalOperator &op, NativePhysicalImplementation implementation, idx_t child_count);
	static unique_ptr<PhysicalPlan> Plan(ClientContext &context, unique_ptr<LogicalOperator> logical,
	                                     const vector<NativePhysicalPlanRecipe> &recipes,
	                                     optional_ptr<LogicalDependencyList> dependencies = nullptr);
	static unique_ptr<PhysicalPlan> Plan(ClientContext &context, unique_ptr<NativeSelectedPhysicalNode> selected,
	                                     optional_ptr<LogicalDependencyList> dependencies = nullptr);

private:
	reference_map_t<LogicalOperator, NativePhysicalImplementation> implementations;
	reference_set_t<LogicalOperator> single_sources;
	reference_map_t<LogicalOperator, shared_ptr<const NativeWindowRecipe>> window_programs;
	reference_map_t<LogicalOperator, shared_ptr<const NativeSampleRecipe>> sample_programs;
	reference_map_t<LogicalOperator, shared_ptr<const NativeTopNRecipe>> top_n_programs;
	reference_map_t<LogicalOperator, shared_ptr<const NativeTopKeyRecipe>> top_key_programs;
	reference_map_t<LogicalOperator, shared_ptr<const NativeCTEParameters>> cte_parameters;
	reference_map_t<LogicalOperator, shared_ptr<const TableScanPlan>> scan_programs;
	reference_map_t<LogicalOperator, shared_ptr<const NativeTableInOutInputPlan>> table_in_out_programs;
	reference_map_t<LogicalOperator, shared_ptr<const NativeLimitedDistinctPlan>> limited_distinct_programs;

private:
	void Validate(ClientContext &context, LogicalOperator &logical, const vector<NativePhysicalPlanRecipe> &recipes);
	static PhysicalOperator &CreateSelectedPlan(PhysicalPlanGenerator &generator, NativeSelectedPhysicalNode &node);
	static PhysicalOperator &CreateSelectedPlanInternal(PhysicalPlanGenerator &generator,
	                                                    NativeSelectedPhysicalNode &node);
	static PhysicalOperator &EmitStagedFilter(PhysicalPlanGenerator &generator, LogicalOperator &filter,
	                                          LogicalGet &get, const TableScanPlan &program);
	static PhysicalOperator &BuildSelectedJoin(PhysicalPlanGenerator &generator, LogicalComparisonJoin &join,
	                                           NativePhysicalImplementation implementation, PhysicalOperator &left,
	                                           PhysicalOperator &right);
	static PhysicalOperator &BuildSelectedAggregate(PhysicalPlanGenerator &generator, LogicalAggregate &aggregate,
	                                                NativePhysicalImplementation implementation,
	                                                PhysicalOperator &child,
	                                                optional_ptr<const NativeLimitedDistinctPlan> limited = nullptr);
	PhysicalOperator &CreatePlan(PhysicalPlanGenerator &generator, LogicalOperator &op) const;
	PhysicalOperator &CreatePlanInternal(PhysicalPlanGenerator &generator, LogicalOperator &op) const;
};
} // namespace duckdb
