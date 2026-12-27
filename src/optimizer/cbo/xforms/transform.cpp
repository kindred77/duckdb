#include "duckdb/optimizer/cbo/xforms/transform.hpp"
#include "duckdb/common/exception.hpp"

namespace duckdb {
namespace cbo {

void TransformSet::Union(const TransformSet &other) {
	if (words.size() < other.words.size()) {
		words.resize(other.words.size());
	}
	for (idx_t i = 0; i < other.words.size(); i++) {
		words[i] |= other.words[i];
	}
}

void TransformSet::Intersect(const TransformSet &other) {
	if (words.size() > other.words.size()) {
		words.resize(other.words.size());
	}
	for (idx_t i = 0; i < words.size(); i++) {
		words[i] &= other.words[i];
	}
}

TransformId BuiltinTransform(const string &name, TransformKind kind) {
	static constexpr const char *names[] = {
	    "native_row_number_scan",
	    "single_side_aggregate_pushdown",
	    "native_aggregate_functions",
	    "native_distinct_aggregate_stages",
	    "native_aggregate_input_functions",
	    "native_common_aggregate",
	    "native_aggregate_statistics",
	    "native_unused_aggregate",
	    "self_join_aggregate",
	    "filtered_self_join_aggregate",
	    "aggregate_reuse",
	    "materialized_aggregate_reuse",
	    "scalar_aggregate_merge",
	    "remove_fixed_domain",
	    "native_grouping_sets",
	    "shared_window_aggregate",
	    "conditional_join_aggregate_filter",
	    "double_eager_aggregate_pushdown",
	    "except_all_to_aggregate",
	    "intersect_all_to_aggregate",
	    "native_join_graph_alternatives",
	    "disjunctive_join_to_shared_branches",
	    "eliminate_redundant_delim_scans",
	    "empty_result_COMPARISON_JOIN_left",
	    "empty_result_COMPARISON_JOIN_right",
	    "empty_result_ANY_JOIN_left",
	    "empty_result_ANY_JOIN_right",
	    "empty_result_CROSS_PRODUCT_left",
	    "empty_result_CROSS_PRODUCT_right",
	    "join_to_semi_COMPARISON_JOIN",
	    "join_to_semi_ANY_JOIN",
	    "join_to_semi_CROSS_PRODUCT",
	    "filter_in_list",
	    "project_in_list",
	    "push_join_below_left_window",
	    "push_join_below_right_window",
	    "filter_mark_join",
	    "fixed_domain_left",
	    "fixed_domain_right",
	    "runtime_domain_left",
	    "runtime_domain_right",
	    "comparison_join_build_side",
	    "lower_join_projection",
	    "lift_left_projection",
	    "lift_right_projection",
	    "limit_order_to_top_n",
	    "group_by_top_key",
	    "grouped_limit_to_top_key",
	    "limit_through_projection",
	    "late_fetch_top_n",
	    "late_fetch_limit",
	    "scan_filter_pushdown",
	    "scan_statistics_empty",
	    "native_relation_filter_pushdown",
	    "native_filter_output_columns",
	    "compressed_materialization_ORDER_BY",
	    "compressed_materialization_AGGREGATE",
	    "compressed_materialization_COMPARISON_JOIN",
	    "native_order_range_split",
	    "native_aggregate_range_split",
	    "native_window_range_split",
	    "native_cse_PROJECTION",
	    "native_cse_AGGREGATE",
	    "inline_empty_cte",
	    "inline_single_cte",
	    "restrict_cte",
	    "filter_conversion_PROJECTION",
	    "filter_conversion_AGGREGATE",
	    "common_subplan_aggregate",
	    "common_subplan_aggregate_inputs",
	    "GetToScan",
	    "FilterToFilter",
	    "ProjectToProjection",
	    "ComparisonToHashJoin",
	    "ComparisonToNestedLoopJoin",
	    "CTEToAdaptive",
	    "CTEToMaterialized",
	    "RecursiveToUnionAll",
	    "RecursiveToUnion",
	    "DelimToHash",
	    "DelimGetToScan",
	    "ComparisonToPiecewiseMerge",
	    "ComparisonToIEJoin",
	    "JoinToBlockwise",
	    "ComparisonToRecursiveKey",
	    "AsOfToSorted",
	    "AsOfToLoop",
	    "PositionalToScan",
	    "PositionalToJoin",
	    "CrossToProduct",
	    "AggregateToLimitedDistinct",
	    "AggregateToHashAggregate",
	    "AggregateToUngroupedAggregate",
	    "AggregateToPerfectHashAggregate",
	    "AggregateToPartitionedAggregate",
	    "UnionToAll",
	    "UnionToDistinct",
	    "ExceptToAll",
	    "ExceptToDistinct",
	    "IntersectToAll",
	    "IntersectToDistinct",
	    "GetToStagedScan",
	    "GetToLookupScan",
	    "DummyScanToDummyScan",
	    "EmptyResultToEmptyResult",
	    "FilterToStagedFilter",
	    "OrderToOrder",
	    "TopNToTopN",
	    "TopKeyFilterToTopKeyFilter",
	    "LimitToStreamingLimit",
	    "ColumnDataToScan",
	    "SampleToScan",
	    nullptr,
	    "SampleToOperator",
	    nullptr,
	    "WindowToWindow",
	    "GetToTableInOut",
	    "PivotToPivot",
	    "SecureViewToSecureView",
	    "UnnestToUnnest",
	    "ExpressionGetToRuntimeValues",
	    "reverse_top_n",
	    "bound_top_n",
	    "TopNToBucketTopN",
	    "composite_window_top_n",
	    "grouped_join_layout",
	    "fold_projected_case_encoding",
	};
	static_assert(sizeof(names) / sizeof(names[0]) == idx_t(TransformId::BUILTIN_COUNT), "Incomplete transform names");
	for (idx_t i = 0; i < idx_t(TransformId::BUILTIN_COUNT); i++) {
		const bool implementation =
		    (i >= idx_t(TransformId::GET_TO_SCAN) && i <= idx_t(TransformId::EXPRESSION_GET_TO_RUNTIME_VALUES)) ||
		    i == idx_t(TransformId::TOP_N_TO_BUCKET_TOP_N);
		if (implementation == (kind == TransformKind::IMPLEMENT) && names[i] && name == names[i]) {
			return TransformId(i);
		}
	}
	throw InternalException("Unrecognized built-in transform %s", name);
}

TransformSet LogicalCandidates(LogicalOperatorType root) {
	TransformSet result;
	switch (root) {
	case LogicalOperatorType::LOGICAL_PROJECTION:
		result.Include(TransformId::NATIVE_COMMON_AGGREGATE);
		result.Include(TransformId::NATIVE_UNUSED_AGGREGATE);
		result.Include(TransformId::PROJECT_IN_LIST);
		result.Include(TransformId::FOLD_PROJECTED_CASE_ENCODING);
		result.Include(TransformId::LOWER_JOIN_PROJECTION);
		result.Include(TransformId::NATIVE_RELATION_FILTER_PUSHDOWN);
		result.Include(TransformId::NATIVE_FILTER_OUTPUT_COLUMNS);
		result.Include(TransformId::NATIVE_CSE_PROJECTION);
		result.Include(TransformId::FILTER_CONVERSION_PROJECTION);
		result.Include(TransformId::PROJECT_TO_PROJECTION);
		break;
	case LogicalOperatorType::LOGICAL_FILTER:
		result.Include(TransformId::COMPOSITE_WINDOW_TOP_N);
		result.Include(TransformId::FILTER_IN_LIST);
		result.Include(TransformId::FILTER_MARK_JOIN);
		result.Include(TransformId::SCAN_FILTER_PUSHDOWN);
		result.Include(TransformId::NATIVE_RELATION_FILTER_PUSHDOWN);
		result.Include(TransformId::FILTER_TO_FILTER);
		result.Include(TransformId::FILTER_TO_STAGED_FILTER);
		break;
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		result.Include(TransformId::SINGLE_SIDE_AGGREGATE_PUSHDOWN);
		result.Include(TransformId::GROUPED_JOIN_LAYOUT);
		result.Include(TransformId::NATIVE_AGGREGATE_FUNCTIONS);
		result.Include(TransformId::NATIVE_DISTINCT_AGGREGATE_STAGES);
		result.Include(TransformId::NATIVE_AGGREGATE_INPUT_FUNCTIONS);
		result.Include(TransformId::NATIVE_AGGREGATE_STATISTICS);
		result.Include(TransformId::SELF_JOIN_AGGREGATE);
		result.Include(TransformId::FILTERED_SELF_JOIN_AGGREGATE);
		result.Include(TransformId::AGGREGATE_REUSE);
		result.Include(TransformId::NATIVE_GROUPING_SETS);
		result.Include(TransformId::CONDITIONAL_JOIN_AGGREGATE_FILTER);
		result.Include(TransformId::DOUBLE_EAGER_AGGREGATE_PUSHDOWN);
		result.Include(TransformId::JOIN_TO_SEMI_COMPARISON_JOIN);
		result.Include(TransformId::JOIN_TO_SEMI_ANY_JOIN);
		result.Include(TransformId::JOIN_TO_SEMI_CROSS_PRODUCT);
		result.Include(TransformId::NATIVE_RELATION_FILTER_PUSHDOWN);
		result.Include(TransformId::NATIVE_FILTER_OUTPUT_COLUMNS);
		result.Include(TransformId::COMPRESSED_MATERIALIZATION_AGGREGATE);
		result.Include(TransformId::NATIVE_AGGREGATE_RANGE_SPLIT);
		result.Include(TransformId::NATIVE_CSE_AGGREGATE);
		result.Include(TransformId::FILTER_CONVERSION_AGGREGATE);
		result.Include(TransformId::AGGREGATE_TO_LIMITED_DISTINCT);
		result.Include(TransformId::AGGREGATE_TO_HASH_AGGREGATE);
		result.Include(TransformId::AGGREGATE_TO_UNGROUPED_AGGREGATE);
		result.Include(TransformId::AGGREGATE_TO_PERFECT_HASH_AGGREGATE);
		result.Include(TransformId::AGGREGATE_TO_PARTITIONED_AGGREGATE);
		break;
	case LogicalOperatorType::LOGICAL_WINDOW:
		result.Include(TransformId::NATIVE_ROW_NUMBER_SCAN);
		result.Include(TransformId::SHARED_WINDOW_AGGREGATE);
		result.Include(TransformId::NATIVE_WINDOW_RANGE_SPLIT);
		result.Include(TransformId::WINDOW_TO_WINDOW);
		break;
	case LogicalOperatorType::LOGICAL_UNNEST:
		result.Include(TransformId::UNNEST_TO_UNNEST);
		break;
	case LogicalOperatorType::LOGICAL_LIMIT:
		result.Include(TransformId::LIMIT_ORDER_TO_TOP_N);
		result.Include(TransformId::GROUPED_LIMIT_TO_TOP_KEY);
		result.Include(TransformId::LIMIT_THROUGH_PROJECTION);
		result.Include(TransformId::LATE_FETCH_LIMIT);
		result.Include(TransformId::LIMIT_TO_STREAMING_LIMIT);
		break;
	case LogicalOperatorType::LOGICAL_ORDER_BY:
		result.Include(TransformId::COMPRESSED_MATERIALIZATION_ORDER_BY);
		result.Include(TransformId::NATIVE_ORDER_RANGE_SPLIT);
		result.Include(TransformId::ORDER_TO_ORDER);
		break;
	case LogicalOperatorType::LOGICAL_TOP_N:
		result.Include(TransformId::REVERSE_TOP_N);
		result.Include(TransformId::BOUND_TOP_N);
		result.Include(TransformId::GROUP_BY_TOP_KEY);
		result.Include(TransformId::LATE_FETCH_TOP_N);
		result.Include(TransformId::TOP_NTO_TOP_N);
		result.Include(TransformId::TOP_N_TO_BUCKET_TOP_N);
		break;
	case LogicalOperatorType::LOGICAL_SAMPLE:
		result.Include(TransformId::SAMPLE_TO_SCAN);
		result.Include(TransformId::SAMPLE_TO_OPERATOR);
		break;
	case LogicalOperatorType::LOGICAL_PIVOT:
		result.Include(TransformId::PIVOT_TO_PIVOT);
		break;
	case LogicalOperatorType::LOGICAL_SECURE_VIEW:
		result.Include(TransformId::SECURE_VIEW_TO_SECURE_VIEW);
		break;
	case LogicalOperatorType::LOGICAL_TOP_KEY_FILTER:
		result.Include(TransformId::TOP_KEY_FILTER_TO_TOP_KEY_FILTER);
		break;
	case LogicalOperatorType::LOGICAL_GET:
		result.Include(TransformId::SCAN_STATISTICS_EMPTY);
		result.Include(TransformId::NATIVE_RELATION_FILTER_PUSHDOWN);
		result.Include(TransformId::GET_TO_SCAN);
		result.Include(TransformId::GET_TO_STAGED_SCAN);
		result.Include(TransformId::GET_TO_LOOKUP_SCAN);
		result.Include(TransformId::GET_TO_TABLE_IN_OUT);
		break;
	case LogicalOperatorType::LOGICAL_CHUNK_GET:
		result.Include(TransformId::COLUMN_DATA_TO_SCAN);
		break;
	case LogicalOperatorType::LOGICAL_DELIM_GET:
		result.Include(TransformId::DELIM_GET_TO_SCAN);
		break;
	case LogicalOperatorType::LOGICAL_EXPRESSION_GET:
		result.Include(TransformId::COLUMN_DATA_TO_SCAN);
		result.Include(TransformId::EXPRESSION_GET_TO_RUNTIME_VALUES);
		break;
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		result.Include(TransformId::NATIVE_RELATION_FILTER_PUSHDOWN);
		result.Include(TransformId::DUMMY_SCAN_TO_DUMMY_SCAN);
		break;
	case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
		result.Include(TransformId::NATIVE_RELATION_FILTER_PUSHDOWN);
		result.Include(TransformId::EMPTY_RESULT_TO_EMPTY_RESULT);
		break;
	case LogicalOperatorType::LOGICAL_CTE_REF:
		result.Include(TransformId::COLUMN_DATA_TO_SCAN);
		break;
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
		result.Include(TransformId::ELIMINATE_REDUNDANT_DELIM_SCANS);
		result.Include(TransformId::DELIM_TO_HASH);
		break;
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		result.Include(TransformId::REMOVE_FIXED_DOMAIN);
		result.Include(TransformId::NATIVE_JOIN_GRAPH_ALTERNATIVES);
		result.Include(TransformId::EMPTY_RESULT_COMPARISON_JOIN_LEFT);
		result.Include(TransformId::EMPTY_RESULT_COMPARISON_JOIN_RIGHT);
		result.Include(TransformId::PUSH_JOIN_BELOW_LEFT_WINDOW);
		result.Include(TransformId::PUSH_JOIN_BELOW_RIGHT_WINDOW);
		result.Include(TransformId::FIXED_DOMAIN_LEFT);
		result.Include(TransformId::FIXED_DOMAIN_RIGHT);
		result.Include(TransformId::RUNTIME_DOMAIN_LEFT);
		result.Include(TransformId::RUNTIME_DOMAIN_RIGHT);
		result.Include(TransformId::COMPARISON_JOIN_BUILD_SIDE);
		result.Include(TransformId::LIFT_LEFT_PROJECTION);
		result.Include(TransformId::LIFT_RIGHT_PROJECTION);
		result.Include(TransformId::NATIVE_RELATION_FILTER_PUSHDOWN);
		result.Include(TransformId::COMPRESSED_MATERIALIZATION_COMPARISON_JOIN);
		result.Include(TransformId::COMMON_SUBPLAN_AGGREGATE);
		result.Include(TransformId::COMMON_SUBPLAN_AGGREGATE_INPUTS);
		result.Include(TransformId::COMPARISON_TO_HASH_JOIN);
		result.Include(TransformId::COMPARISON_TO_NESTED_LOOP_JOIN);
		result.Include(TransformId::COMPARISON_TO_PIECEWISE_MERGE);
		result.Include(TransformId::COMPARISON_TO_IEJOIN);
		result.Include(TransformId::JOIN_TO_BLOCKWISE);
		result.Include(TransformId::COMPARISON_TO_RECURSIVE_KEY);
		break;
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
		result.Include(TransformId::DISJUNCTIVE_JOIN_TO_SHARED_BRANCHES);
		result.Include(TransformId::EMPTY_RESULT_ANY_JOIN_LEFT);
		result.Include(TransformId::EMPTY_RESULT_ANY_JOIN_RIGHT);
		result.Include(TransformId::COMMON_SUBPLAN_AGGREGATE);
		result.Include(TransformId::COMMON_SUBPLAN_AGGREGATE_INPUTS);
		result.Include(TransformId::JOIN_TO_BLOCKWISE);
		break;
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		result.Include(TransformId::SCALAR_AGGREGATE_MERGE);
		result.Include(TransformId::EMPTY_RESULT_CROSS_PRODUCT_LEFT);
		result.Include(TransformId::EMPTY_RESULT_CROSS_PRODUCT_RIGHT);
		result.Include(TransformId::NATIVE_RELATION_FILTER_PUSHDOWN);
		result.Include(TransformId::COMMON_SUBPLAN_AGGREGATE);
		result.Include(TransformId::COMMON_SUBPLAN_AGGREGATE_INPUTS);
		result.Include(TransformId::CROSS_TO_PRODUCT);
		break;
	case LogicalOperatorType::LOGICAL_POSITIONAL_JOIN:
		result.Include(TransformId::POSITIONAL_TO_SCAN);
		result.Include(TransformId::POSITIONAL_TO_JOIN);
		break;
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
		result.Include(TransformId::AS_OF_TO_SORTED);
		result.Include(TransformId::AS_OF_TO_LOOP);
		break;
	case LogicalOperatorType::LOGICAL_UNION:
		result.Include(TransformId::NATIVE_RELATION_FILTER_PUSHDOWN);
		result.Include(TransformId::COMMON_SUBPLAN_AGGREGATE);
		result.Include(TransformId::COMMON_SUBPLAN_AGGREGATE_INPUTS);
		result.Include(TransformId::UNION_TO_ALL);
		result.Include(TransformId::UNION_TO_DISTINCT);
		break;
	case LogicalOperatorType::LOGICAL_EXCEPT:
		result.Include(TransformId::EXCEPT_ALL_TO_AGGREGATE);
		result.Include(TransformId::NATIVE_RELATION_FILTER_PUSHDOWN);
		result.Include(TransformId::COMMON_SUBPLAN_AGGREGATE);
		result.Include(TransformId::COMMON_SUBPLAN_AGGREGATE_INPUTS);
		result.Include(TransformId::EXCEPT_TO_ALL);
		result.Include(TransformId::EXCEPT_TO_DISTINCT);
		break;
	case LogicalOperatorType::LOGICAL_INTERSECT:
		result.Include(TransformId::INTERSECT_ALL_TO_AGGREGATE);
		result.Include(TransformId::NATIVE_RELATION_FILTER_PUSHDOWN);
		result.Include(TransformId::COMMON_SUBPLAN_AGGREGATE);
		result.Include(TransformId::COMMON_SUBPLAN_AGGREGATE_INPUTS);
		result.Include(TransformId::INTERSECT_TO_ALL);
		result.Include(TransformId::INTERSECT_TO_DISTINCT);
		break;
	case LogicalOperatorType::LOGICAL_RECURSIVE_CTE:
		result.Include(TransformId::RECURSIVE_TO_UNION_ALL);
		result.Include(TransformId::RECURSIVE_TO_UNION);
		break;
	case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
		result.Include(TransformId::MATERIALIZED_AGGREGATE_REUSE);
		result.Include(TransformId::INLINE_EMPTY_CTE);
		result.Include(TransformId::INLINE_SINGLE_CTE);
		result.Include(TransformId::RESTRICT_CTE);
		result.Include(TransformId::CTE_TO_ADAPTIVE);
		result.Include(TransformId::CTE_TO_MATERIALIZED);
		break;
	default:
		break;
	}
	return result;
}

} // namespace cbo
} // namespace duckdb
