#include "duckdb/optimizer/topn_optimizer.hpp"
#include "duckdb/optimizer/native_dynamic_filter_plan.hpp"
#include "duckdb/main/client_context.hpp"
#include <algorithm>

#include "duckdb/common/limits.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/execution/operator/join/join_filter_pushdown.hpp"
#include "duckdb/optimizer/join_filter_pushdown_optimizer.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/sorting/topn_heap.hpp"

namespace duckdb {

TopN::TopN(ClientContext &context_p) : context(context_p) {
}

bool TopN::CanOptimize(LogicalOperator &op, optional_ptr<ClientContext> context) {
	if (op.type == LogicalOperatorType::LOGICAL_LIMIT) {
		auto &limit = op.Cast<LogicalLimit>();

		if (limit.limit_val.Type() != LimitNodeType::CONSTANT_VALUE) {
			// we need LIMIT to be present AND be a constant value for us to be able to use Top-N
			return false;
		}
		if (limit.offset_val.Type() == LimitNodeType::EXPRESSION_VALUE) {
			// we need offset to be either not set (i.e. limit without offset) OR have offset be
			return false;
		}

		auto child_op = op.children[0].get();
		if (context) {
			// estimate child cardinality if the context is available
			child_op->EstimateCardinality(*context);
		}

		if (child_op->has_estimated_cardinality) {
			// only check if we should switch to full sorting if we have estimated cardinality
			auto constant_limit = limit.limit_val.GetConstantValue();
			if (limit.offset_val.Type() == LimitNodeType::CONSTANT_VALUE) {
				constant_limit += limit.offset_val.GetConstantValue();
			}
			if (!TopNHeap::CanOptimize(constant_limit, child_op->estimated_cardinality)) {
				return false;
			}
		}

		while (child_op->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			D_ASSERT(!child_op->children.empty());
			child_op = child_op->children[0].get();
		}

		return child_op->type == LogicalOperatorType::LOGICAL_ORDER_BY;
	}
	return false;
}

namespace {
bool CollectDynamicFilterNodes(ClientContext &context, LogicalOperator &root,
                               vector<reference<LogicalOperator>> &nodes) {
	vector<pair<reference<LogicalOperator>, idx_t>> pending {{root, 0}};
	while (!pending.empty()) {
		context.InterruptCheck();
		auto entry = pending.back();
		pending.pop_back();
		if (entry.second >= 1000 || nodes.size() >= 100000) {
			return false;
		}
		auto &node = entry.first.get();
		nodes.push_back(node);
		for (idx_t i = node.children.size(); i > 0; i--) {
			if (!node.children[i - 1]) {
				return false;
			}
			pending.emplace_back(*node.children[i - 1], entry.second + 1);
		}
	}
	return true;
}
} // namespace

unique_ptr<NativeDynamicFilterPlan> NativeDynamicFilterPlan::ForHeap(ClientContext &context, LogicalTopN &top) {
	auto plan = TopN::DescribeDynamicFilters(context, top);
	// Apply a small heap's boundary while the scan already tests the key, before reading payload columns.
	if (!plan || top.orders.size() != 1 || !top.limit || top.limit > STANDARD_VECTOR_SIZE ||
	    top.offset > STANDARD_VECTOR_SIZE - top.limit || plan->targets.size() != 1 || !plan->key_type.IsNumeric()) {
		return plan;
	}
	reference<LogicalOperator> input = *top.children.front();
	if (input.get().type == LogicalOperatorType::LOGICAL_PROJECTION) {
		for (auto &expr : input.get().expressions) {
			if (expr->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				return plan;
			}
		}
		input = *input.get().children.front();
	}
	auto &target = plan->targets.front();
	if (input.get().type != LogicalOperatorType::LOGICAL_GET || target.storage_type != plan->key_type ||
	    target.input->GetExpressionClass() != ExpressionClass::BOUND_REF) {
		return plan;
	}
	auto &get = input.get().Cast<LogicalGet>();
	if (!get.function.late_materialization || get.extra_info.sample_options || get.types.size() < 2 ||
	    get.table_filters.HasMultiColumnFilters() || get.table_filters.ColumnFilterCount() != 1) {
		return plan;
	}
	auto filter = get.table_filters.TryGetFilterByColumnIndex(target.column_index);
	if (!filter || filter->filter_type != TableFilterType::EXPRESSION_FILTER) {
		return plan;
	}
	auto &expr = *filter->Cast<ExpressionFilter>().expr;
	ExpressionType comparison;
	if (BoundComparisonExpression::IsComparison(expr) &&
	    ExpressionFilter::TryGetColumnConstantComparison(expr.Cast<BoundFunctionExpression>(), comparison)) {
		plan->scan_predicate = expr.Copy();
	}
	return plan;
}

unique_ptr<NativeDynamicFilterPlan> NativeDynamicFilterPlan::Copy() const {
	auto result = make_uniq<NativeDynamicFilterPlan>();
	result->binding = binding;
	result->key_type = key_type;
	result->nulls_first = nulls_first;
	result->comparison_type = comparison_type;
	result->node_count = node_count;
	result->scan_predicate = scan_predicate ? scan_predicate->Copy() : nullptr;
	for (auto &target : targets) {
		Target copy;
		copy.node_index = target.node_index;
		copy.table_index = target.table_index;
		copy.column_index = target.column_index;
		copy.function_name = target.function_name;
		copy.column_ids = target.column_ids;
		copy.types = target.types;
		copy.returned_types = target.returned_types;
		copy.projection_ids = target.projection_ids;
		copy.storage_type = target.storage_type;
		copy.input = target.input->Copy();
		result->targets.push_back(std::move(copy));
	}
	return result;
}

unique_ptr<NativeDynamicFilterPlan> TopN::DescribeDynamicFilterIntoScans(ClientContext &context, LogicalOperator &child,
                                                                         ColumnBinding binding, const LogicalType &type,
                                                                         bool nulls_first,
                                                                         ExpressionType comparison_type) {
	return DescribeDynamicFilterIntoScansInternal(context, child, binding, type, nulls_first, comparison_type, nullptr);
}

unique_ptr<NativeDynamicFilterPlan>
TopN::DescribeDynamicFilterIntoScansInternal(ClientContext &context, LogicalOperator &child, ColumnBinding binding,
                                             const LogicalType &type, bool nulls_first, ExpressionType comparison_type,
                                             optional_ptr<LogicalTopN> topn) {
	if (!TypeIsNumeric(type.InternalType()) && type.id() != LogicalTypeId::VARCHAR) {
		return nullptr;
	}
	vector<reference<LogicalOperator>> nodes;
	if (!CollectDynamicFilterNodes(context, child, nodes)) {
		return nullptr;
	}
	reference_map_t<LogicalOperator, idx_t> positions;
	for (idx_t i = 0; i < nodes.size(); i++) {
		positions.emplace(nodes[i].get(), i);
	}
	vector<JoinFilterPushdownColumn> columns;
	JoinFilterPushdownColumn column;
	column.probe_column_index = binding;
	columns.push_back(std::move(column));
	vector<PushdownFilterTarget> pushdown_targets;
	if (topn) {
		JoinFilterPushdownOptimizer::GetTopNFilterTargets(context, *topn, columns, pushdown_targets);
	} else {
		JoinFilterPushdownOptimizer::GetPushdownFilterTargets(child, columns, pushdown_targets);
	}
	if (pushdown_targets.empty()) {
		return nullptr;
	}
	auto result = make_uniq<NativeDynamicFilterPlan>();
	result->binding = binding;
	result->key_type = type;
	result->nulls_first = nulls_first;
	result->comparison_type = comparison_type;
	result->node_count = nodes.size();
	for (auto &target : pushdown_targets) {
		context.InterruptCheck();
		if (target.columns.size() != 1) {
			return nullptr;
		}
		auto &pushed_column = target.columns[0];
		if (pushed_column.mode != JoinFilterPushdownMode::RECONSTRUCT_EXPRESSION ||
		    RuntimeFilterCastUtil::RuntimeFilterUsesTryCast(pushed_column) ||
		    RuntimeFilterCastUtil::GetRuntimeFilterInputType(pushed_column, type) != type) {
			return nullptr;
		}
		bool preserves_cast_errors = false;
		auto input =
		    RuntimeFilterCastUtil::CreateRuntimeFilterInputExpression(context, pushed_column, preserves_cast_errors);
		if (preserves_cast_errors || !input || input->GetReturnType() != type) {
			return nullptr;
		}
		auto position = positions.find(target.get);
		if (position == positions.end()) {
			return nullptr;
		}
		NativeDynamicFilterPlan::Target placement;
		placement.node_index = position->second;
		placement.table_index = target.get.table_index;
		placement.column_index = pushed_column.probe_column_index.column_index;
		placement.function_name = target.get.function.GetName();
		placement.column_ids = target.get.GetColumnIds();
		placement.types = target.get.types;
		placement.returned_types = target.get.returned_types;
		placement.projection_ids = target.get.projection_ids;
		placement.storage_type = pushed_column.storage_type;
		placement.input = std::move(input);
		result->targets.push_back(std::move(placement));
	}
	std::sort(result->targets.begin(), result->targets.end(),
	          [](const NativeDynamicFilterPlan::Target &left, const NativeDynamicFilterPlan::Target &right) {
		          if (left.node_index != right.node_index) {
			          return left.node_index < right.node_index;
		          }
		          return left.column_index < right.column_index;
	          });
	return result;
}

void TopN::ValidateDynamicFilterPlacement(ClientContext &context, LogicalOperator &child,
                                          const NativeDynamicFilterPlan &plan, optional_ptr<LogicalTopN> topn) {
	if (plan.targets.empty()) {
		throw InternalException("Frozen dynamic filter placement has no targets");
	}
	auto actual = topn ? DescribeDynamicFilters(context, *topn)
	                   : DescribeDynamicFilterIntoScans(context, child, plan.binding, plan.key_type, plan.nulls_first,
	                                                    plan.comparison_type);
	if (!actual || actual->binding != plan.binding || !actual->key_type.EqualsIncludingCollation(plan.key_type) ||
	    actual->nulls_first != plan.nulls_first || actual->comparison_type != plan.comparison_type ||
	    actual->node_count != plan.node_count || actual->targets.size() != plan.targets.size()) {
		throw InternalException("Frozen dynamic filter placement no longer matches its input");
	}
	for (idx_t i = 0; i < plan.targets.size(); i++) {
		auto &expected = plan.targets[i];
		auto &current = actual->targets[i];
		if (expected.node_index != current.node_index || expected.table_index != current.table_index ||
		    expected.column_index != current.column_index || expected.function_name != current.function_name ||
		    expected.column_ids != current.column_ids || expected.types != current.types ||
		    expected.returned_types != current.returned_types || expected.projection_ids != current.projection_ids ||
		    !expected.storage_type.EqualsIncludingCollation(current.storage_type) ||
		    !expected.input->Equals(*current.input)) {
			throw InternalException("Frozen dynamic filter placement signature changed");
		}
	}
}

unique_ptr<Expression> TopN::DynamicFilterPredicate(const NativeDynamicFilterPlan &plan, idx_t index,
                                                    const shared_ptr<DynamicFilterData> &data) {
	auto &target = plan.targets[index];
	auto input = target.input->Copy();
	auto pushed = CreateDynamicFilterExpression(data, plan.key_type, input->Copy());
	if (plan.nulls_first) {
		auto or_filter = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_OR);
		or_filter->GetChildrenMutable().push_back(
		    ExpressionFilter::CreateNullCheckExpression(std::move(input), ExpressionType::OPERATOR_IS_NULL));
		or_filter->GetChildrenMutable().push_back(std::move(pushed));
		pushed = std::move(or_filter);
	}
	if (plan.scan_predicate) {
		return pushed;
	}
	return CreateOptionalFilterExpression(std::move(pushed), target.storage_type);
}

shared_ptr<DynamicFilterData> TopN::BindDynamicFilterIntoScans(ClientContext &context, LogicalOperator &child,
                                                               const NativeDynamicFilterPlan &plan) {
	return BindDynamicFilterIntoScansInternal(context, child, plan, nullptr);
}

shared_ptr<DynamicFilterData> TopN::BindDynamicFilterIntoScansInternal(ClientContext &context, LogicalOperator &child,
                                                                       const NativeDynamicFilterPlan &plan,
                                                                       optional_ptr<LogicalTopN> topn) {
	ValidateDynamicFilterPlacement(context, child, plan, topn);
	vector<reference<LogicalOperator>> nodes;
	if (!CollectDynamicFilterNodes(context, child, nodes)) {
		throw InternalException("Frozen dynamic filter placement traversal limit exceeded");
	}
	Value minimum_value =
	    plan.key_type.InternalType() == PhysicalType::VARCHAR ? Value("") : Value::MinimumValue(plan.key_type);
	auto filter_data = make_shared_ptr<DynamicFilterData>(plan.comparison_type, std::move(minimum_value));
	for (idx_t i = 0; i < plan.targets.size(); i++) {
		auto &target = plan.targets[i];
		auto &get = nodes[target.node_index].get().Cast<LogicalGet>();
		get.table_filters.PushFilter(target.column_index,
		                             make_uniq<ExpressionFilter>(DynamicFilterPredicate(plan, i, filter_data)));
	}
	return filter_data;
}

namespace {
bool HasFrozenDynamicConjunct(const Expression &expression, const Expression &expected) {
	vector<reference<const Expression>> pending {expression};
	idx_t nodes = 0;
	while (!pending.empty()) {
		auto &current = pending.back().get();
		pending.pop_back();
		if (++nodes > 100000) {
			return false;
		}
		if (current.Equals(expected)) {
			return true;
		}
		if (current.GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
			for (auto &child : current.Cast<BoundConjunctionExpression>().GetChildren()) {
				pending.push_back(*child);
			}
		}
	}
	return false;
}

} // namespace

void TopN::ValidateDynamicFilterBinding(ClientContext &context, LogicalOperator &child,
                                        const NativeDynamicFilterPlan &plan,
                                        const shared_ptr<DynamicFilterData> &data) {
	ValidateDynamicFilterBindingInternal(context, child, plan, data, nullptr);
}

void TopN::ValidateDynamicFilterBindingInternal(ClientContext &context, LogicalOperator &child,
                                                const NativeDynamicFilterPlan &plan,
                                                const shared_ptr<DynamicFilterData> &data,
                                                optional_ptr<LogicalTopN> topn) {
	ValidateDynamicFilterPlacement(context, child, plan, topn);
	if (!data || data->comparison_type != plan.comparison_type) {
		throw InternalException("Frozen dynamic filter producer changed");
	}
	vector<reference<LogicalOperator>> nodes;
	if (!CollectDynamicFilterNodes(context, child, nodes)) {
		throw InternalException("Frozen dynamic filter binding traversal limit exceeded");
	}
	for (idx_t i = 0; i < plan.targets.size(); i++) {
		auto &target = plan.targets[i];
		auto &get = nodes[target.node_index].get().Cast<LogicalGet>();
		auto filter = get.table_filters.TryGetFilterByColumnIndex(target.column_index);
		auto expected = DynamicFilterPredicate(plan, i, data);
		if (!filter) {
			throw InternalException("Frozen dynamic filter receiver missing");
		}
		auto &expression = *ExpressionFilter::GetExpressionFilter(*filter, "Frozen dynamic binding").expr;
		if (!HasFrozenDynamicConjunct(expression, *expected) ||
		    (plan.scan_predicate && !HasFrozenDynamicConjunct(expression, *plan.scan_predicate))) {
			throw InternalException("Frozen dynamic filter receiver changed");
		}
	}
}

shared_ptr<DynamicFilterData> TopN::PushDynamicFilterIntoScans(ClientContext &context, LogicalOperator &child,
                                                               ColumnBinding binding, const LogicalType &type,
                                                               bool nulls_first, ExpressionType comparison_type) {
	auto plan = DescribeDynamicFilterIntoScans(context, child, binding, type, nulls_first, comparison_type);
	return plan ? BindDynamicFilterIntoScans(context, child, *plan) : nullptr;
}

unique_ptr<NativeDynamicFilterPlan> TopN::DescribeDynamicFilters(ClientContext &context, LogicalTopN &op) {
	if (op.children.size() != 1 || op.orders.empty()) {
		return nullptr;
	}
	auto &first = op.orders[0];
	auto &type = first.expression->GetReturnType();
	if ((!TypeIsNumeric(type.InternalType()) && type.id() != LogicalTypeId::VARCHAR) ||
	    first.expression->GetExpressionType() != ExpressionType::BOUND_COLUMN_REF) {
		return nullptr;
	}
	auto &colref = first.expression->Cast<BoundColumnRefExpression>();
	ExpressionType comparison;
	if (first.type == OrderType::ASCENDING) {
		comparison =
		    op.orders.size() == 1 ? ExpressionType::COMPARE_LESSTHAN : ExpressionType::COMPARE_LESSTHANOREQUALTO;
	} else {
		comparison =
		    op.orders.size() == 1 ? ExpressionType::COMPARE_GREATERTHAN : ExpressionType::COMPARE_GREATERTHANOREQUALTO;
	}
	return DescribeDynamicFilterIntoScansInternal(context, *op.children[0], colref.Binding(), type,
	                                              first.null_order == OrderByNullType::NULLS_FIRST, comparison, op);
}

shared_ptr<DynamicFilterData> TopN::BindDynamicFilters(ClientContext &context, LogicalTopN &op,
                                                       const NativeDynamicFilterPlan &plan) {
	if (op.children.size() != 1) {
		throw InternalException("Frozen TopN placement requires one input");
	}
	return BindDynamicFilterIntoScansInternal(context, *op.children[0], plan, op);
}

void TopN::ValidateDynamicFilters(ClientContext &context, LogicalTopN &op, const NativeDynamicFilterPlan &plan,
                                  const shared_ptr<DynamicFilterData> &data) {
	if (op.children.size() != 1) {
		throw InternalException("Frozen TopN placement requires one input");
	}
	ValidateDynamicFilterBindingInternal(context, *op.children[0], plan, data, op);
}

void TopN::PushdownDynamicFilters(LogicalTopN &op) {
	if (op.dynamic_filter) {
		return;
	}
	auto plan = DescribeDynamicFilters(context, op);
	if (plan) {
		op.dynamic_filter = BindDynamicFilters(context, op, *plan);
	}
}

unique_ptr<LogicalOperator> TopN::Optimize(unique_ptr<LogicalOperator> op) {
	if (CanOptimize(*op, &context)) {
		vector<unique_ptr<LogicalOperator>> projections;

		// traverse operator tree and collect all projection nodes until we reach
		// the order by operator

		auto child = std::move(op->children[0]);
		// collect all projections until we get to the order by
		while (child->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			D_ASSERT(!child->children.empty());
			auto tmp = std::move(child->children[0]);
			projections.push_back(std::move(child));
			child = std::move(tmp);
		}
		D_ASSERT(child->type == LogicalOperatorType::LOGICAL_ORDER_BY);
		auto &order_by = child->Cast<LogicalOrder>();

		// Move order by operator into children of limit operator
		op->children[0] = std::move(child);

		auto &limit = op->Cast<LogicalLimit>();
		auto limit_val = limit.limit_val.GetConstantValue();
		idx_t offset_val = 0;
		if (limit.offset_val.Type() == LimitNodeType::CONSTANT_VALUE) {
			offset_val = limit.offset_val.GetConstantValue();
		}
		auto topn = make_uniq<LogicalTopN>(std::move(order_by.orders), limit_val, offset_val);
		topn->unpruned_offset = limit.unpruned_offset;
		topn->AddChild(std::move(order_by.children[0]));
		auto cardinality = limit_val;
		if (topn->children[0]->has_estimated_cardinality && topn->children[0]->estimated_cardinality < limit_val) {
			cardinality = topn->children[0]->estimated_cardinality;
		}
		topn->SetEstimatedCardinality(cardinality);
		op = std::move(topn);

		// reconstruct all projection nodes above limit operator
		while (!projections.empty()) {
			auto node = std::move(projections.back());
			node->children[0] = std::move(op);
			op = std::move(node);
			projections.pop_back();
		}
	}
	if (op->type == LogicalOperatorType::LOGICAL_TOP_N) {
		PushdownDynamicFilters(op->Cast<LogicalTopN>());
	}

	for (auto &child : op->children) {
		child = Optimize(std::move(child));
	}
	return op;
}

} // namespace duckdb
