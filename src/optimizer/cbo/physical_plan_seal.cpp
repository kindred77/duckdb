#include "duckdb/optimizer/cbo/hash_join_execution.hpp"
#include "duckdb/common/tree_renderer.hpp"
#include "duckdb/execution/operator/aggregate/physical_limited_distinct.hpp"
#include "duckdb/execution/operator/projection/physical_tableinout_function.hpp"
#include "duckdb/optimizer/cbo/operators/physical_statement.hpp"
#include "duckdb/execution/projection_plan.hpp"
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
#include "duckdb/execution/top_key_plan.hpp"
#include "duckdb/execution/top_n_plan.hpp"
#include "duckdb/optimizer/group_by_top_key.hpp"
#include "duckdb/execution/sample_plan.hpp"
#include "duckdb/optimizer/cbo/native_implementation.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include "duckdb/optimizer/cbo/native_operator_view.hpp"
#include "duckdb/planner/logical_operator_repeatability.hpp"
#include "duckdb/execution/window_plan.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/planner/operator/list.hpp"

#include <limits>

namespace duckdb {
static const cbo::PhysicalExpression &StagedFilterSource(const cbo::PhysicalExpression &node) {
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
	const auto program = NativeBinding(node).Find<Program>();
	if (!program || !*program) {
		throw InternalException("%s", error);
	}
	return **program;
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
	if (auto rejection = NativeAdmission::Rejection(logical, binding.implementation, node.children.size())) {
		throw NotImplementedException("%s", rejection);
	}
	if (!node.op || (node.op->family != binding.physical_operator ||
	                 NativeImplementation(node.op->family) != binding.implementation ||
	                 !node.op->AcceptsArity(node.children.size()))) {
		throw InternalException("Selected physical operator changed before sealing");
	}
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
		const auto program = binding.Find<NativeLimitedDistinctPlan>();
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
		const auto scan = binding.Find<TableScanPlan>();
		if ((scan && *scan) || (!scan && binding.parameters)) {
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
			if (binding.parameters) {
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
		    binding.Find<cbo::FilterImplementation>()) {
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
		if (binding.parameters) {
			throw InternalException("Unexpected frozen program on the selected implementation");
		}
		break;
	case NativePhysicalImplementation::MATERIALIZED_CTE: {
		const auto &program = SelectedProgram<NativeCTEParameters>(node, "Missing frozen native CTE parameters");
		const auto materialized = binding.physical_operator.index == native_family::MATERIALIZED;
		const auto policy = materialized ? CTEExecutionPolicy::MATERIALIZE : CTEExecutionPolicy::ADAPTIVE;
		if ((!materialized && binding.physical_operator != NativeFamily(binding.implementation)) ||
		    program.execution_policy != policy) {
			throw InternalException("Frozen native CTE program differs from the selected CTE execution policy");
		}
		program.Validate(context, logical.Cast<LogicalMaterializedCTE>());
		preflight.has_cte = true;
		break;
	}
	case NativePhysicalImplementation::EXPLAIN: {
		if (binding.parameters) {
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
		if (binding.parameters || types.empty()) {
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
		if (binding.parameters || types.size() != columns.PhysicalColumnCount()) {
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
		if (binding.parameters) {
			throw InternalException("Unexpected frozen program on a selected export");
		}
		break;
	case NativePhysicalImplementation::SET_VARIABLE:
		if (binding.parameters || logical.children[0]->types.size() != 1) {
			throw InternalException("Selected variable assignment requires a single input column");
		}
		break;
	case NativePhysicalImplementation::VACUUM: {
		auto &vacuum = logical.Cast<LogicalVacuum>();
		const auto &types = logical.children[0]->types;
		if (binding.parameters || types.size() != vacuum.column_id_map.size()) {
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
		if (binding.parameters || types.size() != 1 || types[0].id() != LogicalTypeId::VARCHAR) {
			throw InternalException("Selected query enum requires a single VARCHAR input");
		}
		break;
	}
	case NativePhysicalImplementation::COPY_TO_FILE: {
		auto &copy = logical.Cast<LogicalCopyToFile>();
		const auto &types = logical.children[0]->types;
		if (binding.parameters || types.size() != copy.expected_types.size() || copy.names.size() != types.size()) {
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
		if (binding.parameters) {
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
		if (binding.parameters) {
			throw InternalException("Unexpected frozen program on a selected set operation");
		}
		for (auto &child : logical.children) {
			if (child->types != logical.children[0]->types) {
				throw InvalidInputException("Type mismatch for SET OPERATION");
			}
		}
		break;
	case NativePhysicalImplementation::PARTITIONED_AGGREGATE:
		if (binding.parameters ||
		    binding.Prepare<AggregateExecution>().partition_columns.size() !=
		        logical.Cast<LogicalAggregate>().groups.size() ||
		    !PhysicalPlanGenerator::CanUsePartitionedAggregate(logical.Cast<LogicalAggregate>())) {
			throw InternalException("Selected native partitioned aggregate has an invalid static layout");
		}
		break;
	case NativePhysicalImplementation::PERFECT_HASH_AGGREGATE: {
		vector<idx_t> bits;
		if (binding.parameters ||
		    !PhysicalPlanGenerator::CanUsePerfectHashAggregate(context, logical.Cast<LogicalAggregate>(), bits)) {
			throw InternalException("Selected native perfect hash aggregate has an invalid static layout");
		}
		binding.Prepare<AggregateExecution>().bits = std::move(bits);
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
		auto &get = NativeBinding(StagedFilterSource(node)).local_operator->Cast<LogicalGet>();
		if (!get.function.projection_pushdown) {
			throw InternalException("Staged source requires native projection support");
		}
		get.projection_ids.clear();
		for (auto index : binding.Require<TableScanPlan>()->final_columns) {
			get.projection_ids.emplace_back(index);
		}
		get.types = binding.local_operator->types;
		get.estimated_cardinality = binding.local_operator->estimated_cardinality;
		auto &scan = *binding.Prepare<ScanExecution>(get).scan;
		if (binding.local_operator->types.empty() && (scan.project || !scan.residual.empty())) {
			throw InternalException("Zero-output staged Filter requires a direct native source");
		}
		return;
	}
	for (auto &child : node.children) {
		FreezeSelectedBindings(context, *child);
	}
	if (binding.implementation == NativePhysicalImplementation::PUBLISHED) {
		binding.Prepare<PublishedExecution>().factory =
		    node.op->TryCast<cbo::PublishedOperator>()->version.bind(context, *binding.local_operator, binding.covered);
		if (!binding.Prepare<PublishedExecution>().factory) {
			throw InvalidInputException("Selected publication version unavailable");
		}
		return;
	}
	switch (binding.implementation) {
	case NativePhysicalImplementation::TABLE_SCAN:
	case NativePhysicalImplementation::STAGED_TABLE_SCAN:
	case NativePhysicalImplementation::LOOKUP_TABLE_SCAN:
		binding.Prepare<ScanExecution>(binding.local_operator->Cast<LogicalGet>());
		break;
	case NativePhysicalImplementation::FILTER: {
		auto &filter = binding.local_operator->Cast<LogicalFilter>();
		auto choice = binding.Find<cbo::FilterImplementation>();
		binding.Prepare<FilterExecution>().filter = PrepareNativeFilter(filter, choice != nullptr);
		if (choice) {
			vector<unique_ptr<Expression>> terms;
			for (auto &expr : filter.expressions) {
				terms.push_back(expr->Copy());
			}
			auto predicate = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(terms));
			binding.Prepare<FilterExecution>().filter.selected = (*choice)->bind(context, *predicate);
			if (!binding.Prepare<FilterExecution>().filter.selected) {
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

		auto &input = binding.Prepare<AggregateExecution>();
		input.projection = PrepareAggregateProjection(context, aggregate.expressions, aggregate.groups,
		                                              aggregate.grouping_sets, !ungrouped);
		const auto known = node.children.at(0)->known_rows;
		const auto rows = known.IsValid() ? std::optional<double>(known.GetIndex()) : std::nullopt;
		if (!input.projection.expressions.empty() &&
		    binding.implementation != NativePhysicalImplementation::LIMITED_DISTINCT) {
			input.register_projection = cbo::BindProjection(context, input.projection.expressions, rows);
		}
		if (ungrouped) {
			input.register_operator = cbo::BindSummary(context, aggregate.expressions, rows);
		}
		break;
	}
	case NativePhysicalImplementation::HASH_JOIN:
	case NativePhysicalImplementation::DELIM_HASH_JOIN: {
		auto &join = binding.local_operator->Cast<LogicalComparisonJoin>();
		const auto &probe = *node.children.at(0);
		const auto &build = *node.children.at(1);
		cbo::ExecutionRegistration registration;
		if (binding.implementation == NativePhysicalImplementation::HASH_JOIN) {
			auto rows = probe.known_rows;
			registration = cbo::BindHashJoin(context, join,
			                                 rows.IsValid() ? std::optional<double>(rows.GetIndex()) : std::nullopt);
		}
		const auto &probe_types = NativeBinding(probe).local_operator->types;
		const auto &build_types = NativeBinding(build).local_operator->types;
		PreparedHashJoin layout(probe_types, build_types, std::move(join.conditions), join.join_type,
		                        join.left_projection_map, join.right_projection_map, std::move(join.mark_types),
		                        std::move(join.filter_pushdown));
		binding.Prepare<cbo::HashJoinExecution>(std::move(layout), std::move(registration), probe_types, build_types);
		break;
	}
	case NativePhysicalImplementation::PROJECTION: {
		auto &projection = binding.local_operator->Cast<LogicalProjection>();
		auto &input = *node.children.at(0);
		auto omit = CanOmitNativeProjection(projection, NativeBinding(input).local_operator->types);
		if (binding.Prepare<ProjectionExecution>().omit && *binding.Prepare<ProjectionExecution>().omit != omit) {
			throw InternalException("Selected projection changed its priced layout before sealing");
		}
		binding.Prepare<ProjectionExecution>().omit = omit;
		if (!omit) {
			auto rows = input.known_rows;
			binding.Prepare<ProjectionExecution>().register_operator =
			    cbo::BindProjection(context, projection.expressions,
			                        rows.IsValid() ? std::optional<double>(rows.GetIndex()) : std::nullopt);
		}
		break;
	}
	default:
		break;
	}
}

cbo::SealedPhysicalPlan NativePlanSelection::Seal(ClientContext &context, cbo::PhysicalPlan plan) {
	auto &selected = plan.root;
	selected = NativePlanSelection::WithLogicalView(
	    std::move(selected),
	    [&](cbo::PhysicalExpression &root, LogicalOperator &logical) {
		    SelectedPreflight preflight;
		    PreflightSelectedNode(context, root, logical, preflight);
		    if (preflight.has_delim && !NativeAdmission::HasValidDelimScopes(context, logical)) {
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

} // namespace duckdb
