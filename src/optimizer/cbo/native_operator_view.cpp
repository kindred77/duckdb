#include "duckdb/optimizer/cbo/native_operator_view.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"

namespace duckdb {

static vector<unique_ptr<Expression>> CopyMemoExpressions(const vector<unique_ptr<Expression>> &source) {
	vector<unique_ptr<Expression>> result;
	for (auto &expression : source) {
		result.push_back(expression->Copy());
	}
	return result;
}

void NativeOperatorSnapshot::Validate(const LogicalOperator &node) {
	switch (node.type) {
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
	case LogicalOperatorType::LOGICAL_PROJECTION:
	case LogicalOperatorType::LOGICAL_FILTER:
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		return;
	case LogicalOperatorType::LOGICAL_GET: {
		auto &get = node.Cast<LogicalGet>();
		if (!get.children.empty() || !get.projected_input.empty() || !get.input_table_types.empty()) {
			throw NotImplementedException("Memo has no table-in-out scan snapshot trait");
		}
		if (get.bind_info || get.dynamic_filters) {
			throw NotImplementedException("Memo cannot snapshot opaque or live scan state");
		}
		return;
	}
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		if (node.Cast<LogicalComparisonJoin>().filter_pushdown) {
			throw NotImplementedException("Memo cannot capture join filter construction state");
		}
		return;
	default:
		throw NotImplementedException("Memo has no native snapshot trait for %s", node.GetName());
	}
}

CapturedNativeOperator NativeOperatorSnapshot::Capture(unique_ptr<LogicalOperator> node) {
	Validate(*node);
	CapturedNativeOperator result;
	result.snapshot = make_uniq<NativeOperatorSnapshot>();
	result.snapshot->bindings = node->GetColumnBindings();
	for (auto &child : node->children) {
		result.snapshot->child_bindings.push_back(child->GetColumnBindings());
		result.snapshot->child_types.push_back(child->types);
	}
	result.children = std::move(node->children);
	result.snapshot->node = std::move(node);
	result.snapshot->CloneForMaterialization();
	return result;
}

unique_ptr<LogicalOperator> NativeOperatorSnapshot::CloneForMaterialization() const {
	unique_ptr<LogicalOperator> result;
	switch (node->type) {
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		result = make_uniq<LogicalDummyScan>(node->Cast<LogicalDummyScan>().table_index);
		break;
	case LogicalOperatorType::LOGICAL_PROJECTION:
		result = make_uniq<LogicalProjection>(node->Cast<LogicalProjection>().table_index,
		                                      vector<unique_ptr<Expression>> {});
		break;
	case LogicalOperatorType::LOGICAL_FILTER:
		result = make_uniq<LogicalFilter>();
		result->Cast<LogicalFilter>().projection_map = node->Cast<LogicalFilter>().projection_map;
		break;
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		result = make_uniq<LogicalCrossProduct>(nullptr, nullptr);
		result->children.clear();
		break;
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
		auto &source = node->Cast<LogicalComparisonJoin>();
		auto join = make_uniq<LogicalComparisonJoin>(source.join_type);
		join->mark_index = source.mark_index;
		join->left_projection_map = source.left_projection_map;
		join->right_projection_map = source.right_projection_map;
		join->mark_types = source.mark_types;
		join->duplicate_eliminated_columns = CopyMemoExpressions(source.duplicate_eliminated_columns);
		join->delim_flipped = source.delim_flipped;
		for (auto &condition : source.conditions) {
			join->conditions.push_back(condition.Copy());
		}
		result = std::move(join);
		break;
	}
	case LogicalOperatorType::LOGICAL_GET: {
		auto &source = node->Cast<LogicalGet>();
		cow_ptr<FunctionData> data;
		if (source.bind_data) {
			data = cow_ptr<FunctionData>(source.bind_data->Copy());
		}
		auto get = make_uniq<LogicalGet>(source.table_index, source.function, std::move(data), source.returned_types,
		                                 source.names, source.virtual_columns);
		get->bind_info = source.bind_info;
		get->projection_ids = source.projection_ids;
		get->SetColumnIds(vector<ColumnIndex>(source.GetColumnIds()));
		get->table_filters = std::move(*source.table_filters.Copy());
		get->parameters = source.parameters;
		get->named_parameters = source.named_parameters;
		get->source_ordinality = source.source_ordinality;
		get->input_table_types = source.input_table_types;
		get->input_table_names = source.input_table_names;
		get->projected_input = source.projected_input;
		get->extra_info.file_filters = source.extra_info.file_filters;
		get->extra_info.total_files = source.extra_info.total_files;
		get->extra_info.filtered_files = source.extra_info.filtered_files;
		if (source.extra_info.file_filter_expressions) {
			get->extra_info.file_filter_expressions = CopyMemoExpressions(*source.extra_info.file_filter_expressions);
		}
		if (source.extra_info.sample_options) {
			get->extra_info.sample_options = source.extra_info.sample_options->Copy();
		}
		get->has_pushed_projection = source.has_pushed_projection;
		if (source.at_clause) {
			get->at_clause = make_uniq<BoundAtClause>(source.at_clause->Unit(), source.at_clause->GetValue());
		}
		get->dynamic_filters = source.dynamic_filters;
		get->ordinality_idx = source.ordinality_idx;
		if (source.row_group_order_options) {
			get->row_group_order_options = make_uniq<RowGroupOrderOptions>(*source.row_group_order_options);
		}
		get->scan_partition_indices = source.scan_partition_indices;
		result = std::move(get);
		break;
	}
	default:
		throw InternalException("Unsupported captured Memo node");
	}
	result->expressions = CopyMemoExpressions(node->expressions);
	result->types = node->types;
	result->estimated_cardinality = node->estimated_cardinality;
	result->has_estimated_cardinality = node->has_estimated_cardinality;
	return result;
}

const LogicalOperator &NativeOperatorSnapshot::Operator() const {
	return *node;
}

const vector<ColumnBinding> &NativeOperatorSnapshot::Bindings() const {
	return bindings;
}

const vector<vector<ColumnBinding>> &NativeOperatorSnapshot::ChildBindings() const {
	return child_bindings;
}

const vector<vector<LogicalType>> &NativeOperatorSnapshot::ChildTypes() const {
	return child_types;
}

bool NativeOperatorSnapshot::RequiresOccurrence() const {
	return node->type == LogicalOperatorType::LOGICAL_GET || node->HasVolatileExpressions() || node->HasSideEffects();
}

} // namespace duckdb
