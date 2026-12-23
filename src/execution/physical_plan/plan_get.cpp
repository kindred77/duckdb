#include "duckdb/execution/native_scan_binding.hpp"
#include "duckdb/execution/operator/scan/physical_expression_scan.hpp"
#include "duckdb/execution/operator/scan/physical_dummy_scan.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/operator/projection/physical_tableinout_function.hpp"
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/function/table/table_scan.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/execution/operator/filter/physical_filter.hpp"

namespace duckdb {

static unique_ptr<TableFilterSet> MoveTableFilters(LogicalGet &get) {
	auto &table_filters = get.table_filters;
	// create the table filter map
	auto table_filter_set = make_uniq<TableFilterSet>();
	for (auto &entry : table_filters.ColumnFilters()) {
		table_filter_set->SetFilterByColumnIndex(entry.GetIndex(), entry.TakeFilter());
	}
	for (const auto &filter : table_filters.GetMultiColumnFilters()) {
		const auto &expression_filter = ExpressionFilter::GetExpressionFilter(*filter, "MoveTableFilters");
		for (auto column : expression_filter.column_indexes) {
			if (!column.IsValid() || column >= get.GetColumnIds().size()) {
				throw InternalException("Multi-column filter column is out of range");
			}
		}
		// Validate the visible scan inputs; the private predicate references optional-function arguments.
		ExpressionIterator::VisitExpression<BoundReferenceExpression>(
		    *expression_filter.expr, [&](const BoundReferenceExpression &ref) {
			    if (ref.Index() >= expression_filter.column_indexes.size() ||
			        ref.GetReturnType() !=
			            get.GetColumnType(get.GetColumnIndex(expression_filter.column_indexes[ref.Index()]))) {
				    throw InternalException("Multi-column filter input type does not match its scan column");
			    }
		    });
		table_filter_set->PushMultiColumnFilter(expression_filter.Copy());
	}
	return table_filter_set;
}

PhysicalOperator &
PhysicalPlanGenerator::CreateTableInOutPlan(LogicalGet &op, optional_ptr<const NativeTableInOutInputPlan> input_plan) {
	auto column_ids = op.GetColumnIds();
	auto &child = ResolveAndPlan(*op.children[0]);
	return BuildNativeTableInOut(context, *this, op, child, std::move(column_ids), input_plan);
}

PhysicalOperator &BuildNativeTableInOut(ClientContext &context, PhysicalPlanGenerator &generator, LogicalGet &op,
                                        PhysicalOperator &input, vector<ColumnIndex> column_ids,
                                        optional_ptr<const NativeTableInOutInputPlan> input_plan) {
	reference<PhysicalOperator> child = input;
	auto &child_types = child.get().types;

	shared_ptr<const NativeTableInOutInputPlan> prepared;
	if (!input_plan) {
		prepared = NativeTableInOutInputPlan::Prepare(context, child_types, op.input_table_types);
		input_plan = *prepared;
	}
	input_plan->Validate(child_types, op.input_table_types);
	if (!input_plan->expressions.empty()) {
		auto &projection = generator.Make<PhysicalProjection>(input_plan->types, input_plan->CopyExpressions(),
		                                                      child.get().estimated_cardinality);
		projection.children.push_back(child);
		child = projection;
	}

	unique_ptr<TableFilterSet> table_filters;
	if (op.table_filters.HasFilters()) {
		table_filters = MoveTableFilters(op);
	}
	vector<idx_t> projection_indices;
	for (auto &projection_id : op.projection_ids) {
		projection_indices.push_back(projection_id);
	}
	optional_idx ordinality_idx;
	if (op.ordinality_idx.IsValid()) {
		auto output_count = projection_indices.empty() ? column_ids.size() : projection_indices.size();
		for (idx_t output_idx = 0; output_idx < output_count; output_idx++) {
			auto column_idx = projection_indices.empty() ? output_idx : projection_indices[output_idx];
			if (column_ids[column_idx].GetPrimaryIndex() == op.ordinality_idx.GetIndex()) {
				ordinality_idx = output_idx;
				// the operator produces the ordinality column, not the function:
				// present the position as an empty column so strict functions do not reject it
				column_ids[column_idx] = ColumnIndex(COLUMN_IDENTIFIER_EMPTY);
				break;
			}
		}
	}
	bool table_input = false;
	const auto &signature = op.function.GetSignature();
	for (idx_t i = 0; i < signature.GetPositionalParameterCount(); i++) {
		if (signature.GetParameter(i).GetType().id() == LogicalTypeId::TABLE) {
			table_input = true;
			break;
		}
	}
	if (!op.projected_input.empty() && op.function.in_out_function_final) {
		throw NotImplementedException("Table in-out function %s has a finalize step, which is not supported for "
		                              "input that is correlated with an outer query",
		                              op.function.GetName());
	}
	auto &table_in_out = generator.Make<PhysicalTableInOutFunction>(
	    op.types, op.function, std::move(op.bind_data), column_ids, std::move(projection_indices),
	    std::move(table_filters), op.estimated_cardinality, std::move(op.projected_input));
	table_in_out.children.push_back(child);
	auto &cast_table_in_out = table_in_out.Cast<PhysicalTableInOutFunction>();
	cast_table_in_out.ordinality_idx = ordinality_idx;
	cast_table_in_out.table_input = table_input;
	return table_in_out;
}

bool NeedsNativeScanProjection(const vector<ColumnIndex> &column_ids, idx_t returned_columns) {
	if (column_ids.size() != returned_columns) {
		return true;
	}
	for (idx_t i = 0; i < column_ids.size(); i++) {
		if (column_ids[i].GetPrimaryIndex() != i) {
			return true;
		}
	}
	return false;
}

static unique_ptr<NativeScanBinding> PrepareScanLayout(LogicalGet &op, unique_ptr<TableFilterSet> filters) {
	auto binding = make_uniq<NativeScanBinding>();
	auto &table_filters = binding->filters;
	table_filters = std::move(filters);
	const auto &column_ids = op.GetColumnIds();
	auto &projection_ids = op.projection_ids;
	// A filter re-created above the scan must reference the scan's output layout: every column in order without
	// projection pushdown, column_ids when projection_ids is empty, projection_ids otherwise
	// (see LogicalGet::ResolveTypes).
	const bool scan_emits_all_columns = !op.function.projection_pushdown;
	const bool scan_emits_column_ids = !scan_emits_all_columns && projection_ids.empty();
	// the columns of the get, before those that only a filter reads are added to the scan
	const auto returned_column_count = projection_ids.size();

	if (table_filters && op.function.supports_pushdown_type) {
		auto &select_list = binding->residual;
		unordered_set<ProjectionIndex> to_remove;

		for (auto &entry : table_filters->ColumnFilters()) {
			auto filter_idx = entry.GetIndex();
			auto &filter_expr = entry.Filter();
			auto &column_idx = op.GetColumnIndex(filter_idx);
			auto column_id = column_idx.GetPrimaryIndex();
			if (!op.function.supports_pushdown_type(*op.bind_data, column_id)) {
				auto &column_type = op.GetColumnType(column_idx);
				idx_t filter_column;
				if (scan_emits_all_columns) {
					filter_column = column_id;
				} else if (scan_emits_column_ids) {
					filter_column = filter_idx.GetIndex();
				} else {
					optional_idx column_id_filter;
					for (idx_t i = 0; i < projection_ids.size(); i++) {
						if (column_ids[projection_ids[i]] == column_idx) {
							column_id_filter = i;
							break;
						}
					}
					if (!column_id_filter.IsValid()) {
						projection_ids.push_back(filter_idx);
						column_id_filter = projection_ids.size() - 1;
					}
					filter_column = column_id_filter.GetIndex();
				}
				auto column = make_uniq<BoundReferenceExpression>(column_type, filter_column);
				select_list.push_back(filter_expr.ToExpression(*column));
				to_remove.insert(filter_idx);
			}
		}
		for (auto &col : to_remove) {
			table_filters->RemoveFilterByColumnIndex(col);
		}
	}
	op.ResolveOperatorTypes();
	binding->pushdown = op.function.projection_pushdown;
	binding->scan_types = binding->pushdown ? op.types : op.returned_types;
	if (!binding->pushdown) {
		if (!NeedsNativeScanProjection(column_ids, op.returned_types.size())) {
			return binding;
		}
		binding->project = true;
		auto &types = binding->output_types;
		auto &expressions = binding->projection;
		for (auto &column_id : column_ids) {
			if (column_id.IsVirtualColumn()) {
				throw NotImplementedException("Virtual columns require projection pushdown");
			} else {
				auto col_id = column_id.GetPrimaryIndex();
				auto type = op.returned_types[col_id];
				types.push_back(type);
				expressions.push_back(make_uniq<BoundReferenceExpression>(type, col_id));
			}
		}
		return binding;
	}
	for (auto &id : projection_ids) {
		binding->projection_ids.push_back(id);
	}
	if (!binding->residual.empty() && projection_ids.size() != returned_column_count) {
		binding->project = true;
		for (idx_t i = 0; i < returned_column_count; i++) {
			binding->output_types.push_back(binding->scan_types[i]);
			binding->projection.push_back(make_uniq<BoundReferenceExpression>(binding->scan_types[i], i));
		}
	}
	return binding;
}

unique_ptr<NativeScanBinding> PrepareNativeScan(LogicalGet &op) {
	if (!op.children.empty() || !op.projected_input.empty()) {
		throw InternalException("Selected scan cannot have table inputs");
	}
	auto binding = PrepareScanLayout(op, op.table_filters.HasFilters() ? MoveTableFilters(op) : nullptr);
	if (binding->project) {
		op.types = binding->output_types;
	}
	return binding;
}

static PhysicalOperator &EmitScanLayout(PhysicalPlanGenerator &generator, LogicalGet &op, NativeScanBinding &binding) {
	auto &scan = generator.Make<PhysicalTableScan>(
	    binding.scan_types, op.function, std::move(op.bind_data), op.returned_types, op.GetColumnIds(),
	    std::move(binding.projection_ids), IdentifiersToStrings(op.names), std::move(binding.filters),
	    op.estimated_cardinality, std::move(op.extra_info), std::move(op.parameters), std::move(op.virtual_columns));
	if (binding.pushdown) {
		scan.Cast<PhysicalTableScan>().dynamic_filters = op.dynamic_filters;
	}
	reference<PhysicalOperator> result = scan;
	if (!binding.residual.empty()) {
		auto &filter =
		    generator.Make<PhysicalFilter>(binding.scan_types, std::move(binding.residual), op.estimated_cardinality);
		filter.children.push_back(scan);
		result = filter;
	}
	if (binding.project) {
		auto &projection = generator.Make<PhysicalProjection>(std::move(binding.output_types),
		                                                      std::move(binding.projection), op.estimated_cardinality);
		projection.children.push_back(result);
		return projection;
	}
	return result.get();
}

PhysicalOperator &EmitNativeScan(PhysicalPlanGenerator &generator, LogicalGet &op, NativeScanBinding &binding) {
	if (op.function.dependency) {
		op.function.dependency(generator.dependencies, op.bind_data.get());
	}
	return EmitScanLayout(generator, op, binding);
}

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalGet &op) {
	if (!op.children.empty()) {
		return CreateTableInOutPlan(op, nullptr);
	}

	if (!op.projected_input.empty()) {
		throw InternalException("LogicalGet::project_input can only be set for table-in-out functions");
	}

	unique_ptr<TableFilterSet> table_filters;
	if (op.table_filters.HasFilters()) {
		table_filters = MoveTableFilters(op);
	}

	if (op.function.dependency) {
		op.function.dependency(dependencies, op.bind_data.get());
	}

	auto binding = PrepareScanLayout(op, std::move(table_filters));
	return EmitScanLayout(*this, op, *binding);
}

} // namespace duckdb
