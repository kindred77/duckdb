#include "binding_validation.hpp"
#include "duckdb/common/tree_renderer.hpp"
#include "duckdb/execution/operator/aggregate/physical_limited_distinct.hpp"
#include "duckdb/execution/operator/projection/physical_tableinout_function.hpp"
#include "duckdb/optimizer/cbo/operators/physical_statement.hpp"
#include "duckdb/execution/projection_plan.hpp"
#include "duckdb/optimizer/cbo/operators/access_mapping.hpp"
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
void cbo::ValidateCTEScopes(ClientContext &context, LogicalOperator &logical) {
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

void cbo::ValidateDelimScopes(ClientContext &context, LogicalOperator &logical) {
	if (!NativeAdmission::HasValidDelimScopes(context, logical)) {
		throw InvalidInputException("Selected Delim scan is outside its producer scope");
	}
}
void cbo::NativeExecutionMapping::ValidateOrigin(PhysicalExpression &node, LogicalOperator &logical) {
	auto &binding = NativeBinding(node);
	if (!binding.covered.empty()) {
		throw InternalException("Unexpected physical coverage on a native operator");
	}

	if (auto rejection = NativeAdmission::Rejection(logical, binding.implementation, node.children.size())) {
		throw NotImplementedException("%s", rejection);
	}
	if (NativeImplementation(node.op->family) != binding.implementation ||
	    !node.op->AcceptsArity(node.children.size())) {
		throw InternalException("Selected physical operator changed before sealing");
	}
}
void cbo::NativeExecutionMapping::Validate(BindingValidation &preflight, PhysicalExpression &node,
                                           LogicalOperator &logical) const {
	ValidateOrigin(node, logical);
	ValidateLocal(preflight, node, logical);
}

namespace {
using cbo::SelectedProgram;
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

void ValidateTopKeyPairs(ClientContext &context, LogicalOperator &logical) {
	vector<NativeTopKeyPair> pairs;
	if (!GroupByTopKey::DescribeExistingPairs(
	        logical, pairs, [&]() { context.InterruptCheck(); }, false)) {
		throw InternalException("Native physical graph contains an unpaired TopKey filter");
	}
}
bool PreflightSelectedNode(ClientContext &context, cbo::PhysicalExpression &node, LogicalOperator &logical,
                           cbo::BindingValidation &preflight) {
	auto &binding = NativeBinding(node);
	context.InterruptCheck();
	if (!node.op || node.op->family != binding.physical_operator) {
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
	if (binding.covered.empty() && logical.children.size() != node.children.size()) {
		throw InternalException("Selected physical layout changed during preflight");
	}
	if (node.mapping) {
		node.mapping->Validate(preflight, node, logical);
	} else {
		cbo::NativeExecutionMapping::ValidateOrigin(node, logical);
		switch (binding.implementation) {
		case NativePhysicalImplementation::WINDOW:
			ValidateWindowInput(SelectedProgram<NativeWindowRecipe>(node, "Missing frozen native Window program"),
			                    logical);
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
			preflight.CheckGraph(ValidateTopKeyPairs);
			break;
		case NativePhysicalImplementation::RECURSIVE_UNION_ALL:
		case NativePhysicalImplementation::RECURSIVE_UNION:
		case NativePhysicalImplementation::DELIM_SCAN:
		case NativePhysicalImplementation::ORDER:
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
			preflight.CheckGraph(cbo::ValidateCTEScopes);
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
		default:
			throw NotImplementedException("Selected implementation has no direct physical construction yet");
		}
	}
	if (logical.type == LogicalOperatorType::LOGICAL_DELIM_GET ||
	    logical.type == LogicalOperatorType::LOGICAL_DELIM_JOIN) {
		preflight.CheckGraph(cbo::ValidateDelimScopes);
	}
	bool has_side_effects = false;
	bool repeatable = true;
	reference<LogicalOperator> current(logical);
	for (idx_t depth = 0;; depth++) {
		auto &part = current.get();
		has_side_effects |= part.HasLocalSideEffects();
		repeatable &= ClassifyLogicalOperatorLocalRepeatability(part) == LogicalOperatorRepeatability::REPEATABLE;
		if (depth == binding.covered.size()) {
			break;
		}
		if (part.children.size() != 1) {
			throw InternalException("Invalid physical coverage path");
		}
		current = *part.children.at(0);
	}
	if (current.get().children.size() != node.children.size()) {
		throw InternalException("Selected physical coverage changed before sealing");
	}
	preflight.ancestors.push_back({node, logical});
	for (idx_t slot = 0; slot < node.children.size(); slot++) {
		has_side_effects |=
		    PreflightSelectedNode(context, *node.children[slot], *current.get().children[slot], preflight);
	}
	preflight.ancestors.pop_back();
	node.subtree_has_side_effects = has_side_effects;
	node.repeatable = repeatable && !has_side_effects;
	return has_side_effects;
}
} // namespace

void cbo::BindingValidation::Resolve(LogicalOperator &logical) {
	for (auto check : checks) {
		check.get()(context, logical);
	}
	for (auto &bind : bindings) {
		context.InterruptCheck();
		bind();
	}
	ResolveNativePlanBindings(context, logical);
	for (auto &input : independent_inputs) {
		context.InterruptCheck();
		ResolveNativePlanColumns(context, input.get());
		input.get().estimated_cardinality = input.get().EstimateCardinality(context);
	}
	for (auto &input : prepared_inputs) {
		context.InterruptCheck();
		input.get().estimated_cardinality = input.get().EstimateCardinality(context);
	}
	logical.estimated_cardinality = logical.EstimateCardinality(context);
}

static void FreezeSelectedBindings(ClientContext &context, cbo::PhysicalExpression &node) {
	context.InterruptCheck();
	if (!node.mapping || !node.mapping->CoversInputs()) {
		for (auto &child : node.children) {
			FreezeSelectedBindings(context, *child);
		}
	}
	if (auto mapping = node.mapping) {
		mapping->Seal(context, node);
	}
}

cbo::SealedPhysicalPlan NativePlanSelection::Seal(ClientContext &context, cbo::PhysicalPlan plan) {
	auto &selected = plan.root;
	selected = NativePlanSelection::WithLogicalView(
	    std::move(selected),
	    [&](cbo::PhysicalExpression &root, LogicalOperator &logical) {
		    cbo::BindingValidation preflight(context);
		    PreflightSelectedNode(context, root, logical, preflight);
		    preflight.Resolve(logical);
	    },
	    [&]() { context.InterruptCheck(); });
	FreezeSelectedBindings(context, *selected);
	return cbo::SealedPhysicalPlan(context, std::move(plan));
}

} // namespace duckdb
