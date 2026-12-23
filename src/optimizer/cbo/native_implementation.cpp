#include "duckdb/optimizer/cbo/native_family.hpp"
#include "duckdb/optimizer/cbo/rule_registry.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/operator/join/physical_nested_loop_join.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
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
#include "duckdb/planner/operator/logical_pivot.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"
#include "duckdb/planner/operator/logical_delim_get.hpp"
#include "duckdb/optimizer/cbo/native_implementation.hpp"
#include "duckdb/planner/logical_operator_repeatability.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/common/unordered_set.hpp"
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

const char *NativeAdmission::Rejection(const LogicalOperator &op, NativePhysicalImplementation implementation,
                                       idx_t child_count) {
	idx_t arity = 1;
	LogicalOperatorType expected;
	switch (implementation) {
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
	case NativePhysicalImplementation::RECURSIVE_UNION_ALL:
	case NativePhysicalImplementation::RECURSIVE_UNION:
		expected = LogicalOperatorType::LOGICAL_RECURSIVE_CTE;
		arity = 2;
		break;
	case NativePhysicalImplementation::MATERIALIZED_CTE:
		expected = LogicalOperatorType::LOGICAL_MATERIALIZED_CTE;
		arity = 2;
		break;
	default:
		if (auto rule = DefaultImplementationRules().FindImplementation(NativeFamily(implementation))) {
			if (rule->reject) {
				return rule->reject(op, child_count);
			}
		}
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
	if (expected == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
		auto &cte = op.Cast<LogicalRecursiveCTE>();
		if ((cte.key_targets.empty() ? !cte.payload_aggregates.empty()
		                             : cte.key_targets.size() + cte.payload_aggregates.size() != cte.column_count) ||
		    cte.correlated_columns.size() >= cte.column_count || cte.internal_types.size() != cte.column_count ||
		    cte.union_all != (implementation == NativePhysicalImplementation::RECURSIVE_UNION_ALL)) {
			return "Unsupported native recursive CTE layout or mode";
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
	return nullptr;
}

bool NativeAdmission::IsSupported(const LogicalOperator &op, NativePhysicalImplementation implementation,
                                  idx_t child_count) {
	return NativeAdmission::Rejection(op, implementation, child_count) == nullptr;
}

bool NativeAdmission::HasValidDelimScopes(ClientContext &context, const LogicalOperator &root) {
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

} // namespace duckdb
