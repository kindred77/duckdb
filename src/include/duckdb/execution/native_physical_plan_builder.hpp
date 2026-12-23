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
namespace cbo {
class PhysicalExpression;
}
class ClientContext;
class LogicalDependencyList;
class PhysicalOperator;
class PhysicalPlan;
class PhysicalPlanGenerator;
class NativeWindowRecipe;
class NativeSampleRecipe;
class NativeAsOfLoopPlan;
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
	idx_t direct_grouped_consumers;
	optional<OrderPreservationType> producer_source_order;
	optional<bool> producer_batch_index;

	static shared_ptr<const NativeCTEParameters>
	Freeze(ClientContext &context, vector<LogicalType> producer_types, CTEMaterialize materialize,
	       optional<OrderPreservationType> producer_source_order = nullopt,
	       optional<bool> producer_batch_index = nullopt,
	       CTEExecutionPolicy execution_policy = CTEExecutionPolicy::ADAPTIVE, idx_t direct_grouped_consumers = 0);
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
	EXPRESSION_SCAN,
	LOOKUP_TABLE_SCAN,
	PIECEWISE_MERGE_JOIN,
	IE_JOIN,
	BLOCKWISE_NL_JOIN,
	POSITIONAL_SCAN,
	POSITIONAL_JOIN,
	ASOF_JOIN,
	ASOF_LOOP_JOIN,
	DELIM_HASH_JOIN,
	DELIM_SCAN,
	RECURSIVE_UNION_ALL,
	RECURSIVE_UNION,
	PIVOT,
	SECURE_VIEW,
	COPY_TO_FILE,
	INSERT,
	CREATE_TABLE_AS,
	UPDATE,
	DELETE_OPERATOR,
	MERGE_INTO,
	CREATE_TYPE,
	EXPORT_DATABASE,
	VACUUM,
	SET_VARIABLE,
	RECURSIVE_KEY_JOIN,
	PUBLISHED,
};

//! Constructs an already selected graph using the native planner's arena and lifecycle.
class NativePhysicalPlanBuilder {
	friend class CBOPlanTranslator;

public:
	static bool HasValidDelimScopes(ClientContext &context, const LogicalOperator &root);
	static bool IsSupported(const LogicalOperator &op, NativePhysicalImplementation implementation, idx_t child_count);
	static unique_ptr<PhysicalPlan> Plan(ClientContext &context, unique_ptr<cbo::PhysicalExpression> selected,
	                                     optional_ptr<LogicalDependencyList> dependencies = nullptr);

private:
	static unique_ptr<PhysicalPlan> Finish(PhysicalPlanGenerator &generator, PhysicalOperator &root, idx_t cardinality);
	static PhysicalOperator &CreateSelectedPlan(PhysicalPlanGenerator &generator, cbo::PhysicalExpression &node);
	static PhysicalOperator &CreateSelectedPlanInternal(PhysicalPlanGenerator &generator,
	                                                    cbo::PhysicalExpression &node);
	static PhysicalOperator &EmitStagedFilter(PhysicalPlanGenerator &generator, LogicalOperator &filter,
	                                          LogicalGet &get, const TableScanPlan &program);
	static PhysicalOperator &BuildSelectedJoin(PhysicalPlanGenerator &generator, LogicalComparisonJoin &join,
	                                           NativePhysicalImplementation implementation, PhysicalOperator &left,
	                                           PhysicalOperator &right);
	static PhysicalOperator &BuildSelectedAggregate(PhysicalPlanGenerator &generator, LogicalAggregate &aggregate,
	                                                NativePhysicalImplementation implementation,
	                                                PhysicalOperator &child,
	                                                optional_ptr<const NativeLimitedDistinctPlan> limited = nullptr,
	                                                vector<idx_t> required_bits = {});
};
} // namespace duckdb
