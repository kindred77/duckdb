#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"

namespace duckdb {

using Filter = FilterPushdown::Filter;

unique_ptr<LogicalOperator> FilterPushdown::PushdownFilter(unique_ptr<LogicalOperator> op) {
	D_ASSERT(op->type == LogicalOperatorType::LOGICAL_FILTER);
	auto &filter = op->Cast<LogicalFilter>();
	if (filter.HasProjectionMap()) {
		if (!filter.expressions.empty()) {
			for (auto &expression : filter.expressions) {
				if (expression->CanThrow() || expression->IsVolatile() || ExpressionBarrier::Contains(*expression)) {
					return FinishPushdown(std::move(op));
				}
			}
			auto predicates = make_uniq<LogicalFilter>();
			predicates->expressions = std::move(filter.expressions);
			predicates->children.push_back(std::move(filter.children[0]));
			if (filter.has_estimated_cardinality) {
				predicates->SetEstimatedCardinality(filter.estimated_cardinality);
			}
			filter.children[0] = std::move(predicates);
		}
		vector<unique_ptr<Expression>> remain_expressions;
		for (idx_t i = 0; i < filters.size(); i++) {
			if (!filters[i]->filter->CanThrow() && !filters[i]->filter->IsVolatile()) {
				continue;
			}
			remain_expressions.push_back(std::move(filters[i]->filter));
			filters.erase_at(i--);
		}
		// Preserve the output layout and the evaluation boundary of unsafe predicates.
		RewriteChild(*op, 0);
		if (filter.GetColumnBindings() == filter.children[0]->GetColumnBindings()) {
			auto child = std::move(filter.children[0]);
			op = std::move(child);
		}
		return AddLogicalFilter(std::move(op), std::move(remain_expressions));
	}
	// filter: gather the filters and remove the filter from the set of operations
	for (auto &expression : filter.expressions) {
		if (AddFilter(std::move(expression)) == FilterResult::UNSATISFIABLE) {
			// filter statically evaluates to false, strip tree
			return make_uniq<LogicalEmptyResult>(std::move(op));
		}
	}
	GenerateFilters();
	return Rewrite(std::move(filter.children[0]));
}

} // namespace duckdb
