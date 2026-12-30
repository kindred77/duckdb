#include "duckdb/optimizer/aggregate_rewrite_helper.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/optimizer/column_origin.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

namespace duckdb {

optional_idx AggregateRewriteHelper::GetDirectReferenceIndex(const Expression &expression, LogicalOperator &input) {
	return ColumnOriginHelper::GetDirectReferenceIndex(expression, input);
}

vector<Identifier> AggregateRewriteHelper::GenerateColumnNames(const string &prefix, idx_t column_count) {
	vector<Identifier> result;
	result.reserve(column_count);
	for (idx_t col_idx = 0; col_idx < column_count; col_idx++) {
		result.emplace_back(StringUtil::Format("%s_%llu", prefix, col_idx));
	}
	return result;
}

static void RebindExpression(unique_ptr<Expression> &expr, const column_binding_map_t<ColumnBinding> &replacement_map) {
	if (!expr || replacement_map.empty()) {
		return;
	}
	expr = ExpressionIterator::PreorderReplace<BoundColumnRefExpression>(
	    std::move(expr), [&](const BoundColumnRefExpression &colref) -> unique_ptr<Expression> {
		    auto entry = replacement_map.find(colref.Binding());
		    if (entry == replacement_map.end()) {
			    return nullptr;
		    }
		    return colref.WithBinding(entry->second);
	    });
}

unique_ptr<Expression>
AggregateRewriteHelper::CopyAndRebind(const Expression &expr,
                                      const column_binding_map_t<ColumnBinding> &replacement_map) {
	auto result = expr.Copy();
	RebindExpression(result, replacement_map);
	return result;
}

bool AggregateRewriteHelper::StageVolatileAggregateInputs(Optimizer &optimizer, LogicalAggregate &aggr) {
	// Share volatile inputs across branches in aggregate evaluation order.
	unique_ptr<LogicalProjection> projection;
	auto stage = [&](unique_ptr<Expression> &expr) {
		if (!expr || !expr->IsVolatile()) {
			return;
		}
		if (!projection) {
			if (aggr.children.size() != 1) {
				throw InternalException("Aggregate input preparation requires one child");
			}
			projection =
			    LogicalProjection::CreateIdentity(optimizer.binder.GenerateTableIndex(), std::move(aggr.children[0]));
		}
		const ColumnBinding binding(projection->table_index, ProjectionIndex(projection->expressions.size()));
		auto reference = make_uniq<BoundColumnRefExpression>(expr->GetReturnType(), binding);
		projection->expressions.push_back(std::move(expr));
		expr = std::move(reference);
	};

	for (auto &group : aggr.groups) {
		stage(group);
	}
	for (auto &expr : aggr.expressions) {
		auto &aggregate = expr->Cast<BoundAggregateExpression>();
		for (auto &child : aggregate.GetChildrenMutable()) {
			stage(child);
		}
		if (aggregate.GetOrderBys()) {
			for (auto &order : aggregate.GetOrderBysMutable()->orders) {
				stage(order.expression);
			}
		}
		stage(aggregate.GetFilterMutable());
	}
	if (!projection) {
		return false;
	}

	auto child_bindings = projection->children[0]->GetColumnBindings();
	column_binding_map_t<ColumnBinding> projection_replacements;
	for (idx_t col_idx = 0; col_idx < child_bindings.size(); col_idx++) {
		projection_replacements[child_bindings[col_idx]] =
		    ColumnBinding(projection->table_index, ProjectionIndex(col_idx));
	}
	for (auto &group : aggr.groups) {
		RebindExpression(group, projection_replacements);
	}
	for (auto &expr : aggr.expressions) {
		RebindExpression(expr, projection_replacements);
	}

	aggr.children[0] = std::move(projection);
	return true;
}

unique_ptr<LogicalOperator> AggregateRewriteHelper::CreateCTERef(Optimizer &optimizer, TableIndex cte_index,
                                                                 const vector<LogicalType> &input_types,
                                                                 const vector<Identifier> &input_names,
                                                                 const vector<ColumnBinding> &input_bindings,
                                                                 column_binding_map_t<ColumnBinding> &replacement_map) {
	auto cte_ref_index = optimizer.binder.GenerateTableIndex();
	for (idx_t col_idx = 0; col_idx < input_bindings.size(); col_idx++) {
		replacement_map[input_bindings[col_idx]] = ColumnBinding(cte_ref_index, ProjectionIndex(col_idx));
	}
	return make_uniq<LogicalCTERef>(cte_ref_index, cte_index, input_types, input_names);
}

} // namespace duckdb
