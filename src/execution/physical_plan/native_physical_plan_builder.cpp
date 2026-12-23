#include "duckdb/optimizer/cbo/operators/physical_statement.hpp"
#include "duckdb/execution/projection_plan.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/execution/operator/helper/physical_secure_view.hpp"
#include "duckdb/execution/operator/set/physical_cte.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/planner/operator/logical_copy_to_file.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_create.hpp"
#include "duckdb/planner/operator/logical_set.hpp"
#include "duckdb/planner/operator/logical_vacuum.hpp"
#include "duckdb/planner/operator/logical_export.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/execution/operator/projection/physical_pivot.hpp"
#include "duckdb/planner/operator/logical_pivot.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"
#include "duckdb/planner/operator/logical_delim_get.hpp"
#include "duckdb/execution/operator/aggregate/physical_limited_distinct.hpp"
#include "duckdb/execution/operator/projection/physical_tableinout_function.hpp"
#include "duckdb/execution/top_key_plan.hpp"
#include "duckdb/execution/top_n_plan.hpp"
#include "duckdb/optimizer/group_by_top_key.hpp"
#include "duckdb/execution/sample_plan.hpp"
#include "duckdb/execution/native_physical_plan_builder.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include "duckdb/optimizer/cbo/native_operator_view.hpp"
#include "duckdb/planner/logical_operator_repeatability.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/execution/window_plan.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/operator/aggregate/physical_hash_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_perfecthash_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_partitioned_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_ungrouped_aggregate.hpp"
#include "duckdb/execution/operator/helper/physical_streaming_limit.hpp"
#include "duckdb/execution/operator/join/physical_hash_join.hpp"
#include "duckdb/execution/operator/join/physical_positional_join.hpp"
#include "duckdb/execution/operator/scan/physical_positional_scan.hpp"
#include "duckdb/execution/operator/join/physical_iejoin.hpp"
#include "duckdb/execution/operator/join/physical_nested_loop_join.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/common/tree_renderer.hpp"
#include "duckdb/planner/operator/list.hpp"

#include <limits>

namespace duckdb {

shared_ptr<const NativeCTEParameters>
NativeCTEParameters::Freeze(ClientContext &context, vector<LogicalType> producer_types, CTEMaterialize materialize,
                            optional<OrderPreservationType> producer_source_order, optional<bool> producer_batch_index,
                            CTEExecutionPolicy execution_policy, idx_t direct_grouped_consumers) {
	auto parameters = make_shared_ptr<NativeCTEParameters>();
	parameters->threads = TaskScheduler::GetScheduler(context).NumberOfThreads();
	parameters->preserve_insertion_order = Settings::Get<PreserveInsertionOrderSetting>(context);
	parameters->producer_types = std::move(producer_types);
	parameters->materialize = materialize;
	parameters->execution_policy = execution_policy;
	parameters->direct_grouped_consumers = direct_grouped_consumers;
	parameters->producer_source_order = producer_source_order;
	parameters->producer_batch_index = producer_batch_index;
	return parameters;
}

void NativeCTEParameters::Validate(ClientContext &context, const LogicalMaterializedCTE &op) const {
	if (threads != TaskScheduler::GetScheduler(context).NumberOfThreads() ||
	    preserve_insertion_order != Settings::Get<PreserveInsertionOrderSetting>(context)) {
		throw InvalidInputException("Native CTE planning policy changed after selection");
	}
	if (op.materialize != materialize || op.children.size() != 2 ||
	    op.children[0]->types.size() != producer_types.size()) {
		throw InvalidInputException("Native CTE producer schema or materialization policy changed after selection");
	}
	for (idx_t i = 0; i < producer_types.size(); i++) {
		context.InterruptCheck();
		if (!producer_types[i].EqualsIncludingCollation(op.children[0]->types[i])) {
			throw InvalidInputException("Native CTE producer type changed after selection");
		}
	}
}

void NativeCTEParameters::ValidateProducer(PhysicalOperator &producer) const {
	if ((producer_source_order &&
	     *producer_source_order != PhysicalPlanGenerator::OrderPreservationRecursive(producer)) ||
	    (producer_batch_index && *producer_batch_index != producer.AllSourcesSupportBatchIndex())) {
		throw InvalidInputException("Native CTE producer source declarations differ from the selected plan");
	}
}

static bool IsColumnJoinCondition(const JoinCondition &condition) {
	return condition.IsComparison() && condition.GetLHS().GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
	       condition.GetRHS().GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF;
}

static bool SupportsExpressionKey(const LogicalComparisonJoin &join, const JoinCondition &condition,
                                  NativePhysicalImplementation implementation) {
	using Impl = NativePhysicalImplementation;
	if (!condition.IsComparison()) {
		return false;
	}
	if (join.join_type == JoinType::MARK) {
		// Keep the null-safe grouping prefix intact. Only the final scalar key contributes to UNKNOWN.
		if (join.conditions.size() != join.mark_types.size() + 1 || &condition != &join.conditions.back() ||
		    condition.GetLHS().GetReturnType().IsNested() || condition.GetRHS().GetReturnType().IsNested()) {
			return false;
		}
		if (!join.mark_types.empty() && condition.GetComparisonType() != ExpressionType::COMPARE_EQUAL) {
			return false;
		}
	}
	// Hash joins evaluate comparison keys on their own inputs. Admission separately requires an equality key.
	const bool hash = implementation == Impl::HASH_JOIN && join.join_type != JoinType::MARK;
	const bool asof = implementation == Impl::ASOF_JOIN || implementation == Impl::ASOF_LOOP_JOIN;
	switch (condition.GetComparisonType()) {
	case ExpressionType::COMPARE_EQUAL:
	case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
		if (!asof && implementation != Impl::HASH_JOIN && implementation != Impl::RECURSIVE_KEY_JOIN &&
		    !(implementation == Impl::DELIM_HASH_JOIN && join.join_type == JoinType::MARK &&
		      !join.mark_types.empty())) {
			return false;
		}
		break;
	case ExpressionType::COMPARE_NOTEQUAL:
	case ExpressionType::COMPARE_DISTINCT_FROM:
		if (!hash && (implementation != Impl::NESTED_LOOP_JOIN || join.conditions.size() != 1)) {
			return false;
		}
		break;
	case ExpressionType::COMPARE_LESSTHAN:
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
	case ExpressionType::COMPARE_GREATERTHAN:
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		// A reordered tail expression can be evaluated per matching pair instead of per input.
		if (!hash && !asof && implementation != Impl::NESTED_LOOP_JOIN &&
		    !(implementation == Impl::PIECEWISE_MERGE_JOIN && join.conditions.size() == 1) &&
		    !(implementation == Impl::IE_JOIN && join.conditions.size() == 2)) {
			return false;
		}
		break;
	default:
		return false;
	}
	auto &left = condition.GetLHS();
	auto &right = condition.GetRHS();
	// Binding has already applied collation functions to both sides. Check the resulting key types.
	return left.GetReturnType() == right.GetReturnType() && !ExpressionBarrier::Required(left) &&
	       !ExpressionBarrier::Required(right) && !ExpressionBarrier::Contains(left) &&
	       !ExpressionBarrier::Contains(right);
}

static bool SupportsWriterExpression(const Expression &expr, const vector<LogicalType> &types) {
	if (ExpressionBarrier::Required(expr) || ExpressionBarrier::Contains(expr)) {
		return false;
	}
	bool valid = true;
	ExpressionIterator::VisitExpression<BoundReferenceExpression>(expr, [&](const BoundReferenceExpression &ref) {
		if (ref.Index() >= types.size() || !ref.GetReturnType().EqualsIncludingCollation(types[ref.Index()])) {
			valid = false;
		}
	});
	return valid;
}

static const char *NativeImplementationRejection(const LogicalOperator &op, NativePhysicalImplementation implementation,
                                                 idx_t child_count) {
	idx_t arity = 1;
	LogicalOperatorType expected;
	switch (implementation) {
	case NativePhysicalImplementation::TABLE_SCAN:
	case NativePhysicalImplementation::LOOKUP_TABLE_SCAN:
	case NativePhysicalImplementation::STAGED_TABLE_SCAN:
		expected = LogicalOperatorType::LOGICAL_GET;
		arity = 0;
		break;
	case NativePhysicalImplementation::TABLE_IN_OUT:
		expected = LogicalOperatorType::LOGICAL_GET;
		break;
	case NativePhysicalImplementation::DUMMY_SCAN:
		expected = LogicalOperatorType::LOGICAL_DUMMY_SCAN;
		arity = 0;
		break;
	case NativePhysicalImplementation::UNION_ALL:
	case NativePhysicalImplementation::UNION_DISTINCT:
		expected = LogicalOperatorType::LOGICAL_UNION;
		arity = child_count;
		break;
	case NativePhysicalImplementation::EXCEPT_ALL:
	case NativePhysicalImplementation::EXCEPT_DISTINCT:
		expected = LogicalOperatorType::LOGICAL_EXCEPT;
		arity = 2;
		break;
	case NativePhysicalImplementation::INTERSECT_ALL:
	case NativePhysicalImplementation::INTERSECT_DISTINCT:
		expected = LogicalOperatorType::LOGICAL_INTERSECT;
		arity = 2;
		break;
	case NativePhysicalImplementation::STAGED_FILTER:
	case NativePhysicalImplementation::FILTER:
		expected = LogicalOperatorType::LOGICAL_FILTER;
		break;
	case NativePhysicalImplementation::PROJECTION:
		expected = LogicalOperatorType::LOGICAL_PROJECTION;
		break;
	case NativePhysicalImplementation::BLOCKWISE_NL_JOIN:
		expected = op.type == LogicalOperatorType::LOGICAL_ANY_JOIN ? LogicalOperatorType::LOGICAL_ANY_JOIN
		                                                            : LogicalOperatorType::LOGICAL_COMPARISON_JOIN;
		arity = 2;
		break;
	case NativePhysicalImplementation::DELIM_SCAN:
		expected = LogicalOperatorType::LOGICAL_DELIM_GET;
		arity = 0;
		break;
	case NativePhysicalImplementation::DELIM_HASH_JOIN:
		expected = LogicalOperatorType::LOGICAL_DELIM_JOIN;
		arity = 2;
		break;
	case NativePhysicalImplementation::ASOF_LOOP_JOIN:
	case NativePhysicalImplementation::ASOF_JOIN:
		expected = LogicalOperatorType::LOGICAL_ASOF_JOIN;
		arity = 2;
		break;
	case NativePhysicalImplementation::RECURSIVE_KEY_JOIN:
	case NativePhysicalImplementation::HASH_JOIN:
	case NativePhysicalImplementation::IE_JOIN:
	case NativePhysicalImplementation::PIECEWISE_MERGE_JOIN:
	case NativePhysicalImplementation::NESTED_LOOP_JOIN:
		expected = LogicalOperatorType::LOGICAL_COMPARISON_JOIN;
		arity = 2;
		break;
	case NativePhysicalImplementation::PARTITIONED_AGGREGATE:
	case NativePhysicalImplementation::PERFECT_HASH_AGGREGATE:
	case NativePhysicalImplementation::LIMITED_DISTINCT:
	case NativePhysicalImplementation::HASH_AGGREGATE:
	case NativePhysicalImplementation::UNGROUPED_AGGREGATE:
		expected = LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
		break;
	case NativePhysicalImplementation::SAMPLE_SCAN:
	case NativePhysicalImplementation::SAMPLE:
		expected = LogicalOperatorType::LOGICAL_SAMPLE;
		break;
	case NativePhysicalImplementation::WINDOW:
		expected = LogicalOperatorType::LOGICAL_WINDOW;
		break;
	case NativePhysicalImplementation::ORDER:
		expected = LogicalOperatorType::LOGICAL_ORDER_BY;
		break;
	case NativePhysicalImplementation::TOP_KEY_FILTER:
		expected = LogicalOperatorType::LOGICAL_TOP_KEY_FILTER;
		break;
	case NativePhysicalImplementation::TOP_N:
		expected = LogicalOperatorType::LOGICAL_TOP_N;
		break;
	case NativePhysicalImplementation::POSITIONAL_SCAN:
	case NativePhysicalImplementation::POSITIONAL_JOIN:
		expected = LogicalOperatorType::LOGICAL_POSITIONAL_JOIN;
		arity = 2;
		break;
	case NativePhysicalImplementation::CROSS_PRODUCT:
		expected = LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
		arity = 2;
		break;
	case NativePhysicalImplementation::EMPTY_RESULT:
		expected = LogicalOperatorType::LOGICAL_EMPTY_RESULT;
		arity = 0;
		break;
	case NativePhysicalImplementation::SECURE_VIEW:
		expected = LogicalOperatorType::LOGICAL_SECURE_VIEW;
		break;
	case NativePhysicalImplementation::PIVOT:
		expected = LogicalOperatorType::LOGICAL_PIVOT;
		break;
	case NativePhysicalImplementation::UNNEST:
		expected = LogicalOperatorType::LOGICAL_UNNEST;
		break;
	case NativePhysicalImplementation::EXPRESSION_SCAN:
		expected = LogicalOperatorType::LOGICAL_EXPRESSION_GET;
		break;
	case NativePhysicalImplementation::EXPLAIN:
		expected = LogicalOperatorType::LOGICAL_EXPLAIN;
		break;
	case NativePhysicalImplementation::UPDATE:
		expected = LogicalOperatorType::LOGICAL_UPDATE;
		break;
	case NativePhysicalImplementation::DELETE_OPERATOR:
		expected = LogicalOperatorType::LOGICAL_DELETE;
		break;
	case NativePhysicalImplementation::MERGE_INTO:
		expected = LogicalOperatorType::LOGICAL_MERGE_INTO;
		break;
	case NativePhysicalImplementation::INSERT:
		expected = LogicalOperatorType::LOGICAL_INSERT;
		break;
	case NativePhysicalImplementation::CREATE_TABLE_AS:
		expected = LogicalOperatorType::LOGICAL_CREATE_TABLE;
		break;
	case NativePhysicalImplementation::SET_VARIABLE:
		expected = LogicalOperatorType::LOGICAL_SET;
		break;
	case NativePhysicalImplementation::VACUUM:
		expected = LogicalOperatorType::LOGICAL_VACUUM;
		break;
	case NativePhysicalImplementation::CREATE_TYPE:
		expected = LogicalOperatorType::LOGICAL_CREATE_TYPE;
		break;
	case NativePhysicalImplementation::EXPORT_DATABASE:
		expected = LogicalOperatorType::LOGICAL_EXPORT;
		break;
	case NativePhysicalImplementation::COPY_TO_FILE:
		expected = LogicalOperatorType::LOGICAL_COPY_TO_FILE;
		break;
	case NativePhysicalImplementation::PREPARE:
		expected = LogicalOperatorType::LOGICAL_PREPARE;
		break;
	case NativePhysicalImplementation::COLUMN_DATA_SCAN:
		if (op.type == LogicalOperatorType::LOGICAL_EXPRESSION_GET) {
			expected = LogicalOperatorType::LOGICAL_EXPRESSION_GET;
			arity = 1;
		} else {
			expected = op.type == LogicalOperatorType::LOGICAL_CTE_REF ? LogicalOperatorType::LOGICAL_CTE_REF
			                                                           : LogicalOperatorType::LOGICAL_CHUNK_GET;
			arity = 0;
		}
		break;
	case NativePhysicalImplementation::RECURSIVE_UNION_ALL:
	case NativePhysicalImplementation::RECURSIVE_UNION:
		expected = LogicalOperatorType::LOGICAL_RECURSIVE_CTE;
		arity = 2;
		break;
	case NativePhysicalImplementation::MATERIALIZED_CTE:
		expected = LogicalOperatorType::LOGICAL_MATERIALIZED_CTE;
		arity = 2;
		break;
	case NativePhysicalImplementation::STREAMING_LIMIT:
		expected = LogicalOperatorType::LOGICAL_LIMIT;
		break;
	default:
		return "Unknown native physical implementation";
	}
	if (op.type != expected || child_count != arity) {
		return "Native physical implementation does not match logical operator";
	}
	if (expected == LogicalOperatorType::LOGICAL_UPDATE) {
		auto &update = op.Cast<LogicalUpdate>();
		if ((update.capture_old_rows && !update.return_chunk) || !update.table.IsDuckTable()) {
			return "Native UPDATE requires a DuckDB table and a return chunk for OLD rows";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_DELETE) {
		auto &del = op.Cast<LogicalDelete>();
		if (del.expressions.empty() || !del.table.IsDuckTable()) {
			return "Native DELETE requires a DuckDB row identifier";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_MERGE_INTO) {
		auto &merge = op.Cast<LogicalMergeInto>();
		if (!merge.table.IsDuckTable()) {
			return "Native MERGE requires a DuckDB table";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_INSERT) {
		auto &insert = op.Cast<LogicalInsert>();
		if (!insert.column_index_map.empty() || !insert.insert_values.empty() ||
		    !insert.table.catalog.IsDuckCatalog()) {
			return "Native INSERT requires a bound table input without legacy mappings";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_EXPORT) {
		auto &export_op = op.Cast<LogicalExport>();
		if (!export_op.copy_info || !export_op.exported_tables || export_op.exported_tables->data.empty()) {
			return "Native export requires bound table actions";
		}
		if (op.children.size() != 1 || !op.children[0]) {
			return "Native export requires an attached COPY action list";
		}
		auto &actions = *op.children[0];
		auto &tables = export_op.exported_tables->data;
		if (tables.size() > 1 &&
		    (actions.type != LogicalOperatorType::LOGICAL_UNION || !actions.Cast<LogicalSetOperation>().setop_all ||
		     actions.Cast<LogicalSetOperation>().allow_out_of_order || actions.children.size() != tables.size())) {
			return "Native export requires one ordered COPY per table";
		}
		for (idx_t i = 0; i < tables.size(); i++) {
			auto &copy = tables.size() == 1 ? op.children[0] : actions.children[i];
			if (!copy || copy->type != LogicalOperatorType::LOGICAL_COPY_TO_FILE ||
			    copy->Cast<LogicalCopyToFile>().file_path != tables[i].table_data.file_path) {
				return "Native export COPY destination differs from the bound table";
			}
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_SET && op.Cast<LogicalSet>().scope != SetScope::VARIABLE) {
		return "Native variable assignment requires variable scope";
	}
	if (expected == LogicalOperatorType::LOGICAL_VACUUM) {
		auto &vacuum = op.Cast<LogicalVacuum>();
		if (!vacuum.info || !vacuum.info->has_table || !vacuum.table || !vacuum.table->IsDuckTable() ||
		    vacuum.column_id_map.size() != vacuum.info->columns.size()) {
			return "Native VACUUM requires a bound DuckDB table and column mapping";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_CREATE_TYPE) {
		auto &create = op.Cast<LogicalCreate>();
		if (!create.schema || !create.schema->catalog.IsDuckCatalog() || !create.info ||
		    create.info->type != CatalogType::TYPE_ENTRY ||
		    create.info->Cast<CreateTypeInfo>().type != LogicalType::INVALID ||
		    create.info->Cast<CreateTypeInfo>().query) {
			return "Native query enum requires a bound DuckDB target";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_CREATE_TABLE) {
		auto &create = op.Cast<LogicalCreateTable>();
		if (!create.info || !create.info->base || !create.schema.catalog.IsDuckCatalog()) {
			return "Native CTAS requires a bound DuckDB target";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_COPY_TO_FILE) {
		auto &copy = op.Cast<LogicalCopyToFile>();
		// COPY binds writer keys to input positions before the copy function can change the select list.
		for (auto &order : copy.order_columns) {
			if (!order.expression || !SupportsWriterExpression(*order.expression, copy.expected_types)) {
				return "Native COPY requires safe order keys matching the writer input";
			}
		}
		vector<LogicalType> partition_types;
		for (auto column : copy.partition_columns) {
			if (column >= copy.expected_types.size()) {
				return "Native COPY partition column is outside the input layout";
			}
			if (copy.partition_path_expression) {
				// EvaluatePartitionPath receives only the partition values, in PARTITION_BY order.
				partition_types.push_back(copy.expected_types[column]);
			}
		}
		if (copy.partition_path_expression &&
		    (partition_types.empty() ||
		     copy.partition_path_expression->GetReturnType().id() != LogicalTypeId::VARCHAR ||
		     !SupportsWriterExpression(*copy.partition_path_expression, partition_types))) {
			return "Native COPY requires a safe path expression matching the partition input";
		}
	}
	if (implementation == NativePhysicalImplementation::TABLE_IN_OUT) {
		auto &get = op.Cast<LogicalGet>();
		if (!get.function.in_out_function || (!get.projected_input.empty() && get.function.in_out_function_final)) {
			return "Native table-in-out requires an input callback and a supported finalize layout";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
		auto &cte = op.Cast<LogicalRecursiveCTE>();
		if ((cte.key_targets.empty() ? !cte.payload_aggregates.empty()
		                             : cte.key_targets.size() + cte.payload_aggregates.size() != cte.column_count) ||
		    cte.correlated_columns.size() >= cte.column_count || cte.internal_types.size() != cte.column_count ||
		    cte.union_all != (implementation == NativePhysicalImplementation::RECURSIVE_UNION_ALL)) {
			return "Unsupported native recursive CTE layout or mode";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_CTE_REF) {
		auto &reference = op.Cast<LogicalCTERef>();
		if (reference.chunk_types.empty() || reference.correlated_columns > reference.chunk_types.size()) {
			return "Native CTE scan requires a reference with a valid layout";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_UNION || expected == LogicalOperatorType::LOGICAL_EXCEPT ||
	    expected == LogicalOperatorType::LOGICAL_INTERSECT) {
		auto &setop = op.Cast<LogicalSetOperation>();
		const bool all = implementation == NativePhysicalImplementation::UNION_ALL ||
		                 implementation == NativePhysicalImplementation::EXCEPT_ALL ||
		                 implementation == NativePhysicalImplementation::INTERSECT_ALL;
		if (child_count < 2 || !setop.column_count || (!op.types.empty() && setop.column_count != op.types.size()) ||
		    setop.setop_all != all || setop.correlated_column_count > setop.column_count ||
		    (!setop.comparison_types.empty() && setop.comparison_types.size() != setop.column_count)) {
			return "Native set operation recipe has invalid arity, layout or semantics";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_SAMPLE) {
		auto &sample = op.Cast<LogicalSample>();
		if (!sample.sample_options || sample.sample_options->method == SampleMethod::INVALID ||
		    (sample.sample_options->method == SampleMethod::BERNOULLI_SAMPLE &&
		     !sample.sample_options->is_percentage)) {
			return "Native physical SAMPLE requires valid options";
		}
		if (implementation == NativePhysicalImplementation::SAMPLE_SCAN &&
		    sample.sample_options->method != SampleMethod::SYSTEM_SAMPLE) {
			return "Native sampling scan requires SYSTEM sampling";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER) {
		auto &filter = op.Cast<LogicalTopKeyFilter>();
		if (filter.orders.empty() || !filter.limit) {
			return "Native physical TopKey requires keys and a nonzero key capacity";
		}
	}

	if (expected == LogicalOperatorType::LOGICAL_TOP_N) {
		auto &topn = op.Cast<LogicalTopN>();
		if (topn.orders.empty() || topn.limit > std::numeric_limits<idx_t>::max() - topn.offset) {
			return "Native physical TopN recipe requires sort keys and a non-overflowing heap size";
		}
	}
	if (implementation == NativePhysicalImplementation::BLOCKWISE_NL_JOIN) {
		const auto type = op.Cast<LogicalJoin>().join_type;
		if (type == JoinType::INVALID || type == JoinType::MARK || type == JoinType::SINGLE ||
		    type == JoinType::RIGHT_SEMI || type == JoinType::RIGHT_ANTI) {
			return "Unsupported native blockwise join type";
		}
		if (expected == LogicalOperatorType::LOGICAL_ANY_JOIN) {
			const auto &condition = op.Cast<LogicalAnyJoin>().condition;
			if (!condition || condition->GetReturnType() != LogicalType::BOOLEAN) {
				return "Native ANY join requires a boolean condition";
			}
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_ASOF_JOIN) {
		auto &join = op.Cast<LogicalComparisonJoin>();
		if (!join.duplicate_eliminated_columns.empty() || !join.mark_types.empty() ||
		    (join.join_type != JoinType::INNER && join.join_type != JoinType::LEFT &&
		     join.join_type != JoinType::RIGHT && join.join_type != JoinType::OUTER)) {
			return "Unsupported native ASOF shape";
		}
		if (implementation == NativePhysicalImplementation::ASOF_LOOP_JOIN && !SupportsAsOfLoopJoin(join)) {
			return "Unsupported inverse ASOF loop";
		}
		idx_t ranges = 0;
		for (auto &condition : join.conditions) {
			if (!condition.IsComparison() && implementation == NativePhysicalImplementation::ASOF_LOOP_JOIN &&
			    condition.GetJoinExpression().GetReturnType() == LogicalType::BOOLEAN) {
				continue;
			}
			if ((!IsColumnJoinCondition(condition) && !SupportsExpressionKey(join, condition, implementation)) ||
			    !condition.GetLHS().GetReturnType().EqualsIncludingCollation(condition.GetRHS().GetReturnType())) {
				return "ASOF requires safe comparison keys of matching types";
			}
			switch (condition.GetComparisonType()) {
			case ExpressionType::COMPARE_EQUAL:
			case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
				break;
			case ExpressionType::COMPARE_GREATERTHAN:
			case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
			case ExpressionType::COMPARE_LESSTHAN:
			case ExpressionType::COMPARE_LESSTHANOREQUALTO:
				ranges++;
				break;
			default:
				return "Unsupported ASOF comparison";
			}
		}
		if (ranges != 1) {
			return "ASOF requires one range key";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
	    expected == LogicalOperatorType::LOGICAL_DELIM_JOIN) {
		const bool delim = implementation == NativePhysicalImplementation::DELIM_HASH_JOIN;
		const bool hash = delim || implementation == NativePhysicalImplementation::HASH_JOIN;
		auto &join = op.Cast<LogicalComparisonJoin>();
		if (join.join_type == JoinType::INVALID || join.conditions.empty() ||
		    delim == join.duplicate_eliminated_columns.empty()) {
			return "Native comparison join has missing conditions or inconsistent Delim state";
		}
		for (auto &key : join.duplicate_eliminated_columns) {
			if (key->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				return "Native Delim requires bound producer columns";
			}
		}
		for (auto &condition : join.conditions) {
			if (hash && join.join_type != JoinType::MARK && !condition.IsComparison() &&
			    condition.GetJoinExpression().GetReturnType() == LogicalType::BOOLEAN) {
				continue;
			}
			if (!IsColumnJoinCondition(condition) && !SupportsExpressionKey(join, condition, implementation)) {
				return "Unsupported native comparison join key";
			}
			if ((implementation == NativePhysicalImplementation::PIECEWISE_MERGE_JOIN ||
			     implementation == NativePhysicalImplementation::IE_JOIN) &&
			    !condition.GetLHS().GetReturnType().EqualsIncludingCollation(condition.GetRHS().GetReturnType())) {
				return "Native range join requires matching key types";
			}
		}
		if (join.join_type == JoinType::MARK && !join.mark_types.empty()) {
			if (!hash || join.mark_types.size() > join.conditions.size() ||
			    join.conditions.size() - join.mark_types.size() > 1) {
				return "Native MARK metadata requires hash keys with at most one quantified comparison";
			}
			for (idx_t i = 0; i < join.mark_types.size(); i++) {
				auto &condition = join.conditions[i];
				if (condition.GetComparisonType() != ExpressionType::COMPARE_NOT_DISTINCT_FROM ||
				    !condition.GetLHS().GetReturnType().EqualsIncludingCollation(join.mark_types[i]) ||
				    !condition.GetRHS().GetReturnType().EqualsIncludingCollation(join.mark_types[i])) {
					return "Native MARK metadata requires matching null-safe key types";
				}
			}
			if (join.conditions.size() > join.mark_types.size()) {
				auto &condition = join.conditions.back();
				if (!condition.GetLHS().GetReturnType().EqualsIncludingCollation(condition.GetRHS().GetReturnType())) {
					return "Native quantified MARK requires matching comparison types";
				}
				switch (condition.GetComparisonType()) {
				case ExpressionType::COMPARE_EQUAL:
				case ExpressionType::COMPARE_NOTEQUAL:
				case ExpressionType::COMPARE_LESSTHAN:
				case ExpressionType::COMPARE_LESSTHANOREQUALTO:
				case ExpressionType::COMPARE_GREATERTHAN:
				case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
					break;
				default:
					return "Unsupported native quantified MARK comparison";
				}
			}
		}
		idx_t range_count = 0;
		if (implementation == NativePhysicalImplementation::RECURSIVE_KEY_JOIN) {
			if (join.join_type != JoinType::INNER || !join.HasEquality(range_count)) {
				return "Recursive probe requires an inner equality join";
			}
			// The probe emits mapped columns, but residuals reference the full concatenated inputs.
			if (!join.left_projection_map.empty() || !join.right_projection_map.empty()) {
				for (auto &condition : join.conditions) {
					const auto comparison = condition.GetComparisonType();
					if (comparison != ExpressionType::COMPARE_EQUAL &&
					    comparison != ExpressionType::COMPARE_NOT_DISTINCT_FROM) {
						return "Projected recursive probe cannot apply residual predicates";
					}
				}
			}
		}
		if (hash && !join.HasEquality(range_count)) {
			return "Native physical hash join recipe requires equality";
		}
		if (implementation == NativePhysicalImplementation::IE_JOIN) {
			join.HasEquality(range_count);
			if (range_count < 2 || join.join_type == JoinType::SINGLE || join.join_type == JoinType::RIGHT_SEMI ||
			    join.join_type == JoinType::RIGHT_ANTI) {
				return "Native IEJoin requires two range keys and a supported join type";
			}
		}
		if (implementation == NativePhysicalImplementation::PIECEWISE_MERGE_JOIN) {
			if (join.join_type == JoinType::SINGLE || join.join_type == JoinType::RIGHT_ANTI ||
			    join.HasEquality(range_count) || !range_count ||
			    (join.conditions.size() > 1 &&
			     (join.join_type == JoinType::MARK || join.join_type == JoinType::SEMI ||
			      join.join_type == JoinType::ANTI || join.join_type == JoinType::RIGHT_SEMI))) {
				return "Unsupported native piecewise merge join";
			}
		}
		if (implementation == NativePhysicalImplementation::NESTED_LOOP_JOIN) {
			if (join.join_type == JoinType::SEMI || join.join_type == JoinType::ANTI ||
			    join.join_type == JoinType::MARK || join.join_type == JoinType::RIGHT_SEMI) {
				for (auto &condition : join.conditions) {
					auto type = condition.GetLHS().GetReturnType().InternalType();
					if (condition.GetComparisonType() == ExpressionType::COMPARE_NOT_DISTINCT_FROM &&
					    type != PhysicalType::STRUCT && type != PhysicalType::LIST && type != PhysicalType::ARRAY) {
						return "Native scalar nested loop mark kernel does not support null-safe equality";
					}
				}
			}
			if (join.join_type == JoinType::SINGLE || join.join_type == JoinType::RIGHT_ANTI ||
			    (join.join_type == JoinType::MARK && join.conditions.size() != 1) ||
			    !PhysicalNestedLoopJoin::IsSupported(join.conditions, join.join_type)) {
				return "Unsupported native physical nested loop join recipe";
			}
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		auto &aggregate = op.Cast<LogicalAggregate>();
		auto ungrouped = aggregate.groups.empty() && aggregate.grouping_sets.size() <= 1;
		if (ungrouped != (implementation == NativePhysicalImplementation::UNGROUPED_AGGREGATE)) {
			return "Native physical aggregate implementation does not match grouping";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_LIMIT) {
		auto &limit = op.Cast<LogicalLimit>();
		if (limit.limit_val.Type() == LimitNodeType::CONSTANT_PERCENTAGE ||
		    limit.limit_val.Type() == LimitNodeType::EXPRESSION_PERCENTAGE) {
			return "Native physical streaming limit recipe does not support percentage";
		}
	}
	return nullptr;
}

bool NativePhysicalPlanBuilder::IsSupported(const LogicalOperator &op, NativePhysicalImplementation implementation,
                                            idx_t child_count) {
	return NativeImplementationRejection(op, implementation, child_count) == nullptr;
}

bool NativePhysicalPlanBuilder::HasValidDelimScopes(ClientContext &context, const LogicalOperator &root) {
	struct Scope {
		reference<const LogicalComparisonJoin> owner;
		idx_t scans;
	};
	vector<Scope> scopes;
	vector<pair<reference<const LogicalOperator>, optional_idx>> pending {{root, {}}};
	unordered_set<TableIndex> indexes;
	while (!pending.empty()) {
		context.InterruptCheck();
		auto entry = pending.back();
		pending.pop_back();
		auto &op = entry.first.get();
		if (op.type == LogicalOperatorType::LOGICAL_DELIM_JOIN) {
			auto &join = op.Cast<LogicalComparisonJoin>();
			if (op.children.size() != 2 || join.duplicate_eliminated_columns.empty()) {
				return false;
			}
			const idx_t producer = join.delim_flipped ? 1 : 0;
			pending.emplace_back(*op.children[producer], entry.second);
			pending.emplace_back(*op.children[1 - producer], optional_idx(scopes.size()));
			scopes.push_back({join, 0});
			continue;
		}
		if (op.type == LogicalOperatorType::LOGICAL_DELIM_GET) {
			auto &scan = op.Cast<LogicalDelimGet>();
			if (!entry.second.IsValid() || !scan.table_index.IsValid() || !indexes.insert(scan.table_index).second) {
				return false;
			}
			auto &scope = scopes[entry.second.GetIndex()];
			auto &keys = scope.owner.get().duplicate_eliminated_columns;
			if (keys.size() != scan.chunk_types.size()) {
				return false;
			}
			for (idx_t i = 0; i < keys.size(); i++) {
				context.InterruptCheck();
				if (!keys[i]->GetReturnType().EqualsIncludingCollation(scan.chunk_types[i])) {
					return false;
				}
			}
			scope.scans++;
		}
		for (auto &child : op.children) {
			pending.emplace_back(*child, entry.second);
		}
	}
	for (auto &scope : scopes) {
		if (!scope.scans) {
			return false;
		}
	}
	return true;
}

static void ValidateNativeCTEScopes(ClientContext &context, LogicalOperator &logical) {
	vector<pair<reference<LogicalCTE>, optional_idx>> scopes;
	vector<pair<reference<LogicalOperator>, optional_idx>> pending {{logical, optional_idx()}};
	unordered_set<TableIndex> producers;
	while (!pending.empty()) {
		context.InterruptCheck();
		auto entry = pending.back();
		pending.pop_back();
		auto &op = entry.first.get();
		if (op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE ||
		    op.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
			auto &cte = op.Cast<LogicalCTE>();
			if (!cte.table_index.IsValid() || !producers.insert(cte.table_index).second ||
			    cte.column_count != cte.children[0]->types.size()) {
				throw InvalidInputException("Invalid or duplicate native CTE producer");
			}
			if (op.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
				NativeOperatorSnapshot::ValidateSupportedOperator(op);
				auto &rec = op.Cast<LogicalRecursiveCTE>();
				if (rec.types.size() != rec.column_count || rec.children[1]->types.size() != rec.column_count) {
					throw InvalidInputException("Invalid recursive CTE column count");
				}
				for (idx_t i = 0; i < rec.column_count; i++) {
					context.InterruptCheck();
					if ((rec.key_targets.empty() && !rec.types[i].EqualsIncludingCollation(rec.internal_types[i])) ||
					    !rec.internal_types[i].EqualsIncludingCollation(rec.children[0]->types[i]) ||
					    !rec.internal_types[i].EqualsIncludingCollation(rec.children[1]->types[i])) {
						throw InvalidInputException("Invalid recursive CTE column type");
					}
				}
			}
			auto scope = scopes.size();
			scopes.emplace_back(cte, entry.second);
			pending.emplace_back(*cte.children[1], scope);
			// A nonrecursive producer can read ancestors, but cannot read itself.
			pending.emplace_back(*cte.children[0], entry.second);
			continue;
		}
		if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			auto &consumer = op.Cast<LogicalCTERef>();
			auto scope = entry.second;
			while (scope.IsValid() && scopes[scope.GetIndex()].first.get().table_index != consumer.cte_index) {
				context.InterruptCheck();
				scope = scopes[scope.GetIndex()].second;
			}
			if (!scope.IsValid()) {
				throw InvalidInputException("Native CTE consumer has no visible producer");
			}
			auto &producer = scopes[scope.GetIndex()].first.get();
			if (producer.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE &&
			    consumer.correlated_columns != producer.correlated_columns.size()) {
				throw InvalidInputException("Invalid recursive CTE correlation count");
			}
			if (consumer.is_recurring && (producer.type != LogicalOperatorType::LOGICAL_RECURSIVE_CTE ||
			                              !producer.Cast<LogicalRecursiveCTE>().ref_recurring)) {
				throw InvalidInputException("Invalid recurring CTE reference");
			}
			const auto &types = producer.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE
			                        ? producer.Cast<LogicalRecursiveCTE>().ReferenceTypes(consumer.is_recurring)
			                        : producer.children[0]->types;
			if (consumer.chunk_types.size() != types.size()) {
				throw InvalidInputException("Native CTE consumer changes its producer layout");
			}
			for (idx_t i = 0; i < types.size(); i++) {
				context.InterruptCheck();
				if (!consumer.chunk_types[i].EqualsIncludingCollation(types[i])) {
					throw InvalidInputException("Native CTE consumer changes its producer column type");
				}
			}
		}
		for (auto &child : op.children) {
			pending.emplace_back(*child, entry.second);
		}
	}
}

namespace {
PhysicalOperator &BuildSelectedStreamingLimit(ClientContext &context, PhysicalPlanGenerator &generator,
                                              LogicalLimit &limit, PhysicalOperator &child) {
	PhysicalPlanGenerator::ValidateLimitOffsetOrder(context, limit, child);
	auto &result = generator.Make<PhysicalStreamingLimit>(
	    limit.types, std::move(limit.limit_val), std::move(limit.offset_val), limit.estimated_cardinality, false);
	result.children.emplace_back(child);
	return result;
}

void ValidateWindowInput(const NativeWindowRecipe &recipe, const LogicalOperator &logical) {
	auto program = recipe.Copy();
	if (program.child_types != logical.children[0]->types || program.output_types != logical.types) {
		throw InternalException("Frozen native Window program has a different input or output schema");
	}
}

void ValidateSampleInput(const NativeSampleRecipe &recipe, const LogicalSample &logical,
                         NativePhysicalImplementation implementation) {
	auto program = recipe.Copy();
	if (program.scan_pushdown != (implementation == NativePhysicalImplementation::SAMPLE_SCAN)) {
		throw InternalException("Native sampling scan recipe has a different implementation");
	}
	auto &options = *logical.sample_options;
	if (!program.options || program.options->method != options.method ||
	    program.options->sample_size != options.sample_size ||
	    program.options->is_percentage != options.is_percentage || program.options->seed != options.seed ||
	    program.options->repeatable != options.repeatable) {
		throw InternalException("Frozen native SAMPLE program has different options");
	}
}

template <class Program>
const Program &SelectedProgram(const cbo::PhysicalExpression &node, const char *error) {
	const auto program = std::get_if<shared_ptr<const Program>>(&NativeBinding(node).program);
	if (!program || !*program) {
		throw InternalException("%s", error);
	}
	return **program;
}

const cbo::PhysicalExpression &StagedFilterSource(const cbo::PhysicalExpression &node) {
	reference<const cbo::PhysicalExpression> source = *node.children[0];
	while (NativeBinding(source.get()).implementation == NativePhysicalImplementation::PROJECTION &&
	       source.get().children.size() == 1) {
		source = *source.get().children[0];
	}
	if (NativeBinding(source.get()).implementation != NativePhysicalImplementation::TABLE_SCAN) {
		throw InternalException("Staged Filter lost its selected ordinary scan");
	}
	return source.get();
}

struct SelectedPreflight {
	vector<reference<LogicalOperator>> independent_inputs;
	vector<pair<reference<const TableScanPlan>, reference<LogicalOperator>>> staged_sources;
	bool has_top_key = false;
	bool has_cte = false;
	bool has_delim = false;
	vector<reference<LogicalOperator>> prepared_inputs;
};

bool PreflightSelectedNode(ClientContext &context, cbo::PhysicalExpression &node, LogicalOperator &logical,
                           SelectedPreflight &preflight, optional_idx distinct_permission = {},
                           bool allow_projection = false) {
	auto &binding = NativeBinding(node);
	context.InterruptCheck();
	if (binding.implementation == NativePhysicalImplementation::PUBLISHED) {
		if (!node.op || !node.op->TryCast<cbo::PublishedOperator>() || node.op->family != binding.physical_operator ||
		    node.children.size() != 1 ||
		    node.op->TryCast<cbo::PublishedOperator>()->path.size() != binding.covered.size() + 1) {
			throw InternalException("Changed published physical operator before sealing");
		}
		reference<LogicalOperator> current(logical);
		node.repeatable = true;
		for (idx_t i = 0; i <= binding.covered.size(); i++) {
			auto &part = current.get();
			if (part.children.size() != 1 || part.HasLocalSideEffects()) {
				throw InternalException("Changed published unary operator layout");
			}
			node.repeatable &=
			    ClassifyLogicalOperatorLocalRepeatability(part) == LogicalOperatorRepeatability::REPEATABLE;
			current = *part.children[0];
		}
		node.subtree_has_side_effects = PreflightSelectedNode(context, *node.children[0], current.get(), preflight);
		node.repeatable &= !node.subtree_has_side_effects;
		return node.subtree_has_side_effects;
	}
	if (auto rejection = NativeImplementationRejection(logical, binding.implementation, node.children.size())) {
		throw NotImplementedException("%s", rejection);
	}
	if (node.op) {
		if (auto statement = node.op->TryCast<cbo::PhysicalStatement>()) {
			if (statement->type != logical.type) {
				throw InternalException("Selected statement changed before sealing");
			}
		}
		if (auto layout = node.op->TryCast<cbo::PhysicalLayout>()) {
			if (!node.layout || node.children.size() != 1 || layout->positions != node.children[0]->output_positions) {
				throw InternalException("Selected output mapping changed before sealing");
			}
		}
	}
	if (node.op && (node.op->family != binding.physical_operator ||
	                DecodeNativePhysicalOperator(node.op->family) != binding.implementation ||
	                !node.op->AcceptsArity(node.children.size()))) {
		throw InternalException("Selected physical operator changed before sealing");
	}
	if (logical.type == LogicalOperatorType::LOGICAL_PIVOT) {
		NativeOperatorSnapshot::ValidateSupportedOperator(logical);
	}
	switch (binding.implementation) {
	case NativePhysicalImplementation::ASOF_LOOP_JOIN:
		if (logical.children.size() != 2 || !logical.children[0]) {
			throw InternalException("Missing ASOF probe input");
		}
		ValidateAsOfLoopPlan(SelectedProgram<NativeAsOfLoopPlan>(node, "Missing ASOF loop plan"),
		                     logical.Cast<LogicalComparisonJoin>(), logical.children[0]->types.size());
		break;
	case NativePhysicalImplementation::WINDOW:
		ValidateWindowInput(SelectedProgram<NativeWindowRecipe>(node, "Missing frozen native Window program"), logical);
		break;
	case NativePhysicalImplementation::SAMPLE:
	case NativePhysicalImplementation::SAMPLE_SCAN:
		ValidateSampleInput(SelectedProgram<NativeSampleRecipe>(node, "Missing frozen native SAMPLE program"),
		                    logical.Cast<LogicalSample>(), binding.implementation);
		break;
	case NativePhysicalImplementation::TOP_N:
		SelectedProgram<NativeTopNRecipe>(node, "Missing frozen native TopN program")
		    .Validate(context, logical.Cast<LogicalTopN>());
		break;
	case NativePhysicalImplementation::TOP_KEY_FILTER:
		SelectedProgram<NativeTopKeyRecipe>(node, "Missing frozen native TopKey program")
		    .Validate(context, logical.Cast<LogicalTopKeyFilter>());
		preflight.has_top_key = true;
		break;
	case NativePhysicalImplementation::LOOKUP_TABLE_SCAN:
	case NativePhysicalImplementation::STAGED_TABLE_SCAN:
	case NativePhysicalImplementation::STAGED_FILTER: {
		const auto &program = SelectedProgram<TableScanPlan>(node, "Missing frozen staged source program");
		if (binding.implementation == NativePhysicalImplementation::STAGED_FILTER) {
			if (!program.compact_output || program.final_columns.size() != logical.types.size()) {
				throw InternalException("Staged Filter has no frozen final source projection");
			}
			StagedFilterSource(node);
		}
		preflight.staged_sources.emplace_back(program, logical);
		break;
	}
	case NativePhysicalImplementation::TABLE_IN_OUT: {
		auto &get = logical.Cast<LogicalGet>();
		SelectedProgram<NativeTableInOutInputPlan>(node, "Missing frozen native table-in-out input projection")
		    .Validate(get.children[0]->types, get.input_table_types);
		preflight.independent_inputs.emplace_back(*get.children[0]);
		break;
	}
	case NativePhysicalImplementation::LIMITED_DISTINCT: {
		const auto program = std::get_if<shared_ptr<const NativeLimitedDistinctPlan>>(&binding.program);
		if (!program || !*program) {
			throw InternalException("Missing frozen native limited distinct plan");
		}
		if (!distinct_permission.IsValid() || distinct_permission.GetIndex() > (*program)->limit) {
			throw InternalException("Limited distinct lost its consuming LIMIT permission");
		}
		(*program)->Validate(logical.Cast<LogicalAggregate>());
		break;
	}
	case NativePhysicalImplementation::TABLE_SCAN: {
		const auto scan = std::get_if<shared_ptr<const TableScanPlan>>(&binding.program);
		if ((scan && *scan) || (!scan && !std::holds_alternative<std::monostate>(binding.program))) {
			throw InternalException("Unexpected frozen program on a normal native scan");
		}
		break;
	}
	case NativePhysicalImplementation::EXPRESSION_SCAN:
	case NativePhysicalImplementation::COLUMN_DATA_SCAN:
		if (logical.type == LogicalOperatorType::LOGICAL_EXPRESSION_GET) {
			auto &values = logical.Cast<LogicalExpressionGet>();
			if (values.expressions.empty()) {
				throw InternalException("Native VALUES requires a nonempty row list");
			}
			for (auto &row : values.expressions) {
				if (row.size() != values.expr_types.size()) {
					throw InternalException("Native VALUES row has a different width");
				}
				for (idx_t i = 0; i < row.size(); i++) {
					context.InterruptCheck();
					if (!row[i]->GetReturnType().EqualsIncludingCollation(values.expr_types[i])) {
						throw InternalException("Native VALUES expression has an incompatible type");
					}
				}
			}
			if (binding.implementation == NativePhysicalImplementation::COLUMN_DATA_SCAN &&
			    (NativeBinding(*node.children[0]).implementation != NativePhysicalImplementation::DUMMY_SCAN ||
			     !values.IsFoldable())) {
				throw InternalException("Native folded VALUES requires foldable rows and a dummy input");
			}
		}
		if (logical.type == LogicalOperatorType::LOGICAL_CHUNK_GET) {
			NativeOperatorSnapshot::ValidateSupportedOperator(logical);
		}
		if (logical.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			if (!std::holds_alternative<std::monostate>(binding.program)) {
				throw InternalException("Unexpected frozen program on a native CTE consumer");
			}
			preflight.has_cte = true;
			break;
		}
		DUCKDB_EXPLICIT_FALLTHROUGH;
	case NativePhysicalImplementation::DUMMY_SCAN:
	case NativePhysicalImplementation::EMPTY_RESULT:
	case NativePhysicalImplementation::RECURSIVE_UNION_ALL:
	case NativePhysicalImplementation::RECURSIVE_UNION:
	case NativePhysicalImplementation::DELIM_SCAN:
	case NativePhysicalImplementation::DELIM_HASH_JOIN:
	case NativePhysicalImplementation::ASOF_JOIN:
	case NativePhysicalImplementation::RECURSIVE_KEY_JOIN:
	case NativePhysicalImplementation::HASH_JOIN:
	case NativePhysicalImplementation::IE_JOIN:
	case NativePhysicalImplementation::PIECEWISE_MERGE_JOIN:
	case NativePhysicalImplementation::BLOCKWISE_NL_JOIN:
	case NativePhysicalImplementation::NESTED_LOOP_JOIN:
	case NativePhysicalImplementation::HASH_AGGREGATE:
	case NativePhysicalImplementation::UNGROUPED_AGGREGATE:
	case NativePhysicalImplementation::FILTER:
		if (binding.implementation == NativePhysicalImplementation::FILTER &&
		    std::holds_alternative<shared_ptr<const cbo::FilterImplementation>>(binding.program)) {
			SelectedProgram<cbo::FilterImplementation>(node, "Missing selected filter program");
			break;
		}
		DUCKDB_EXPLICIT_FALLTHROUGH;
	case NativePhysicalImplementation::PROJECTION:
	case NativePhysicalImplementation::ORDER:
	case NativePhysicalImplementation::SECURE_VIEW:
	case NativePhysicalImplementation::PIVOT:
	case NativePhysicalImplementation::UNNEST:
	case NativePhysicalImplementation::POSITIONAL_SCAN:
	case NativePhysicalImplementation::POSITIONAL_JOIN:
	case NativePhysicalImplementation::CROSS_PRODUCT:
	case NativePhysicalImplementation::STREAMING_LIMIT:
		if (!std::holds_alternative<std::monostate>(binding.program)) {
			throw InternalException("Unexpected frozen program on the selected implementation");
		}
		break;
	case NativePhysicalImplementation::MATERIALIZED_CTE: {
		const auto &program = SelectedProgram<NativeCTEParameters>(node, "Missing frozen native CTE parameters");
		const auto materialized = IsAlternateNativePhysicalOperator(binding.physical_operator);
		const auto policy = materialized ? CTEExecutionPolicy::MATERIALIZE : CTEExecutionPolicy::ADAPTIVE;
		if (binding.physical_operator != EncodeNativePhysicalOperator(binding.implementation, materialized) ||
		    program.execution_policy != policy) {
			throw InternalException("Frozen native CTE program differs from the selected CTE execution policy");
		}
		program.Validate(context, logical.Cast<LogicalMaterializedCTE>());
		preflight.has_cte = true;
		break;
	}
	case NativePhysicalImplementation::EXPLAIN: {
		if (!std::holds_alternative<std::monostate>(binding.program)) {
			throw InternalException("Unexpected frozen program on EXPLAIN");
		}
		auto &explain = logical.Cast<LogicalExplain>();
		auto renderer = TreeRenderer::CreateRenderer(context, explain.format);
		node.explain_single_plan = renderer && renderer->RendersSinglePlan();
		if (!node.explain_single_plan && explain.explain_type != ExplainType::EXPLAIN_ANALYZE &&
		    explain.logical_plan_opt.empty()) {
			explain.logical_plan_opt = explain.children[0]->ToString(context, explain.format);
		}
		break;
	}
	case NativePhysicalImplementation::UPDATE:
	case NativePhysicalImplementation::DELETE_OPERATOR:
	case NativePhysicalImplementation::MERGE_INTO: {
		const auto &types = logical.children[0]->types;
		if (!std::holds_alternative<std::monostate>(binding.program) || types.empty()) {
			throw InternalException("Invalid selected mutation input");
		}
		if (logical.type == LogicalOperatorType::LOGICAL_DELETE) {
			auto &del = logical.Cast<LogicalDelete>();
			if (del.expressions.front()->GetReturnType() != LogicalType::ROW_TYPE) {
				throw InternalException("Selected DELETE lost its row identifier");
			}
		} else if (types.back() != LogicalType::ROW_TYPE) {
			throw InternalException("Selected mutation lost its trailing row identifier");
		}
		if (logical.type == LogicalOperatorType::LOGICAL_UPDATE) {
			auto &update = logical.Cast<LogicalUpdate>();
			if (update.capture_old_rows) {
				auto &columns = update.table.GetColumns();
				if (update.old_row_columns.size() != columns.PhysicalColumnCount()) {
					throw InternalException("Incomplete selected UPDATE old row");
				}
				idx_t i = 0;
				for (auto &column : columns.Physical()) {
					context.InterruptCheck();
					auto slot = update.old_row_columns[i++];
					if (slot >= types.size() - 1 || !types[slot].EqualsIncludingCollation(column.Type())) {
						throw InternalException("Invalid selected UPDATE old column");
					}
				}
			}
		}
		if (logical.type == LogicalOperatorType::LOGICAL_MERGE_INTO) {
			auto &merge = logical.Cast<LogicalMergeInto>();
			if (merge.row_id_start != types.size() - 1 ||
			    (merge.source_marker.IsValid() && merge.source_marker.GetIndex() >= merge.row_id_start)) {
				throw InternalException("Invalid selected MERGE row identifier or marker");
			}
		}
		break;
	}
	case NativePhysicalImplementation::INSERT:
	case NativePhysicalImplementation::CREATE_TABLE_AS: {
		const auto &columns = logical.type == LogicalOperatorType::LOGICAL_INSERT
		                          ? logical.Cast<LogicalInsert>().table.GetColumns()
		                          : logical.Cast<LogicalCreateTable>().info->Base().columns;
		auto &types = logical.children[0]->types;
		if (!std::holds_alternative<std::monostate>(binding.program) || types.size() != columns.PhysicalColumnCount()) {
			throw InternalException("Invalid selected write input layout");
		}
		idx_t slot = 0;
		for (auto &col : columns.Physical()) {
			context.InterruptCheck();
			if (!types[slot++].EqualsIncludingCollation(col.Type())) {
				throw InternalException("Selected write input changed column type");
			}
		}
		break;
	}
	case NativePhysicalImplementation::EXPORT_DATABASE:
		if (!std::holds_alternative<std::monostate>(binding.program)) {
			throw InternalException("Unexpected frozen program on a selected export");
		}
		break;
	case NativePhysicalImplementation::SET_VARIABLE:
		if (!std::holds_alternative<std::monostate>(binding.program) || logical.children[0]->types.size() != 1) {
			throw InternalException("Selected variable assignment requires a single input column");
		}
		break;
	case NativePhysicalImplementation::VACUUM: {
		auto &vacuum = logical.Cast<LogicalVacuum>();
		const auto &types = logical.children[0]->types;
		if (!std::holds_alternative<std::monostate>(binding.program) || types.size() != vacuum.column_id_map.size()) {
			throw InternalException("Invalid selected VACUUM input layout");
		}
		const auto &columns = vacuum.table->GetColumns();
		for (idx_t i = 0; i < types.size(); i++) {
			context.InterruptCheck();
			auto entry = vacuum.column_id_map.find(i);
			if (entry == vacuum.column_id_map.end() || entry->second >= columns.PhysicalColumnCount()) {
				throw InternalException("Invalid selected VACUUM column index");
			}
			const auto &column = columns.GetColumn(PhysicalIndex(entry->second));
			if (column.GetName() != vacuum.info->columns[i] || !types[i].EqualsIncludingCollation(column.Type())) {
				throw InternalException("Selected VACUUM input changed column identity or type");
			}
		}
		break;
	}
	case NativePhysicalImplementation::CREATE_TYPE: {
		auto &types = logical.children[0]->types;
		if (!std::holds_alternative<std::monostate>(binding.program) || types.size() != 1 ||
		    types[0].id() != LogicalTypeId::VARCHAR) {
			throw InternalException("Selected query enum requires a single VARCHAR input");
		}
		break;
	}
	case NativePhysicalImplementation::COPY_TO_FILE: {
		auto &copy = logical.Cast<LogicalCopyToFile>();
		const auto &types = logical.children[0]->types;
		if (!std::holds_alternative<std::monostate>(binding.program) || types.size() != copy.expected_types.size() ||
		    copy.names.size() != types.size()) {
			throw InternalException("Invalid selected COPY input layout");
		}
		for (idx_t i = 0; i < types.size(); i++) {
			context.InterruptCheck();
			if (!types[i].EqualsIncludingCollation(copy.expected_types[i])) {
				throw InternalException("Selected COPY input changed column type");
			}
		}
		break;
	}
	case NativePhysicalImplementation::PREPARE: {
		if (!std::holds_alternative<std::monostate>(binding.program)) {
			throw InternalException("Unexpected frozen program on PREPARE");
		}
		auto &prepared = *logical.Cast<LogicalPrepare>().prepared;
		if (prepared.properties.bound_all_parameters && !prepared.properties.always_require_rebind) {
			preflight.prepared_inputs.emplace_back(*logical.children[0]);
		}
		break;
	}
	case NativePhysicalImplementation::UNION_ALL:
	case NativePhysicalImplementation::UNION_DISTINCT:
	case NativePhysicalImplementation::EXCEPT_ALL:
	case NativePhysicalImplementation::EXCEPT_DISTINCT:
	case NativePhysicalImplementation::INTERSECT_ALL:
	case NativePhysicalImplementation::INTERSECT_DISTINCT:
		if (!std::holds_alternative<std::monostate>(binding.program)) {
			throw InternalException("Unexpected frozen program on a selected set operation");
		}
		for (auto &child : logical.children) {
			if (child->types != logical.children[0]->types) {
				throw InvalidInputException("Type mismatch for SET OPERATION");
			}
		}
		break;
	case NativePhysicalImplementation::PARTITIONED_AGGREGATE:
		if (!std::holds_alternative<std::monostate>(binding.program) ||
		    !PhysicalPlanGenerator::CanUsePartitionedAggregate(logical.Cast<LogicalAggregate>())) {
			throw InternalException("Selected native partitioned aggregate has an invalid static layout");
		}
		break;
	case NativePhysicalImplementation::PERFECT_HASH_AGGREGATE: {
		vector<idx_t> bits;
		if (!std::holds_alternative<std::monostate>(binding.program) ||
		    !PhysicalPlanGenerator::CanUsePerfectHashAggregate(context, logical.Cast<LogicalAggregate>(), bits)) {
			throw InternalException("Selected native perfect hash aggregate has an invalid static layout");
		}
		binding.program = PerfectHashLayout {std::move(bits)};
		break;
	}
	default:
		throw NotImplementedException("Selected implementation has no direct physical construction yet");
	}
	if (logical.children.size() != node.children.size()) {
		throw InternalException("Selected physical layout changed during preflight");
	}
	preflight.has_delim |= logical.type == LogicalOperatorType::LOGICAL_DELIM_JOIN ||
	                       logical.type == LogicalOperatorType::LOGICAL_DELIM_GET;
	bool has_side_effects = logical.HasLocalSideEffects();
	for (idx_t slot = 0; slot < node.children.size(); slot++) {
		optional_idx child_permission;
		bool child_projection = false;
		if (!slot && binding.implementation == NativePhysicalImplementation::STREAMING_LIMIT) {
			child_permission = NativeLimitedDistinctPlan::GetLimit(logical.Cast<LogicalLimit>());
			child_projection = child_permission.IsValid();
		} else if (!slot && binding.implementation == NativePhysicalImplementation::PROJECTION && allow_projection) {
			child_permission = distinct_permission;
		}
		has_side_effects |= PreflightSelectedNode(context, *node.children[slot], *logical.children[slot], preflight,
		                                          child_permission, child_projection);
	}
	node.subtree_has_side_effects = has_side_effects;
	node.repeatable = !has_side_effects &&
	                  ClassifyLogicalOperatorLocalRepeatability(logical) == LogicalOperatorRepeatability::REPEATABLE;
	return has_side_effects;
}
} // namespace

static void FreezeSelectedBindings(ClientContext &context, cbo::PhysicalExpression &node) {
	context.InterruptCheck();
	auto &binding = NativeBinding(node);
	// A staged filter consumes its scan program directly.
	if (binding.implementation == NativePhysicalImplementation::STAGED_FILTER) {
		return;
	}
	for (auto &child : node.children) {
		FreezeSelectedBindings(context, *child);
	}
	if (binding.implementation == NativePhysicalImplementation::PUBLISHED) {
		binding.factory =
		    node.op->TryCast<cbo::PublishedOperator>()->version.bind(context, *binding.local_operator, binding.covered);
		if (!binding.factory) {
			throw InvalidInputException("Selected publication version unavailable");
		}
		return;
	}
	switch (binding.implementation) {
	case NativePhysicalImplementation::TABLE_SCAN:
	case NativePhysicalImplementation::STAGED_TABLE_SCAN:
	case NativePhysicalImplementation::LOOKUP_TABLE_SCAN:
		binding.scan = PrepareNativeScan(binding.local_operator->Cast<LogicalGet>());
		break;
	case NativePhysicalImplementation::FILTER: {
		auto &filter = binding.local_operator->Cast<LogicalFilter>();
		auto choice = std::get_if<shared_ptr<const cbo::FilterImplementation>>(&binding.program);
		binding.filter = PrepareNativeFilter(filter, choice != nullptr);
		if (choice) {
			vector<unique_ptr<Expression>> terms;
			for (auto &expr : filter.expressions) {
				terms.push_back(expr->Copy());
			}
			auto predicate = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(terms));
			binding.filter->selected = (*choice)->bind(context, *predicate);
			if (!binding.filter->selected) {
				throw InvalidInputException("Selected filter binding unavailable");
			}
		}
		break;
	}
	case NativePhysicalImplementation::LIMITED_DISTINCT:
	case NativePhysicalImplementation::HASH_AGGREGATE:
	case NativePhysicalImplementation::PARTITIONED_AGGREGATE:
	case NativePhysicalImplementation::PERFECT_HASH_AGGREGATE:
	case NativePhysicalImplementation::UNGROUPED_AGGREGATE: {
		auto &aggregate = binding.local_operator->Cast<LogicalAggregate>();
		const bool ungrouped = binding.implementation == NativePhysicalImplementation::UNGROUPED_AGGREGATE;
		binding.aggregate_input = make_uniq<NativePlanBinding::AggregateInput>();
		auto &input = *binding.aggregate_input;
		input.projection = PrepareAggregateProjection(context, aggregate.expressions, aggregate.groups,
		                                              aggregate.grouping_sets, !ungrouped);
		const auto known = node.children.at(0)->known_rows;
		const auto rows = known.IsValid() ? std::optional<double>(known.GetIndex()) : std::nullopt;
		if (!input.projection.expressions.empty() &&
		    binding.implementation != NativePhysicalImplementation::LIMITED_DISTINCT) {
			input.register_projection = cbo::BindProjection(context, input.projection.expressions, rows);
		}
		if (ungrouped) {
			binding.register_operator = cbo::BindSummary(context, aggregate.expressions, rows);
		}
		break;
	}
	case NativePhysicalImplementation::HASH_JOIN: {
		auto rows = node.children.at(0)->known_rows;
		binding.register_operator =
		    cbo::BindHashJoin(context, binding.local_operator->Cast<LogicalComparisonJoin>(),
		                      rows.IsValid() ? std::optional<double>(rows.GetIndex()) : std::nullopt);
		break;
	}
	case NativePhysicalImplementation::PROJECTION: {
		auto &projection = binding.local_operator->Cast<LogicalProjection>();
		auto &input = *node.children.at(0);
		auto omit = CanOmitNativeProjection(projection, NativeBinding(input).local_operator->types);
		if (binding.omit_projection && *binding.omit_projection != omit) {
			throw InternalException("Selected projection changed its priced layout before sealing");
		}
		binding.omit_projection = omit;
		if (!omit) {
			auto rows = input.known_rows;
			binding.register_operator =
			    cbo::BindProjection(context, projection.expressions,
			                        rows.IsValid() ? std::optional<double>(rows.GetIndex()) : std::nullopt);
		}
		break;
	}
	default:
		break;
	}
}

unique_ptr<PhysicalPlan> NativePhysicalPlanBuilder::Plan(ClientContext &context,
                                                         unique_ptr<cbo::PhysicalExpression> selected,
                                                         optional_ptr<LogicalDependencyList> dependencies) {
	cbo::PhysicalPlan plan;
	plan.root = std::move(selected);
	return CBOPlanTranslator::Translate(context, NativePlanSelection::Seal(context, std::move(plan)), dependencies);
}

cbo::SealedPhysicalPlan NativePlanSelection::Seal(ClientContext &context, cbo::PhysicalPlan plan) {
	auto &selected = plan.root;
	selected = NativePlanSelection::WithLogicalView(
	    std::move(selected),
	    [&](cbo::PhysicalExpression &root, LogicalOperator &logical) {
		    SelectedPreflight preflight;
		    PreflightSelectedNode(context, root, logical, preflight);
		    if (preflight.has_delim && !NativePhysicalPlanBuilder::HasValidDelimScopes(context, logical)) {
			    throw InvalidInputException("Selected Delim scan is outside its producer scope");
		    }
		    if (preflight.has_cte) {
			    ValidateNativeCTEScopes(context, logical);
		    }
		    if (preflight.has_top_key) {
			    vector<NativeTopKeyPair> pairs;
			    if (!GroupByTopKey::DescribeExistingPairs(
			            logical, pairs, [&]() { context.InterruptCheck(); }, false)) {
				    throw InternalException("Native physical graph contains an unpaired TopKey filter");
			    }
		    }
		    for (auto &staged : preflight.staged_sources) {
			    context.InterruptCheck();
			    staged.first.get().Bind(context, staged.second.get());
		    }
		    ResolveNativePlanBindings(context, logical);
		    for (auto &input : preflight.independent_inputs) {
			    context.InterruptCheck();
			    ResolveNativePlanColumns(context, input.get());
			    input.get().estimated_cardinality = input.get().EstimateCardinality(context);
		    }
		    for (auto &input : preflight.prepared_inputs) {
			    context.InterruptCheck();
			    input.get().estimated_cardinality = input.get().EstimateCardinality(context);
		    }
		    logical.estimated_cardinality = logical.EstimateCardinality(context);
	    },
	    [&]() { context.InterruptCheck(); });
	FreezeSelectedBindings(context, *selected);
	return cbo::SealedPhysicalPlan(context, std::move(plan));
}

unique_ptr<PhysicalPlan> NativePhysicalPlanBuilder::Finish(PhysicalPlanGenerator &generator, PhysicalOperator &root,
                                                           idx_t cardinality) {
	return FinishNativePlan(generator.context, std::move(generator.physical_plan), root, cardinality);
}

unique_ptr<PhysicalPlan> CBOPlanTranslator::Translate(ClientContext &context, cbo::SealedPhysicalPlan sealed,
                                                      optional_ptr<LogicalDependencyList> dependencies) {
	auto &selected = sealed.plan.root;
	if (&sealed.context != &context || !selected) {
		throw InvalidInputException("Invalid or consumed CBO plan for this context");
	}
	PhysicalPlanGenerator generator(context);
	unique_ptr<PhysicalPlan> result;
	{
		auto timer = QueryProfiler::Get(context).StartTimer<MetricPhysicalPlannerCreatePlan>();
		generator.ArenaRef();
		auto &root = NativePhysicalPlanBuilder::CreateSelectedPlan(generator, *selected);
		result = NativePhysicalPlanBuilder::Finish(generator, root,
		                                           NativeBinding(*selected).local_operator->estimated_cardinality);
	}
	result->Root().Verify();
	if (dependencies) {
		for (const auto &dependency : generator.dependencies.Set()) {
			dependencies->AddDependency(dependency);
		}
	}
	return result;
}

PhysicalOperator &NativePhysicalPlanBuilder::CreateSelectedPlan(PhysicalPlanGenerator &generator,
                                                                cbo::PhysicalExpression &node) {
	generator.context.InterruptCheck();
	auto &physical = CreateSelectedPlanInternal(generator, node);
	if (!node.repeatable) {
		generator.non_repeatable_operators.insert(physical);
	}
	if (node.single_source && physical.GetSources().size() != 1) {
		throw InternalException("Selected native single source proof does not match the constructed graph");
	}
	return physical;
}

PhysicalOperator &NativePhysicalPlanBuilder::CreateSelectedPlanInternal(PhysicalPlanGenerator &generator,
                                                                        cbo::PhysicalExpression &node) {
	auto &binding = NativeBinding(node);
	auto &local = *binding.local_operator;
	auto child = [&](idx_t slot) -> PhysicalOperator & {
		return CreateSelectedPlan(generator, *node.children[slot]);
	};
	if (binding.factory) {
		auto &result = binding.factory(generator, child(0));
		if (result.GetTypes() != local.types) {
			throw InternalException("Published physical operator changed output layout");
		}
		return result;
	}
	switch (binding.implementation) {
	case NativePhysicalImplementation::WINDOW: {
		const auto &program = std::get<shared_ptr<const NativeWindowRecipe>>(binding.program);
		auto &input = child(0);
		return BuildNativeWindowPlan(generator.context, generator, input, program->Copy(), local.estimated_cardinality);
	}
	case NativePhysicalImplementation::SAMPLE:
	case NativePhysicalImplementation::SAMPLE_SCAN: {
		const auto &program = std::get<shared_ptr<const NativeSampleRecipe>>(binding.program);
		auto &input = child(0);
		return BuildNativeSamplePlan(generator.context, generator, input, program->Copy(), local.estimated_cardinality);
	}
	case NativePhysicalImplementation::TOP_N:
		return std::get<shared_ptr<const NativeTopNRecipe>>(binding.program)
		    ->Build(generator.context, generator, local.Cast<LogicalTopN>(), child(0));
	case NativePhysicalImplementation::TOP_KEY_FILTER:
		return std::get<shared_ptr<const NativeTopKeyRecipe>>(binding.program)
		    ->Build(generator.context, generator, local.Cast<LogicalTopKeyFilter>(), child(0));
	case NativePhysicalImplementation::TABLE_IN_OUT: {
		auto &get = local.Cast<LogicalGet>();
		auto column_ids = get.GetColumnIds();
		auto &input = child(0);
		auto &finished = PrepareNativePlanRoot(generator.context, *generator.physical_plan, input,
		                                       NativeBinding(*node.children[0]).local_operator->estimated_cardinality);
		return BuildNativeTableInOut(generator.context, generator, get, finished, std::move(column_ids),
		                             std::get<shared_ptr<const NativeTableInOutInputPlan>>(binding.program));
	}
	case NativePhysicalImplementation::STAGED_FILTER: {
		const auto &source = StagedFilterSource(node);
		return EmitStagedFilter(generator, local, NativeBinding(source).local_operator->Cast<LogicalGet>(),
		                        *std::get<shared_ptr<const TableScanPlan>>(binding.program));
	}
	case NativePhysicalImplementation::LOOKUP_TABLE_SCAN:
	case NativePhysicalImplementation::STAGED_TABLE_SCAN:
	case NativePhysicalImplementation::TABLE_SCAN:
		if (!binding.scan) {
			throw InternalException("Missing frozen scan layout");
		}
		return EmitNativeScan(generator, local.Cast<LogicalGet>(), *binding.scan);
	case NativePhysicalImplementation::EXPRESSION_SCAN:
	case NativePhysicalImplementation::COLUMN_DATA_SCAN:
		if (local.type == LogicalOperatorType::LOGICAL_EXPRESSION_GET) {
			return generator.CreatePlan(local.Cast<LogicalExpressionGet>(), child(0),
			                            binding.implementation == NativePhysicalImplementation::COLUMN_DATA_SCAN);
		}
		if (local.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			auto &ref = local.Cast<LogicalCTERef>();
			if (!generator.materialized_ctes.count(ref.cte_index) &&
			    !generator.recursive_cte_tables.count(ref.cte_index)) {
				throw InternalException("Selected native CTE consumer lost its producer");
			}
			return generator.CreatePlan(ref);
		}
		return generator.CreatePlan(local.Cast<LogicalColumnDataGet>());
	case NativePhysicalImplementation::RECURSIVE_UNION_ALL:
	case NativePhysicalImplementation::RECURSIVE_UNION:
		return generator.BuildRecursiveUnion(local.Cast<LogicalRecursiveCTE>(), child);
	case NativePhysicalImplementation::MATERIALIZED_CTE: {
		const auto &program = *std::get<shared_ptr<const NativeCTEParameters>>(binding.program);
		auto &result = BuildNativeMaterializedCTE(generator.context, generator, local.Cast<LogicalMaterializedCTE>(),
		                                          program.producer_types, node.children[0]->subtree_has_side_effects,
		                                          program.execution_policy, child);
		program.ValidateProducer(result.children[0]);
		auto &cte = result.Cast<PhysicalCTE>();
		if (program.direct_grouped_consumers &&
		    (!cte.exchange || cte.cte_scans.size() != program.direct_grouped_consumers)) {
			throw InternalException("Fixed grouped CTE reader count changed during construction");
		}
		cte.direct_grouped_consumers = program.direct_grouped_consumers;
		return result;
	}
	case NativePhysicalImplementation::EXPLAIN: {
		auto &explain = local.Cast<LogicalExplain>();
		return BuildNativeExplain(generator.context, generator, explain, child(0), node.explain_single_plan,
		                          std::move(explain.logical_plan_opt));
	}
	case NativePhysicalImplementation::DELETE_OPERATOR: {
		auto &del = local.Cast<LogicalDelete>();
		generator.dependencies.AddDependency(del.table);
		return del.table.catalog.PlanDelete(generator.context, generator, del, child(0));
	}
	case NativePhysicalImplementation::UPDATE: {
		auto &update = local.Cast<LogicalUpdate>();
		generator.dependencies.AddDependency(update.table);
		return update.table.catalog.PlanUpdate(generator.context, generator, update, child(0));
	}
	case NativePhysicalImplementation::MERGE_INTO:
		return BuildNativeMergeInto(generator.context, generator, local.Cast<LogicalMergeInto>(), child(0));
	case NativePhysicalImplementation::INSERT:
		return BuildNativeInsert(generator.context, generator, local.Cast<LogicalInsert>(), child(0));
	case NativePhysicalImplementation::CREATE_TABLE_AS:
		return BuildNativeCreateTable(generator.context, generator, local.Cast<LogicalCreateTable>(),
		                              [&]() -> PhysicalOperator & { return child(0); });
	case NativePhysicalImplementation::COPY_TO_FILE:
		return generator.CreatePlan(local.Cast<LogicalCopyToFile>(), child(0));
	case NativePhysicalImplementation::SET_VARIABLE:
		return BuildNativeSetVariable(generator, local.Cast<LogicalSet>(), child(0));
	case NativePhysicalImplementation::VACUUM:
		return BuildNativeVacuum(generator, local.Cast<LogicalVacuum>(), child(0));
	case NativePhysicalImplementation::CREATE_TYPE:
		return BuildNativeCreateType(generator, local.Cast<LogicalCreate>(), child(0));
	case NativePhysicalImplementation::EXPORT_DATABASE:
		return BuildNativeExport(generator, local.Cast<LogicalExport>(), child(0));
	case NativePhysicalImplementation::PREPARE: {
		auto &prepare = local.Cast<LogicalPrepare>();
		auto &parameters = prepare.prepared->properties;
		if (parameters.bound_all_parameters && !parameters.always_require_rebind) {
			auto &input = *node.children[0];
			PhysicalPlanGenerator inner(generator.context);
			inner.ArenaRef();
			auto &plan = CreateSelectedPlan(inner, input);
			prepare.prepared->physical_plan =
			    FinishNativePlan(generator.context, std::move(inner.physical_plan), plan,
			                     NativeBinding(input).local_operator->estimated_cardinality);
			prepare.prepared->physical_plan->Root().Verify();
			prepare.prepared->types = prepare.prepared->physical_plan->Root().types;
		}
		return BuildNativePrepare(generator, prepare);
	}
	case NativePhysicalImplementation::DUMMY_SCAN:
		return generator.CreatePlan(local.Cast<LogicalDummyScan>());
	case NativePhysicalImplementation::EMPTY_RESULT:
		return generator.CreatePlan(local.Cast<LogicalEmptyResult>());
	case NativePhysicalImplementation::FILTER:
		return BuildNativeFilter(generator.context, generator, local.Cast<LogicalFilter>(), child(0), *binding.filter);
	case NativePhysicalImplementation::PROJECTION: {
		auto &input = child(0);
		if (*binding.omit_projection) {
			return input;
		}
		auto &projection =
		    generator.Make<PhysicalProjection>(local.types, std::move(local.expressions), local.estimated_cardinality);
		projection.children.push_back(input);
		if (binding.register_operator) {
			binding.register_operator(generator.context, projection);
		}
		return projection;
	}
	case NativePhysicalImplementation::ORDER:
		return BuildNativeOrder(generator, local.Cast<LogicalOrder>(), child(0));
	case NativePhysicalImplementation::SECURE_VIEW: {
		auto &view = local.Cast<LogicalSecureView>();
		return generator.Make<PhysicalSecureView>(child(0), view.view_name, view.pushed_filters,
		                                          view.estimated_cardinality);
	}
	case NativePhysicalImplementation::PIVOT: {
		auto &input = child(0);
		return generator.Make<PhysicalPivot>(std::move(local.types), input,
		                                     std::move(local.Cast<LogicalPivot>().bound_pivot));
	}
	case NativePhysicalImplementation::UNNEST:
		return BuildNativeUnnest(generator, local.Cast<LogicalUnnest>(), child(0));
	case NativePhysicalImplementation::POSITIONAL_SCAN:
	case NativePhysicalImplementation::POSITIONAL_JOIN: {
		auto &left = child(0);
		auto &right = child(1);
		if (binding.implementation == NativePhysicalImplementation::POSITIONAL_SCAN) {
			if (!PhysicalPositionalScan::IsSupportedInput(left) || !PhysicalPositionalScan::IsSupportedInput(right)) {
				throw InternalException("Selected positional scan lost its direct inputs");
			}
			return generator.Make<PhysicalPositionalScan>(local.types, left, right);
		}
		return generator.Make<PhysicalPositionalJoin>(local.types, left, right, local.estimated_cardinality);
	}
	case NativePhysicalImplementation::CROSS_PRODUCT: {
		auto &left = child(0);
		auto &right = child(1);
		return BuildNativeCrossProduct(generator, local.Cast<LogicalCrossProduct>(), left, right);
	}
	case NativePhysicalImplementation::BLOCKWISE_NL_JOIN: {
		auto &left = child(0);
		auto &right = child(1);
		if (local.type == LogicalOperatorType::LOGICAL_ANY_JOIN) {
			auto &join = local.Cast<LogicalAnyJoin>();
			return generator.BuildBlockwiseJoin(join, left, right, std::move(join.condition));
		}
		return generator.BuildBlockwiseJoin(local.Cast<LogicalComparisonJoin>(), left, right);
	}
	case NativePhysicalImplementation::DELIM_SCAN:
		return generator.CreatePlan(local.Cast<LogicalDelimGet>());
	case NativePhysicalImplementation::DELIM_HASH_JOIN: {
		auto &left = child(0);
		auto &right = child(1);
		auto &join = local.Cast<LogicalComparisonJoin>();
		auto &hash = BuildSelectedJoin(generator, join, NativePhysicalImplementation::HASH_JOIN, left, right);
		return BuildDelimJoin(generator.context, generator, join, hash, ++generator.delim_index);
	}
	case NativePhysicalImplementation::ASOF_LOOP_JOIN: {
		auto &left = child(0);
		auto &right = child(1);
		auto &plan = std::get<shared_ptr<const NativeAsOfLoopPlan>>(binding.program);
		return BuildAsOfLoopPlan(generator.context, generator, *plan, local.Cast<LogicalComparisonJoin>(), left, right);
	}
	case NativePhysicalImplementation::ASOF_JOIN: {
		auto &left = child(0);
		auto &right = child(1);
		return generator.BuildSortedAsOfJoin(local.Cast<LogicalComparisonJoin>(), left, right, {}, {});
	}
	case NativePhysicalImplementation::HASH_JOIN:
	case NativePhysicalImplementation::NESTED_LOOP_JOIN: {
		auto &probe = child(0);
		auto &build = child(1);
		auto &join =
		    BuildSelectedJoin(generator, local.Cast<LogicalComparisonJoin>(), binding.implementation, probe, build);
		if (binding.register_operator) {
			binding.register_operator(generator.context, join);
		}
		return join;
	}
	case NativePhysicalImplementation::RECURSIVE_KEY_JOIN:
	case NativePhysicalImplementation::IE_JOIN:
	case NativePhysicalImplementation::PIECEWISE_MERGE_JOIN: {
		auto &left = child(0);
		auto &right = child(1);
		return BuildSelectedJoin(generator, local.Cast<LogicalComparisonJoin>(), binding.implementation, left, right);
	}
	case NativePhysicalImplementation::LIMITED_DISTINCT:
	case NativePhysicalImplementation::PARTITIONED_AGGREGATE:
	case NativePhysicalImplementation::PERFECT_HASH_AGGREGATE:
	case NativePhysicalImplementation::HASH_AGGREGATE:
	case NativePhysicalImplementation::UNGROUPED_AGGREGATE: {
		auto &source = child(0);
		reference<PhysicalOperator> input = source;
		auto &prepared = *binding.aggregate_input;
		if (!prepared.projection.expressions.empty()) {
			auto &projection = generator.Make<PhysicalProjection>(std::move(prepared.projection.types),
			                                                      std::move(prepared.projection.expressions),
			                                                      source.estimated_cardinality);
			projection.children.push_back(source);
			if (prepared.register_projection) {
				prepared.register_projection(generator.context, projection);
			}
			input = projection;
		}
		auto &aggregate =
		    BuildSelectedAggregate(generator, local.Cast<LogicalAggregate>(), binding.implementation, input.get(),
		                           binding.implementation == NativePhysicalImplementation::LIMITED_DISTINCT
		                               ? std::get<shared_ptr<const NativeLimitedDistinctPlan>>(binding.program).get()
		                               : nullptr,
		                           binding.implementation == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE
		                               ? std::move(std::get<PerfectHashLayout>(binding.program).bits)
		                               : vector<idx_t>());
		if (binding.register_operator) {
			binding.register_operator(generator.context, aggregate);
		}
		return aggregate;
	}
	case NativePhysicalImplementation::UNION_ALL:
	case NativePhysicalImplementation::UNION_DISTINCT:
	case NativePhysicalImplementation::EXCEPT_ALL:
	case NativePhysicalImplementation::EXCEPT_DISTINCT:
	case NativePhysicalImplementation::INTERSECT_ALL:
	case NativePhysicalImplementation::INTERSECT_DISTINCT: {
		ArenaLinkedList<reference<PhysicalOperator>> children(generator.ArenaRef());
		for (idx_t slot = 0; slot < node.children.size(); slot++) {
			children.push_back(child(slot));
		}
		return BuildNativeSetOperation(generator.context, generator, local.Cast<LogicalSetOperation>(), children);
	}
	case NativePhysicalImplementation::STREAMING_LIMIT:
		return BuildSelectedStreamingLimit(generator.context, generator, local.Cast<LogicalLimit>(), child(0));
	default:
		throw InternalException("Native selection changed after physical preflight");
	}
}

PhysicalOperator &NativePhysicalPlanBuilder::EmitStagedFilter(PhysicalPlanGenerator &generator, LogicalOperator &filter,
                                                              LogicalGet &get, const TableScanPlan &program) {
	if (!get.function.projection_pushdown) {
		throw InternalException("Staged source requires native projection support");
	}
	// Binding resolution is complete; emit the validated compact source in the Filter's output layout.
	get.projection_ids.clear();
	for (auto index : program.final_columns) {
		get.projection_ids.emplace_back(index);
	}
	get.types = filter.types;
	get.estimated_cardinality = filter.estimated_cardinality;
	auto &scan = generator.CreatePlan(get);
	if (filter.types.empty()) {
		if (scan.type != PhysicalOperatorType::TABLE_SCAN) {
			throw InternalException("Zero-output staged Filter requires a direct native source");
		}
		// Native Get's empty projection means identity; the selected Filter explicitly emits no columns.
		scan.types.clear();
	}
	return scan;
}

PhysicalOperator &NativePhysicalPlanBuilder::BuildSelectedJoin(PhysicalPlanGenerator &generator,
                                                               LogicalComparisonJoin &join,
                                                               NativePhysicalImplementation implementation,
                                                               PhysicalOperator &left, PhysicalOperator &right) {
	if (implementation == NativePhysicalImplementation::RECURSIVE_KEY_JOIN) {
		return BuildNativeRecursiveKeyJoin(generator.context, generator, join, left, right);
	}
	if (implementation == NativePhysicalImplementation::HASH_JOIN) {
		return generator.Make<PhysicalHashJoin>(join, left, right, std::move(join.conditions), join.join_type,
		                                        join.left_projection_map, join.right_projection_map,
		                                        std::move(join.mark_types), join.estimated_cardinality,
		                                        std::move(join.filter_pushdown));
	}
	if (implementation == NativePhysicalImplementation::IE_JOIN) {
		if (!generator.recursive_cte_tables.empty()) {
			throw InternalException("Selected IEJoin cannot run inside a recursive CTE");
		}
		return generator.Make<PhysicalIEJoin>(generator.context, join, left, right, std::move(join.conditions),
		                                      join.join_type, join.estimated_cardinality,
		                                      std::move(join.filter_pushdown));
	}
	if (implementation == NativePhysicalImplementation::PIECEWISE_MERGE_JOIN) {
		return generator.BuildPiecewiseMergeJoin(join, left, right);
	}
	auto pruned = generator.ExtractPrunedJoinProjection(join, left, right, join.join_type != JoinType::MARK, true);
	auto &result = generator.Make<PhysicalNestedLoopJoin>(generator.context, join, left, right,
	                                                      std::move(join.conditions), join.join_type,
	                                                      join.estimated_cardinality, std::move(join.filter_pushdown));
	return generator.RestorePrunedJoinProjection(join, result, std::move(pruned));
}

PhysicalOperator &NativePhysicalPlanBuilder::BuildSelectedAggregate(
    PhysicalPlanGenerator &generator, LogicalAggregate &aggregate, NativePhysicalImplementation implementation,
    PhysicalOperator &child, optional_ptr<const NativeLimitedDistinctPlan> limited, vector<idx_t> required_bits) {
	const bool ungrouped = implementation == NativePhysicalImplementation::UNGROUPED_AGGREGATE;
	auto &input = child;
	if (implementation == NativePhysicalImplementation::LIMITED_DISTINCT) {
		if (!limited) {
			throw InternalException("Missing frozen native limited distinct plan");
		}
		const auto &program = *limited;
		program.Validate(aggregate);
		auto &result = generator.Make<PhysicalLimitedDistinct>(aggregate.types, std::move(aggregate.groups),
		                                                       std::move(aggregate.expressions), program.limit,
		                                                       aggregate.estimated_cardinality);
		result.children.emplace_back(input);
		return result;
	}
	if (ungrouped) {
		auto &result =
		    generator.Make<PhysicalUngroupedAggregate>(aggregate.types, std::move(aggregate.expressions),
		                                               aggregate.estimated_cardinality, aggregate.distinct_validity);
		result.children.emplace_back(input);
		return result;
	}
	if (implementation == NativePhysicalImplementation::PARTITIONED_AGGREGATE) {
		vector<column_t> partition_columns;
		if (!PhysicalPlanGenerator::CanUsePartitionedAggregate(aggregate) ||
		    !PhysicalPlanGenerator::HasSingleValuePartitions(generator.context, aggregate.groups, input,
		                                                     partition_columns)) {
			throw InternalException("Selected native partitioned aggregate recipe is no longer legal");
		}
		auto &result = generator.Make<PhysicalPartitionedAggregate>(
		    generator.context, aggregate.types, std::move(aggregate.expressions), std::move(aggregate.groups),
		    std::move(partition_columns), aggregate.estimated_cardinality);
		result.children.emplace_back(input);
		return result;
	}
	if (implementation == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE) {
		auto &result = generator.Make<PhysicalPerfectHashAggregate>(
		    generator.context, aggregate.types, std::move(aggregate.expressions), std::move(aggregate.groups),
		    aggregate.group_stats, std::move(required_bits), aggregate.estimated_cardinality);
		result.children.emplace_back(input);
		return result;
	}
	auto &result = generator.Make<PhysicalHashAggregate>(
	    generator.context, aggregate.types, std::move(aggregate.expressions), std::move(aggregate.groups),
	    std::move(aggregate.grouping_sets), std::move(aggregate.grouping_functions), aggregate.estimated_cardinality,
	    TupleDataValidityType::CAN_HAVE_NULL_VALUES, aggregate.distinct_validity);
	result.children.emplace_back(input);
	return result;
}

} // namespace duckdb
