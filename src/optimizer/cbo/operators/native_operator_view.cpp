#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/planner/operator/logical_pivot.hpp"
#include "duckdb/planner/operator/logical_column_data_get.hpp"
#include "duckdb/optimizer/cbo/base/native_scalar_walk.hpp"
#include "duckdb/optimizer/cbo/operators/native_operator_view.hpp"
#include "duckdb/optimizer/cbo/base/native_filter_properties.hpp"
#include "duckdb/optimizer/projection_batch.hpp"
#include "duckdb/function/scalar/string_cost.hpp"
#include "duckdb/function/scalar/projection_cost.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_top_key_filter.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/planner/operator/logical_unnest.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/operator/logical_sample.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_delim_get.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/operator/logical_positional_join.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"

#include "duckdb/planner/operator/logical_set_operation.hpp"

namespace duckdb {

static vector<unique_ptr<Expression>> CopyExpressions(const vector<unique_ptr<Expression>> &source) {
	vector<unique_ptr<Expression>> result;
	for (auto &expression : source) {
		result.push_back(expression->Copy());
	}
	return result;
}

static bool IsCapturedDynamicHint(const Expression &expression) {
	if (expression.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return false;
	}
	auto &function = expression.Cast<BoundFunctionExpression>();
	return function.Function().GetName() == OptionalFilterScalarFun::NAME && function.BindInfo() &&
	       ExpressionFilter::ContainsInternalFunction(function, DynamicFilterScalarFun::NAME);
}

static void ValidateCapturedScanFilter(const Expression &expression) {
	if (IsCapturedDynamicHint(expression)) {
		return;
	}
	if (expression.GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
		for (auto &child : expression.Cast<BoundConjunctionExpression>().GetChildren()) {
			ValidateCapturedScanFilter(*child);
		}
		return;
	}
	if (ExpressionFilter::ContainsInternalFunction(expression, DynamicFilterScalarFun::NAME)) {
		throw NotImplementedException("Memo cannot snapshot live scan filter state");
	}
}

// Pruning-only hints belong to the producer execution, not to an independent scan snapshot.
static unique_ptr<Expression> RemoveCapturedDynamicHints(unique_ptr<Expression> expression) {
	if (IsCapturedDynamicHint(*expression)) {
		return nullptr;
	}
	if (expression->GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
		auto &children = expression->Cast<BoundConjunctionExpression>().GetChildrenMutable();
		idx_t retained = 0;
		for (auto &child : children) {
			auto predicate = RemoveCapturedDynamicHints(std::move(child));
			if (predicate) {
				children[retained++] = std::move(predicate);
			}
		}
		children.resize(retained);
		if (children.empty()) {
			return nullptr;
		}
		if (children.size() == 1) {
			return std::move(children[0]);
		}
	}
	return expression;
}

static TableFilterSet TakeCapturedScanFilters(TableFilterSet source) {
	TableFilterSet result;
	auto take_filter = [](TableFilter &filter) -> unique_ptr<TableFilter> {
		auto &source_filter = ExpressionFilter::GetExpressionFilter(filter, "Memo scan snapshot");
		auto expression = RemoveCapturedDynamicHints(std::move(source_filter.expr));
		if (!expression) {
			return nullptr;
		}
		return make_uniq<ExpressionFilter>(std::move(expression), std::move(source_filter.column_indexes));
	};
	for (auto &entry : source.ColumnFilters()) {
		auto filter = take_filter(entry.Filter());
		if (filter) {
			result.PushFilter(entry.GetIndex(), std::move(filter));
		}
	}
	for (auto &entry : source.GetMultiColumnFilters()) {
		auto filter = take_filter(*entry);
		if (filter) {
			result.PushMultiColumnFilter(std::move(filter));
		}
	}
	return result;
}

void NativeOperatorSnapshot::ValidateSupportedOperator(const LogicalOperator &node) {
	switch (node.type) {
	case LogicalOperatorType::LOGICAL_SECURE_VIEW: {
		auto &view = node.Cast<LogicalSecureView>();
		if (node.children.size() != 1 || !node.children[0] || !node.expressions.empty() ||
		    view.output_bindings.size() != view.output_expressions.size()) {
			throw NotImplementedException("Memo requires a complete secure view boundary");
		}
		for (auto &expr : view.output_expressions) {
			if (!expr) {
				throw NotImplementedException("Missing secure view output expression");
			}
		}
		return;
	}
	case LogicalOperatorType::LOGICAL_PIVOT: {
		auto &pivot = node.Cast<LogicalPivot>();
		auto &info = pivot.bound_pivot;
		auto groups = info.group_count;
		auto count = info.aggregates.size();
		if (node.children.size() != 1 || !node.children[0] || !node.expressions.empty() ||
		    !pivot.pivot_index.IsValid() || !count || groups > info.types.size() ||
		    info.pivot_values.size() != info.types.size() - groups || info.pivot_values.size() % count) {
			throw NotImplementedException("Invalid Memo PIVOT layout");
		}
		auto &input = node.children[0]->types;
		if (!input.empty()) {
			if (input.size() != groups + count + 1 || input.back().id() != LogicalTypeId::LIST ||
			    ListType::GetChildType(input.back()).id() != LogicalTypeId::VARCHAR) {
				throw NotImplementedException("Memo PIVOT requires a final list of labels");
			}
			for (idx_t i = 0; i < groups; i++) {
				if (!info.types[i].EqualsIncludingCollation(input[i])) {
					throw NotImplementedException("Invalid Memo PIVOT group");
				}
			}
		}
		for (idx_t i = 0; i < count; i++) {
			auto &agg = info.aggregates[i];
			if (!agg || agg->GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE ||
			    (!input.empty() &&
			     (input[groups + i].id() != LogicalTypeId::LIST ||
			      !ListType::GetChildType(input[groups + i]).EqualsIncludingCollation(agg->GetReturnType())))) {
				throw NotImplementedException("Invalid Memo PIVOT aggregate list");
			}
		}
		for (idx_t i = 0; i < info.pivot_values.size(); i++) {
			if (info.pivot_values[i] != info.pivot_values[i - i % count] ||
			    !info.types[groups + i].EqualsIncludingCollation(info.aggregates[i % count]->GetReturnType())) {
				throw NotImplementedException("Invalid Memo PIVOT output layout");
			}
		}
		return;
	}
	case LogicalOperatorType::LOGICAL_CHUNK_GET: {
		auto &scan = node.Cast<LogicalColumnDataGet>();
		if (!node.children.empty() || !node.expressions.empty() || !scan.table_index.IsValid() ||
		    !scan.collection.is_owned() || scan.chunk_types.empty() ||
		    scan.collection->Types().size() != scan.chunk_types.size() || scan.column_ids.size() != scan.types.size()) {
			throw NotImplementedException("Memo column data scan needs an owned collection and a complete layout");
		}
		for (idx_t i = 0; i < scan.chunk_types.size(); i++) {
			if (!scan.chunk_types[i].EqualsIncludingCollation(scan.collection->Types()[i])) {
				throw NotImplementedException("Memo column data scan has incompatible storage types");
			}
		}
		for (idx_t i = 0; i < scan.column_ids.size(); i++) {
			auto id = scan.column_ids[i];
			if (id >= scan.chunk_types.size() || !scan.types[i].EqualsIncludingCollation(scan.chunk_types[id])) {
				throw NotImplementedException("Memo column data scan has an invalid projection");
			}
		}
		return;
	}
	case LogicalOperatorType::LOGICAL_UNION:
	case LogicalOperatorType::LOGICAL_EXCEPT:
	case LogicalOperatorType::LOGICAL_INTERSECT:
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
	case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
	case LogicalOperatorType::LOGICAL_EXPRESSION_GET:
	case LogicalOperatorType::LOGICAL_UNNEST:
	case LogicalOperatorType::LOGICAL_WINDOW:
	case LogicalOperatorType::LOGICAL_PROJECTION:
	case LogicalOperatorType::LOGICAL_FILTER:
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
	case LogicalOperatorType::LOGICAL_POSITIONAL_JOIN:
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
	case LogicalOperatorType::LOGICAL_ORDER_BY:
	case LogicalOperatorType::LOGICAL_LIMIT:
		return;
	case LogicalOperatorType::LOGICAL_RECURSIVE_CTE: {
		auto &cte = node.Cast<LogicalRecursiveCTE>();
		if (node.children.size() != 2 || !cte.table_index.IsValid() || !cte.column_count ||
		    cte.internal_types.size() != cte.column_count || cte.correlated_columns.size() >= cte.column_count ||
		    (cte.key_targets.empty() ? !cte.payload_aggregates.empty()
		                             : cte.key_targets.size() + cte.payload_aggregates.size() != cte.column_count)) {
			throw NotImplementedException("Memo requires a complete recursive CTE layout");
		}
		unordered_set<ProjectionIndex> keys;
		for (auto &key : cte.key_targets) {
			if (!key || key->GetExpressionType() != ExpressionType::BOUND_COLUMN_REF) {
				throw NotImplementedException("Memo recursive CTE requires bound keys");
			}
			auto &ref = key->Cast<BoundColumnRefExpression>();
			auto index = ref.Binding().column_index;
			if (ref.Depth() || ref.Binding().table_index != cte.table_index || !index.IsValid() ||
			    index.GetIndex() >= cte.column_count || !keys.insert(index).second ||
			    !ref.GetReturnType().EqualsIncludingCollation(cte.internal_types[index.GetIndex()])) {
				throw NotImplementedException("Invalid recursive CTE key binding");
			}
		}
		// Decorrelation appends the outer tuple to every row and to keyed state identity.
		const auto offset = cte.column_count - cte.correlated_columns.size();
		for (idx_t i = 0; i < cte.correlated_columns.size(); i++) {
			if (!cte.internal_types[offset + i].EqualsIncludingCollation(cte.correlated_columns[i].type) ||
			    (!keys.empty() && !keys.count(ProjectionIndex(offset + i)))) {
				throw NotImplementedException("Invalid recursive CTE correlation layout");
			}
		}
		for (auto &payload : cte.payload_aggregates) {
			if (!payload || payload->GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE) {
				throw NotImplementedException("Memo recursive CTE requires bound payload aggregates");
			}
			ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
			    *payload, [&](const BoundColumnRefExpression &ref) {
				    auto index = ref.Binding().column_index;
				    if (ref.Depth() || ref.Binding().table_index != cte.table_index || !index.IsValid() ||
				        index.GetIndex() >= cte.column_count ||
				        !ref.GetReturnType().EqualsIncludingCollation(cte.internal_types[index.GetIndex()])) {
					    throw NotImplementedException("Invalid recursive CTE payload binding");
				    }
			    });
		}
		return;
	}
	case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
		if (node.children.size() != 2) {
			throw NotImplementedException("Memo CTE requires a producer and query child");
		}
		return;
	case LogicalOperatorType::LOGICAL_DELIM_GET:
		if (!node.children.empty() || node.Cast<LogicalDelimGet>().chunk_types.empty()) {
			throw NotImplementedException("Memo Delim scan requires a nonempty leaf layout");
		}
		return;
	case LogicalOperatorType::LOGICAL_CTE_REF: {
		auto &ref = node.Cast<LogicalCTERef>();
		if (!node.children.empty() || ref.chunk_types.empty() || ref.correlated_columns > ref.chunk_types.size()) {
			throw NotImplementedException("Memo CTE requires a consumer with a valid layout");
		}
		return;
	}
	case LogicalOperatorType::LOGICAL_TOP_KEY_FILTER: {
		auto &filter = node.Cast<LogicalTopKeyFilter>();
		if (filter.orders.empty() || !filter.limit) {
			throw NotImplementedException("Memo cannot snapshot malformed TopKey filter");
		}
		return;
	}
	case LogicalOperatorType::LOGICAL_SAMPLE:
		if (!node.Cast<LogicalSample>().sample_options) {
			throw NotImplementedException("Memo cannot snapshot SAMPLE without options");
		}
		return;
	case LogicalOperatorType::LOGICAL_TOP_N:
		return;
	case LogicalOperatorType::LOGICAL_GET: {
		auto &get = node.Cast<LogicalGet>();
		if (!get.children.empty()) {
			if (get.children.size() != 1 || !get.function.in_out_function ||
			    get.input_table_types.size() > get.children[0]->types.size() ||
			    get.projected_input.size() > get.children[0]->types.size() ||
			    (!get.projected_input.empty() && get.function.in_out_function_final)) {
				throw NotImplementedException("Memo cannot snapshot this table-in-out input layout");
			}
			auto input_count = get.children[0]->types.size() - get.projected_input.size();
			for (auto column : get.projected_input) {
				if (column < input_count || column >= get.children[0]->types.size()) {
					throw NotImplementedException("Memo cannot snapshot an invalid table-in-out projected input");
				}
			}
		} else {
			if (!get.projected_input.empty()) {
				throw NotImplementedException("Memo table-in-out projected input requires a child");
			}
			if (!get.input_table_types.empty()) {
				if (!get.function.in_out_function || get.input_table_types.size() != get.parameters.size()) {
					throw NotImplementedException("Memo table-in-out source input does not match its parameters");
				}
				for (idx_t i = 0; i < get.input_table_types.size(); i++) {
					if (!get.input_table_types[i].EqualsIncludingCollation(get.parameters[i].type())) {
						throw NotImplementedException(
						    "Memo table-in-out source input type does not match its parameter");
					}
				}
			}
		}
		if (get.bind_info || get.dynamic_filters) {
			throw NotImplementedException("Memo cannot snapshot opaque or live scan state");
		}
		get.table_filters.VisitFilters([](const TableFilter &filter, array_ptr<const ProjectionIndex>) {
			auto &expression = ExpressionFilter::GetExpressionFilter(filter, "Memo scan snapshot");
			ValidateCapturedScanFilter(*expression.expr);
		});
		return;
	}
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
		if (!node.Cast<LogicalAnyJoin>().condition) {
			throw NotImplementedException("Memo ANY join requires a bound condition");
		}
		return;
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		if (node.Cast<LogicalComparisonJoin>().filter_pushdown) {
			throw NotImplementedException("Memo cannot capture join filter construction state");
		}
		return;
	default:
		throw NotImplementedException("Memo has no native snapshot trait for %s", node.GetName());
	}
}

static unique_ptr<LogicalColumnDataGet> CopyColumnDataScan(const LogicalColumnDataGet &source,
                                                           shared_ptr<ColumnDataCollection> collection) {
	auto scan = make_uniq<LogicalColumnDataGet>(source.table_index, source.chunk_types,
	                                            optionally_owned_ptr<ColumnDataCollection>(std::move(collection)));
	scan->SetColumnIds(source.GetColumnIds());
	scan->estimated_cardinality = source.estimated_cardinality;
	scan->has_estimated_cardinality = source.has_estimated_cardinality;
	return scan;
}

CapturedNativeOperator NativeOperatorSnapshot::CaptureOperator(unique_ptr<LogicalOperator> node) {
	ValidateSupportedOperator(*node);
	if (node->type == LogicalOperatorType::LOGICAL_CHUNK_GET &&
	    node->Cast<LogicalColumnDataGet>().collection.get_owned_unique()) {
		// Retain the original owner through an alias. All extracted scans share storage but have independent scan
		// states.
		shared_ptr<LogicalOperator> owner = std::move(node);
		auto &scan = owner->Cast<LogicalColumnDataGet>();
		node = CopyColumnDataScan(scan, shared_ptr<ColumnDataCollection>(owner, scan.collection.get()));
	}
	if (node->type == LogicalOperatorType::LOGICAL_GET) {
		auto &get = node->Cast<LogicalGet>();
		get.table_filters = TakeCapturedScanFilters(std::move(get.table_filters));
	}
	CapturedNativeOperator result;
	result.snapshot = make_uniq<NativeOperatorSnapshot>();
	result.snapshot->bindings = node->GetColumnBindings();
	for (auto &child : node->children) {
		result.snapshot->child_bindings.push_back(child->GetColumnBindings());
		result.snapshot->child_types.push_back(child->types);
	}
	if (node->type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER) {
		node->Cast<LogicalTopKeyFilter>().dynamic_filter.reset();
	} else if (node->type == LogicalOperatorType::LOGICAL_TOP_N) {
		node->Cast<LogicalTopN>().dynamic_filter.reset();
	}
	result.children = std::move(node->children);
	result.snapshot->node = std::move(node);
	result.snapshot->CopyOperatorWithoutChildren();
	return result;
}

unique_ptr<NativeOperatorSnapshot>
NativeOperatorSnapshot::CaptureColumnLifetimeOperator(unique_ptr<LogicalOperator> node, vector<ColumnBinding> bindings,
                                                      vector<vector<ColumnBinding>> child_bindings,
                                                      vector<vector<LogicalType>> child_types) {
	if (!node || !node->children.empty() || child_bindings.size() != child_types.size()) {
		throw InternalException("Invalid detached column lifetime candidate");
	}
	ValidateSupportedOperator(*node);
	for (idx_t i = 0; i < child_types.size(); i++) {
		if (child_types[i].size() != child_bindings[i].size()) {
			throw InternalException("Column lifetime candidate has incomplete child types");
		}
	}
	switch (node->type) {
	case LogicalOperatorType::LOGICAL_PROJECTION:
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		if (child_types.size() != 1) {
			throw InternalException("Column lifetime candidate requires a unary input");
		}
		// Rebinding inputs preserves the types of the scalar expressions.
		break;
	case LogicalOperatorType::LOGICAL_FILTER: {
		auto &filter = node->Cast<LogicalFilter>();
		if (child_types.size() != 1 || (filter.project_none && !filter.projection_map.empty())) {
			throw InternalException("Invalid column lifetime Filter layout");
		}
		node->types = filter.project_none ? vector<LogicalType>()
		                                  : LogicalOperator::MapTypes(child_types[0], filter.projection_map);
		break;
	}
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		if (child_types.size() != 2) {
			throw InternalException("Column lifetime candidate requires two join inputs");
		}
		if (node->type != LogicalOperatorType::LOGICAL_CROSS_PRODUCT) {
			node->types = node->Cast<LogicalJoin>().GetOutputTypes(child_types[0], child_types[1]);
		} else {
			node->types = child_types[0];
			node->types.insert(node->types.end(), child_types[1].begin(), child_types[1].end());
		}
		break;
	default:
		throw InternalException("Unsupported detached column lifetime candidate");
	}
	if (node->types.size() != bindings.size()) {
		throw InternalException("Column lifetime candidate output arity changed");
	}
	auto result = make_uniq<NativeOperatorSnapshot>();
	result->node = std::move(node);
	result->bindings = std::move(bindings);
	result->child_bindings = std::move(child_bindings);
	result->child_types = std::move(child_types);
	return result;
}

static BoundLimitNode CopyLimitNode(const BoundLimitNode &source) {
	switch (source.Type()) {
	case LimitNodeType::UNSET:
		return BoundLimitNode();
	case LimitNodeType::CONSTANT_VALUE:
		return BoundLimitNode::ConstantValue(source.GetConstantValue());
	case LimitNodeType::CONSTANT_PERCENTAGE:
		return BoundLimitNode::ConstantPercentage(source.GetConstantPercentage());
	case LimitNodeType::EXPRESSION_VALUE:
		return BoundLimitNode::ExpressionValue(source.GetValueExpression().Copy());
	case LimitNodeType::EXPRESSION_PERCENTAGE:
		return BoundLimitNode::ExpressionPercentage(source.GetPercentageExpression().Copy());
	default:
		throw InternalException("Unknown limit node type in Memo snapshot");
	}
}

unique_ptr<LogicalOperator> NativeOperatorSnapshot::CopyOperatorWithoutChildren(ScanBinding scan_binding) const {
	vector<unique_ptr<Expression>> groups;
	if (node->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		groups = CopyExpressions(node->Cast<LogicalAggregate>().groups);
	}
	return CopyOperatorWithExpressions(CopyExpressions(node->expressions), std::move(groups), scan_binding);
}

unique_ptr<LogicalOperator> NativeOperatorSnapshot::CopyOperatorWithExpressions(
    vector<unique_ptr<Expression>> expressions, vector<unique_ptr<Expression>> groups, ScanBinding scan_binding) const {
	const auto group_count = node->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY
	                             ? node->Cast<LogicalAggregate>().groups.size()
	                             : 0;
	if (expressions.size() != node->expressions.size() || groups.size() != group_count) {
		throw InternalException("Rewritten Memo expression list changed arity");
	}
	unique_ptr<LogicalOperator> result;
	switch (node->type) {
	case LogicalOperatorType::LOGICAL_UNION:
	case LogicalOperatorType::LOGICAL_EXCEPT:
	case LogicalOperatorType::LOGICAL_INTERSECT: {
		auto &source = node->Cast<LogicalSetOperation>();
		auto setop = make_uniq<LogicalSetOperation>(source.table_index, source.column_count,
		                                            vector<unique_ptr<LogicalOperator>> {}, source.type,
		                                            source.setop_all, source.allow_out_of_order);
		setop->comparison_types = source.comparison_types;
		setop->correlated_column_count = source.correlated_column_count;
		result = std::move(setop);
		break;
	}
	case LogicalOperatorType::LOGICAL_RECURSIVE_CTE: {
		auto &source = node->Cast<LogicalRecursiveCTE>();
		auto cte =
		    make_uniq<LogicalRecursiveCTE>(source.ctename, source.table_index, source.column_count, source.union_all,
		                                   CopyExpressions(source.key_targets), nullptr, nullptr);
		cte->children.clear();
		cte->ref_recurring = source.ref_recurring;
		cte->correlated_columns = source.correlated_columns;
		cte->internal_types = source.internal_types;
		cte->payload_aggregates = CopyExpressions(source.payload_aggregates);
		result = std::move(cte);
		break;
	}
	case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE: {
		auto &source = node->Cast<LogicalMaterializedCTE>();
		auto cte = make_uniq<LogicalMaterializedCTE>(source.ctename, source.table_index, source.column_count, nullptr,
		                                             nullptr, source.materialize);
		cte->children.clear();
		cte->correlated_columns = source.correlated_columns;
		if (source.filter_dependency) {
			cte->filter_dependency = make_uniq<CTEFilterDependency>(source.filter_dependency->row_scan,
			                                                        source.filter_dependency->domain_scan);
		}
		result = std::move(cte);
		break;
	}
	case LogicalOperatorType::LOGICAL_CTE_REF: {
		auto &source = node->Cast<LogicalCTERef>();
		auto ref = make_uniq<LogicalCTERef>(source.table_index, source.cte_index, source.chunk_types,
		                                    source.bound_columns, source.is_recurring);
		ref->correlated_columns = source.correlated_columns;
		result = std::move(ref);
		break;
	}
	case LogicalOperatorType::LOGICAL_DELIM_GET: {
		auto &source = node->Cast<LogicalDelimGet>();
		result = make_uniq<LogicalDelimGet>(source.table_index, source.chunk_types);
		break;
	}
	case LogicalOperatorType::LOGICAL_SECURE_VIEW: {
		auto &source = node->Cast<LogicalSecureView>();
		auto view = make_uniq<LogicalSecureView>(source.view_name, nullptr);
		view->children.clear();
		view->pushed_filters = source.pushed_filters;
		view->propagate_statistics = source.propagate_statistics;
		view->has_source = source.has_source;
		view->source_name = source.source_name;
		view->source_types = source.source_types;
		view->has_at_clause = source.has_at_clause;
		view->at_unit = source.at_unit;
		view->at_value = source.at_value;
		view->output_bindings = source.output_bindings;
		view->output_expressions = CopyExpressions(source.output_expressions);
		for (auto &filter : source.source_filters) {
			view->source_filters.push_back(filter ? filter->Copy() : nullptr);
		}
		result = std::move(view);
		break;
	}
	case LogicalOperatorType::LOGICAL_PIVOT: {
		auto &pivot = node->Cast<LogicalPivot>();
		auto &info = pivot.bound_pivot;
		BoundPivotInfo copy {info.group_count, info.types, info.pivot_values, CopyExpressions(info.aggregates)};
		result = make_uniq<LogicalPivot>(pivot.pivot_index, std::move(copy));
		break;
	}
	case LogicalOperatorType::LOGICAL_CHUNK_GET: {
		auto &scan = node->Cast<LogicalColumnDataGet>();
		return CopyColumnDataScan(scan, scan.collection.get_owned_shared());
	}
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		result = make_uniq<LogicalDummyScan>(node->Cast<LogicalDummyScan>().table_index);
		break;
	case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
		result = make_uniq<LogicalEmptyResult>(node->Cast<LogicalEmptyResult>().return_types,
		                                       node->Cast<LogicalEmptyResult>().bindings);
		break;
	case LogicalOperatorType::LOGICAL_EXPRESSION_GET: {
		auto &source = node->Cast<LogicalExpressionGet>();
		vector<vector<unique_ptr<Expression>>> rows;
		rows.reserve(source.expressions.size());
		for (auto &row : source.expressions) {
			rows.push_back(CopyExpressions(row));
		}
		result = make_uniq<LogicalExpressionGet>(source.table_index, source.expr_types, std::move(rows));
		break;
	}
	case LogicalOperatorType::LOGICAL_UNNEST:
		result = make_uniq<LogicalUnnest>(node->Cast<LogicalUnnest>().unnest_index);
		break;
	case LogicalOperatorType::LOGICAL_SAMPLE: {
		auto sample = make_uniq<LogicalSample>(node->Cast<LogicalSample>().sample_options->Copy(), nullptr);
		sample->children.clear();
		result = std::move(sample);
		break;
	}
	case LogicalOperatorType::LOGICAL_WINDOW: {
		auto &source = node->Cast<LogicalWindow>();
		result = make_uniq<LogicalWindow>(source.window_index, source.partition_limit);
		break;
	}
	case LogicalOperatorType::LOGICAL_PROJECTION:
		result = make_uniq<LogicalProjection>(node->Cast<LogicalProjection>().table_index,
		                                      vector<unique_ptr<Expression>> {});
		break;
	case LogicalOperatorType::LOGICAL_FILTER:
		result = make_uniq<LogicalFilter>();
		result->Cast<LogicalFilter>().projection_map = node->Cast<LogicalFilter>().projection_map;
		result->Cast<LogicalFilter>().project_none = node->Cast<LogicalFilter>().project_none;
		break;
	case LogicalOperatorType::LOGICAL_POSITIONAL_JOIN:
		result = make_uniq<LogicalPositionalJoin>();
		break;
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		result = make_uniq<LogicalCrossProduct>(nullptr, nullptr);
		result->children.clear();
		break;
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
		auto &source = node->Cast<LogicalAggregate>();
		auto aggregate =
		    make_uniq<LogicalAggregate>(source.group_index, source.aggregate_index, vector<unique_ptr<Expression>> {});
		aggregate->groupings_index = source.groupings_index;
		aggregate->groups = std::move(groups);
		aggregate->grouping_sets = source.grouping_sets;
		aggregate->grouping_functions = source.grouping_functions;
		for (auto &stats : source.group_stats) {
			aggregate->group_stats.push_back(stats ? make_uniq<BaseStatistics>(stats->Copy()) : nullptr);
		}
		aggregate->distinct_validity = source.distinct_validity;
		aggregate->preserve_input_order = source.preserve_input_order;
		result = std::move(aggregate);
		break;
	}
	case LogicalOperatorType::LOGICAL_ORDER_BY: {
		auto &source = node->Cast<LogicalOrder>();
		vector<BoundOrderByNode> orders;
		for (auto &order : source.orders) {
			orders.push_back(order.Copy());
		}
		auto order = make_uniq<LogicalOrder>(std::move(orders));
		order->projection_map = source.projection_map;
		result = std::move(order);
		break;
	}
	case LogicalOperatorType::LOGICAL_TOP_KEY_FILTER: {
		auto &source = node->Cast<LogicalTopKeyFilter>();
		vector<BoundOrderByNode> orders;
		for (auto &order : source.orders) {
			orders.push_back(order.Copy());
		}
		result = make_uniq<LogicalTopKeyFilter>(std::move(orders), source.limit);
		break;
	}
	case LogicalOperatorType::LOGICAL_TOP_N: {
		auto &source = node->Cast<LogicalTopN>();
		vector<BoundOrderByNode> orders;
		for (auto &order : source.orders) {
			orders.push_back(order.Copy());
		}
		auto topn = make_uniq<LogicalTopN>(std::move(orders), source.limit, source.offset);
		topn->unpruned_offset = source.unpruned_offset;
		topn->warn_unordered_offset = source.warn_unordered_offset;
		result = std::move(topn);
		break;
	}
	case LogicalOperatorType::LOGICAL_LIMIT: {
		auto &source = node->Cast<LogicalLimit>();
		auto limit = make_uniq<LogicalLimit>(CopyLimitNode(source.limit_val), CopyLimitNode(source.offset_val));
		limit->unpruned_offset = source.unpruned_offset;
		result = std::move(limit);
		break;
	}
	case LogicalOperatorType::LOGICAL_ANY_JOIN: {
		auto &source = node->Cast<LogicalAnyJoin>();
		auto join = make_uniq<LogicalAnyJoin>(source.join_type);
		join->condition = source.condition->Copy();
		join->mark_index = source.mark_index;
		join->left_projection_map = source.left_projection_map;
		join->right_projection_map = source.right_projection_map;
		result = std::move(join);
		break;
	}
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
		auto &source = node->Cast<LogicalComparisonJoin>();
		auto join = make_uniq<LogicalComparisonJoin>(source.join_type, source.type);
		join->mark_index = source.mark_index;
		join->left_projection_map = source.left_projection_map;
		join->right_projection_map = source.right_projection_map;
		join->mark_types = source.mark_types;
		join->duplicate_eliminated_columns = CopyExpressions(source.duplicate_eliminated_columns);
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
		if (scan_binding == ScanBinding::COPY_ON_WRITE) {
			data = source.bind_data;
		} else if (source.bind_data) {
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
			get->extra_info.file_filter_expressions = CopyExpressions(*source.extra_info.file_filter_expressions);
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
	result->expressions = std::move(expressions);
	result->types = node->types;
	result->estimated_cardinality = node->estimated_cardinality;
	result->has_estimated_cardinality = node->has_estimated_cardinality;
	return result;
}

const LogicalOperator &NativeOperatorSnapshot::GetOperator() const {
	return *node;
}

const vector<ColumnBinding> &NativeOperatorSnapshot::GetOutputBindings() const {
	return bindings;
}

const vector<vector<ColumnBinding>> &NativeOperatorSnapshot::GetChildOutputBindings() const {
	return child_bindings;
}

const vector<vector<LogicalType>> &NativeOperatorSnapshot::GetChildOutputTypes() const {
	return child_types;
}

bool NativeScalarProperties::IsBatchProjection(const Expression &expression) {
	return expression.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF ||
	       (expression.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT &&
	        TypeIsConstantSize(expression.GetReturnType().InternalType()));
}

void NativeScalarWalk::Run(const LogicalOperator &op, const std::function<void()> &checkpoint,
                           optional_ptr<vector<ColumnBinding>> used_columns) {
	const bool projection = op.type == LogicalOperatorType::LOGICAL_PROJECTION;
	if (!roots_ready) {
		if (projection || op.type == LogicalOperatorType::LOGICAL_FILTER) {
			while (next_root < op.expressions.size()) {
				checkpoint();
				auto &root = *op.expressions[next_root++];
				result.can_push_order = result.can_push_order && !root.IsVolatile() && !root.CanThrow();
				if (projection && root.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
					result.projection_references_only = false;
				}
				pending.push_back({root, 0, projection, 0});
			}
		} else {
			if (pending.empty() && (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
			                        op.type == LogicalOperatorType::LOGICAL_ASOF_JOIN ||
			                        op.type == LogicalOperatorType::LOGICAL_DELIM_JOIN)) {
				auto &join = op.Cast<LogicalComparisonJoin>();
				for (auto &column : join.duplicate_eliminated_columns) {
					pending.push_back({*column, 0, false, 0});
				}
				for (auto &condition : join.conditions) {
					if (condition.IsComparison()) {
						pending.push_back({condition.GetLHS(), 0, false, 0, KeySide::LEFT});
						pending.push_back({condition.GetRHS(), 0, false, 0, KeySide::RIGHT});
					} else {
						pending.push_back({condition.GetJoinExpression(), 0, false, 0});
					}
				}
				for (auto &expression : op.expressions) {
					pending.push_back({*expression, 0, false, 0});
				}
			} else if (pending.empty()) {
				LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *root) {
					pending.push_back({**root, 0, false, 0});
				});
			}
			while (next_root < pending.size()) {
				checkpoint();
				auto &root = pending[next_root++].expression.get();
				result.can_push_order = result.can_push_order && !root.IsVolatile() && !root.CanThrow();
			}
		}
		roots_ready = true;
	}
	while (!pending.empty()) {
		checkpoint();
		auto entry = pending.back();
		pending.pop_back();
		if (entry.depth >= 1000 || ++result.node_count > 100000) {
			throw InvalidInputException("Native physical candidate expression limit exceeded");
		}
		result.left_key_nodes += entry.side == KeySide::LEFT;
		result.right_key_nodes += entry.side == KeySide::RIGHT;
		const auto &expression = entry.expression.get();
		result.fixed_literals_only = result.fixed_literals_only &&
		                             expression.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT &&
		                             TypeIsConstantSize(expression.GetReturnType().InternalType());
		if (!entry.depth && entry.side != KeySide::NONE && NativeScalarProperties::IsBatchProjection(expression)) {
			result.left_batch_keys += entry.side == KeySide::LEFT;
			result.right_batch_keys += entry.side == KeySide::RIGHT;
		}
		if (entry.full_batch && NativeScalarProperties::IsBatchProjection(expression)) {
			result.batch_projection_nodes++;
		}
		// FillSwitch writes a separate result vector and references the branches' string heaps.
		if (projection && (expression.GetExpressionClass() == ExpressionClass::BOUND_CASE ||
		                   expression.GetExpressionType() == ExpressionType::OPERATOR_COALESCE)) {
			const auto type = expression.GetReturnType().InternalType();
			if (TypeIsConstantSize(type) || type == PhysicalType::VARCHAR) {
				result.fixed_projection_width += GetTypeIdSize(type);
			}
		}
		idx_t case_conversions = 0;
		switch (expression.GetExpressionClass()) {
		case ExpressionClass::BOUND_FUNCTION: {
			const auto &function = expression.Cast<BoundFunctionExpression>().Function();
			result.has_expression_barrier |= ExpressionBarrier::IsBarrier(expression);
			result.requires_ordered_execution |= function.RequiresOrderedExecution();
			if (projection) {
				const auto &properties = function.GetProperties();
				if (!properties.GetGenericProperties().empty() &&
				    properties.GetBooleanProperty(FIXED_RESULT_VECTOR_PROPERTY)) {
					const auto type = expression.GetReturnType().InternalType();
					D_ASSERT(TypeIsConstantSize(type));
					result.fixed_projection_width += GetTypeIdSize(type);
					if (!entry.depth && properties.GetBooleanProperty(INTEGER_FINALIZE_PROPERTY)) {
						result.has_integer_finalize_output = true;
					}
				}
			}
			if (projection || op.type == LogicalOperatorType::LOGICAL_FILTER ||
			    op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				const auto source = GetStringScanSource(expression, entry.case_conversions);
				case_conversions = source.case_conversions;
				if (source.column) {
					result.string_scan_inputs.insert(
					    result.string_scan_inputs.end(), source.ScanCount(),
					    NativeScalarProperties::StringScanInput {source.column->Binding(), case_conversions != 0});
				}
			}
			break;
		}
		case ExpressionClass::BOUND_COLUMN_REF: {
			const auto &column = expression.Cast<BoundColumnRefExpression>();
			if (column.Depth()) {
				result.supported_bindings = false;
			} else if (used_columns) {
				used_columns->push_back(column.Binding());
			}
			break;
		}
		case ExpressionClass::BOUND_REF:
		case ExpressionClass::BOUND_SUBQUERY:
			result.supported_bindings = false;
			break;
		default:
			break;
		}
		idx_t child_index = 0;
		ExpressionIterator::EnumerateChildren(expression, [&](const Expression &child) {
			const bool full_batch = entry.full_batch && PassesProjectionBatch(expression, child_index);
			pending.push_back({child, entry.depth + 1, full_batch, case_conversions, entry.side});
			child_index++;
		});
	}
}

NativeScalarProperties NativeScalarProperties::Derive(const LogicalOperator &op,
                                                      const std::function<void()> &checkpoint,
                                                      optional_ptr<vector<ColumnBinding>> used_columns) {
	NativeScalarWalk walk;
	walk.Run(op, checkpoint, used_columns);
	return std::move(walk.result);
}

struct NativeOperatorSnapshot::ScalarProgress {
	NativeScalarWalk walk;
	vector<ColumnBinding> columns;
};

const NativeScalarProperties &
NativeOperatorSnapshot::GetScalarProperties(const std::function<void()> &checkpoint) const {
	if (!scalar_properties) {
		ScalarProgress scratch;
		auto saved = std::move(scalar_progress);
		auto &progress = saved ? *saved : scratch;
		try {
			progress.walk.Run(GetOperator(), checkpoint, progress.columns);
		} catch (const NativeCandidateBudgetExhausted &) {
			scalar_progress = saved ? std::move(saved) : make_uniq<ScalarProgress>(std::move(scratch));
			throw;
		}
		used_columns = std::move(progress.columns);
		scalar_properties = std::move(progress.walk.result);
	}
	return *scalar_properties;
}

struct NativeOperatorSnapshot::StatisticsProgress {
	struct ChildColumns {
		vector<NativeChildStatisticsColumns::Input> slots;
		bool referenced = false;
	};
	column_binding_map_t<ChildColumns> columns;

	shared_ptr<NativeChildStatisticsColumns> result;
	idx_t child = 0;
	idx_t input = 0;
	idx_t used = 0;
	idx_t output = 0;
	idx_t positional_child = 0;
	bool started = false;

	void Run(const NativeOperatorSnapshot &snapshot, const std::function<void()> &checkpoint) {
		auto &child_bindings = snapshot.child_bindings;
		auto &child_types = snapshot.child_types;
		auto &bindings = snapshot.bindings;
		auto &node = snapshot.node;
		if (!result) {
			result = make_shared_ptr<NativeChildStatisticsColumns>();
			result->local.resize(child_bindings.size());
			result->forwarded.resize(bindings.size());
		}
		if (node->type == LogicalOperatorType::LOGICAL_SECURE_VIEW &&
		    !node->Cast<LogicalSecureView>().propagate_statistics) {
			return;
		}
		const bool propagates_functions = node->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY ||
		                                  node->type == LogicalOperatorType::LOGICAL_WINDOW;
		for (; child < child_bindings.size(); child++) {
			for (; input < child_bindings[child].size(); input++) {
				checkpoint();
				auto slot = input;
				auto &slots = columns[child_bindings[child][slot]].slots;
				auto &type = child_types[child][slot];
				if (propagates_functions && !slots.empty() &&
				    !slots.front().second.type.EqualsIncludingCollation(type)) {
					throw InvalidInputException("Local function statistics have conflicting input binding types");
				}
				slots.push_back({child, {slot, type}});
			}

			input = 0;
		}
		for (; used < snapshot.used_columns.size(); used++) {
			checkpoint();
			auto &binding = snapshot.used_columns[used];
			auto found = columns.find(binding);
			if (found != columns.end() && !found->second.referenced) {
				found->second.referenced = true;
				for (auto &dependency : found->second.slots) {
					result->local[dependency.first].push_back(dependency.second);
				}
			}
		}
		const bool positional = node->type == LogicalOperatorType::LOGICAL_UNION ||
		                        node->type == LogicalOperatorType::LOGICAL_EXCEPT ||
		                        node->type == LogicalOperatorType::LOGICAL_INTERSECT;

		for (; output < bindings.size(); output++) {
			auto &forwarded = result->forwarded[output];
			if (!started) {
				checkpoint();
				auto found = columns.find(bindings[output]);
				if (found != columns.end()) {
					forwarded = found->second.slots;
				}
				started = true;
			}
			if (positional) {
				for (; positional_child < child_types.size(); positional_child++) {
					checkpoint();
					forwarded.push_back({positional_child, {output, child_types[positional_child][output]}});
				}
			}
			positional_child = 0;
			started = false;
		}
	}
};

NativeOperatorSnapshot::NativeOperatorSnapshot() = default;
NativeOperatorSnapshot::~NativeOperatorSnapshot() = default;

shared_ptr<const NativeChildStatisticsColumns>
NativeOperatorSnapshot::GetChildStatisticsColumns(const std::function<void()> &checkpoint) const {
	if (!statistics_columns) {
		GetScalarProperties(checkpoint);
		StatisticsProgress scratch;
		auto saved = std::move(statistics_progress);
		auto &progress = saved ? *saved : scratch;
		try {
			progress.Run(*this, checkpoint);
		} catch (const NativeCandidateBudgetExhausted &) {
			statistics_progress = saved ? std::move(saved) : make_uniq<StatisticsProgress>(std::move(scratch));
			throw;
		}
		statistics_columns = std::move(progress.result);
	}
	return statistics_columns;
}

bool NativeOperatorSnapshot::IsLocalRewriteSafe(const std::function<bool()> &checkpoint) const {
	if (local_rewrite_safe) {
		return *local_rewrite_safe;
	}
	if (node->HasLocalSideEffects()) {
		local_rewrite_safe = false;
		return false;
	}
	// Filters and projections store every root in the ordinary expression list.
	if (node->type != LogicalOperatorType::LOGICAL_FILTER && node->type != LogicalOperatorType::LOGICAL_PROJECTION &&
	    !rewrite_roots) {
		vector<reference<const Expression>> roots;
		LogicalOperatorVisitor::EnumerateExpressions(
		    GetOperator(), [&](const unique_ptr<Expression> *expression) { roots.emplace_back(**expression); });
		if (!roots.empty()) {
			rewrite_roots = make_uniq<vector<reference<const Expression>>>(std::move(roots));
		}
	}
	const auto count = rewrite_roots ? rewrite_roots->size() : node->expressions.size();
	while (checked_roots < count) {
		if (!checkpoint()) {
			return false;
		}
		const auto &expression =
		    rewrite_roots ? (*rewrite_roots)[checked_roots].get() : *node->expressions[checked_roots];
		if (expression.IsVolatile() || expression.HasParameter()) {
			local_rewrite_safe = false;
			rewrite_roots.reset();
			return false;
		}
		checked_roots++;
	}
	rewrite_roots.reset();
	local_rewrite_safe = true;
	return true;
}

bool NativeOperatorSnapshot::RequiresSeparateEvaluation() const {
	return node->type == LogicalOperatorType::LOGICAL_SECURE_VIEW || node->type == LogicalOperatorType::LOGICAL_PIVOT ||
	       node->type == LogicalOperatorType::LOGICAL_CHUNK_GET || node->type == LogicalOperatorType::LOGICAL_GET ||
	       node->type == LogicalOperatorType::LOGICAL_SAMPLE ||
	       node->type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER || node->HasVolatileExpressions() ||
	       node->HasSideEffects();
}

static bool SameNativeScanTypes(const vector<LogicalType> &left, const vector<LogicalType> &right,
                                const std::function<void()> &checkpoint) {
	if (left.size() != right.size()) {
		return false;
	}
	for (idx_t i = 0; i < left.size(); i++) {
		checkpoint();
		if (!left[i].EqualsIncludingCollation(right[i])) {
			return false;
		}
	}
	return true;
}

bool NativeScanFiltersEqual(const TableFilterSet &left, const TableFilterSet &right,
                            const std::function<void()> &checkpoint) {
	const auto &left_multi = left.GetMultiColumnFilters();
	const auto &right_multi = right.GetMultiColumnFilters();
	if (left.ColumnFilterCount() != right.ColumnFilterCount() || left_multi.size() != right_multi.size()) {
		return false;
	}
	for (auto &entry : left.ColumnFilters()) {
		if (checkpoint) {
			checkpoint();
		}
		auto other = right.TryGetFilterByColumnIndex(entry.GetIndex());
		if (!other || !entry.Filter().Cast<ExpressionFilter>().Equals(other->Cast<ExpressionFilter>())) {
			return false;
		}
	}
	for (idx_t i = 0; i < left_multi.size(); i++) {
		if (checkpoint) {
			checkpoint();
		}
		if (!left_multi[i]->Cast<ExpressionFilter>().Equals(right_multi[i]->Cast<ExpressionFilter>())) {
			return false;
		}
	}
	return true;
}

bool NativeScansEqual(const LogicalGet &left, const LogicalGet &right, const std::function<void()> &checkpoint) {
	return NativeScanInvocationsEqual(left, right, checkpoint) &&
	       NativeScanFiltersEqual(left.table_filters, right.table_filters, checkpoint);
}

bool NativeScanInvocationsEqual(const LogicalGet &left, const LogicalGet &right,
                                const std::function<void()> &checkpoint) {
	checkpoint();
	if (!left.bind_data.shares_with(right.bind_data) || left.table_index != right.table_index ||
	    left.function != right.function || left.function.GetDefinition() != right.function.GetDefinition() ||
	    left.function.statistics_extended != right.function.statistics_extended ||
	    left.function.get_metrics != right.function.get_metrics ||
	    left.function.supports_pushdown_extract != right.function.supports_pushdown_extract ||
	    left.function.set_scan_order != right.function.set_scan_order ||
	    left.function.set_partitions_to_scan != right.function.set_partitions_to_scan ||
	    left.function.call_return_type != right.function.call_return_type ||
	    left.function.function_info != right.function.function_info ||
	    left.function.order_preservation_type != right.function.order_preservation_type ||
	    left.function.parallelism != right.function.parallelism || left.names != right.names || left.bind_info ||
	    right.bind_info || left.dynamic_filters || right.dynamic_filters ||
	    left.projection_ids != right.projection_ids || left.GetColumnIds() != right.GetColumnIds() ||
	    left.parameters.size() != right.parameters.size() ||
	    left.named_parameters.size() != right.named_parameters.size() ||
	    left.source_ordinality != right.source_ordinality || left.ordinality_idx != right.ordinality_idx ||
	    left.input_table_names != right.input_table_names || left.projected_input != right.projected_input ||
	    left.has_pushed_projection != right.has_pushed_projection ||
	    left.scan_partition_indices != right.scan_partition_indices ||
	    left.extra_info.file_filters != right.extra_info.file_filters ||
	    left.extra_info.total_files != right.extra_info.total_files ||
	    left.extra_info.filtered_files != right.extra_info.filtered_files ||
	    left.virtual_columns.size() != right.virtual_columns.size() ||
	    left.expressions.size() != right.expressions.size()) {
		return false;
	}
	if (!SameNativeScanTypes(left.function.GetArguments(), right.function.GetArguments(), checkpoint) ||
	    !SameNativeScanTypes(left.types, right.types, checkpoint) ||
	    !SameNativeScanTypes(left.returned_types, right.returned_types, checkpoint) ||
	    !SameNativeScanTypes(left.input_table_types, right.input_table_types, checkpoint)) {
		return false;
	}
	for (idx_t i = 0; i < left.parameters.size(); i++) {
		checkpoint();
		if (!left.parameters[i].type().EqualsIncludingCollation(right.parameters[i].type()) ||
		    !Value::NotDistinctFrom(left.parameters[i], right.parameters[i])) {
			return false;
		}
	}
	for (auto &parameter : left.named_parameters) {
		checkpoint();
		auto found = right.named_parameters.find(parameter.first);
		if (found == right.named_parameters.end() ||
		    !parameter.second.type().EqualsIncludingCollation(found->second.type()) ||
		    !Value::NotDistinctFrom(parameter.second, found->second)) {
			return false;
		}
	}

	for (auto &column : left.virtual_columns) {
		checkpoint();
		auto found = right.virtual_columns.find(column.first);
		if (found == right.virtual_columns.end() || column.second.name != found->second.name ||
		    !column.second.type.EqualsIncludingCollation(found->second.type)) {
			return false;
		}
	}
	for (idx_t i = 0; i < left.expressions.size(); i++) {
		checkpoint();
		if (!left.expressions[i]->Equals(*right.expressions[i])) {
			return false;
		}
	}
	const auto &a = left.extra_info.file_filter_expressions;
	const auto &b = right.extra_info.file_filter_expressions;
	if (bool(a) != bool(b) || (a && a->size() != b->size())) {
		return false;
	}
	if (a) {
		for (idx_t i = 0; i < a->size(); i++) {
			checkpoint();
			if (!(*a)[i]->Equals(*(*b)[i])) {
				return false;
			}
		}
	}
	const auto &a_sample = left.extra_info.sample_options;
	const auto &b_sample = right.extra_info.sample_options;
	if (bool(a_sample) != bool(b_sample) ||
	    (a_sample && (!a_sample->sample_size.type().EqualsIncludingCollation(b_sample->sample_size.type()) ||
	                  !Value::NotDistinctFrom(a_sample->sample_size, b_sample->sample_size) ||
	                  a_sample->is_percentage != b_sample->is_percentage || a_sample->method != b_sample->method ||
	                  a_sample->seed != b_sample->seed || a_sample->repeatable != b_sample->repeatable ||
	                  a_sample->sample_rate != b_sample->sample_rate))) {
		return false;
	}
	if (bool(left.at_clause) != bool(right.at_clause) ||
	    (left.at_clause &&
	     (left.at_clause->Unit() != right.at_clause->Unit() ||
	      !left.at_clause->GetValue().type().EqualsIncludingCollation(right.at_clause->GetValue().type()) ||
	      !Value::NotDistinctFrom(left.at_clause->GetValue(), right.at_clause->GetValue())))) {
		return false;
	}
	const auto &a_order = left.row_group_order_options;
	const auto &b_order = right.row_group_order_options;
	return bool(a_order) == bool(b_order) &&
	       (!a_order || (a_order->column_idx == b_order->column_idx && a_order->order_by == b_order->order_by &&
	                     a_order->order_type == b_order->order_type && a_order->null_order == b_order->null_order &&
	                     a_order->column_type == b_order->column_type && a_order->row_limit == b_order->row_limit &&
	                     a_order->row_group_offset == b_order->row_group_offset &&
	                     a_order->leading_null_group_offset == b_order->leading_null_group_offset));
}

} // namespace duckdb
