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
	TABLE_SCAN = 0,
	DUMMY_SCAN = 2,
	FILTER = 4,
	PROJECTION = 6,
	HASH_JOIN = 8,
	NESTED_LOOP_JOIN = 10,
	HASH_AGGREGATE = 12,
	PERFECT_HASH_AGGREGATE = 14,
	PARTITIONED_AGGREGATE = 16,
	UNGROUPED_AGGREGATE = 18,
	ORDER = 20,
	EXPLAIN = 22,
	PREPARE = 24,
	COLUMN_DATA_SCAN = 26,
	STREAMING_LIMIT = 28,
	TOP_N = 30,
	CROSS_PRODUCT = 32,
	EMPTY_RESULT = 34,
	UNNEST = 36,
	UNION_ALL = 38,
	UNION_DISTINCT = 40,
	EXCEPT_ALL = 42,
	EXCEPT_DISTINCT = 44,
	INTERSECT_ALL = 46,
	INTERSECT_DISTINCT = 48,
	WINDOW = 50,
	SAMPLE = 52,
	SAMPLE_SCAN = 54,
	TOP_KEY_FILTER = 56,
	MATERIALIZED_CTE = 58,
	STAGED_TABLE_SCAN = 60,
	STAGED_FILTER = 62,
	TABLE_IN_OUT = 64,
	LIMITED_DISTINCT = 66,
	EXPRESSION_SCAN = 68,
	LOOKUP_TABLE_SCAN = 70,
	PIECEWISE_MERGE_JOIN = 72,
	IE_JOIN = 74,
	BLOCKWISE_NL_JOIN = 76,
	POSITIONAL_SCAN = 78,
	POSITIONAL_JOIN = 80,
	ASOF_JOIN = 82,
	ASOF_LOOP_JOIN = 84,
	DELIM_HASH_JOIN = 86,
	DELIM_SCAN = 88,
	RECURSIVE_UNION_ALL = 90,
	RECURSIVE_UNION = 92,
	PIVOT = 94,
	SECURE_VIEW = 96,
	COPY_TO_FILE = 98,
	INSERT = 100,
	CREATE_TABLE_AS = 102,
	UPDATE = 104,
	DELETE_OPERATOR = 106,
	MERGE_INTO = 108,
	CREATE_TYPE = 110,
	EXPORT_DATABASE = 112,
	VACUUM = 114,
	SET_VARIABLE = 116,
	RECURSIVE_KEY_JOIN = 118,
	PUBLISHED = 120,
};

class NativeAdmission {
public:
	static bool HasValidDelimScopes(ClientContext &context, const LogicalOperator &root);
	static bool IsSupported(const LogicalOperator &op, NativePhysicalImplementation implementation, idx_t child_count);
	static const char *Rejection(const LogicalOperator &op, NativePhysicalImplementation implementation,
	                             idx_t child_count);
};
} // namespace duckdb
