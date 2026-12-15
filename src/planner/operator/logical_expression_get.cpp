#include "duckdb/planner/operator/logical_expression_get.hpp"

#include "duckdb/common/limits.hpp"
#include "duckdb/common/operator/multiply.hpp"
#include "duckdb/main/config.hpp"

namespace duckdb {

bool LogicalExpressionGet::IsFoldable() const {
	for (const auto &row : expressions) {
		for (const auto &expression : row) {
			if (!expression->IsFoldable()) {
				return false;
			}
		}
	}
	return true;
}

idx_t LogicalExpressionGet::EstimateCardinality(ClientContext &context) {
	if (has_estimated_cardinality) {
		return estimated_cardinality;
	}
	const auto input_rows = children.empty() ? idx_t(1) : children[0]->EstimateCardinality(context);
	const idx_t rows_per_input = expressions.size();
	idx_t rows;
	if (!TryMultiplyOperator::Operation(input_rows, rows_per_input, rows)) {
		return NumericLimits<idx_t>::Maximum();
	}
	return rows;
}

vector<TableIndex> LogicalExpressionGet::GetTableIndex() const {
	return vector<TableIndex> {table_index};
}

string LogicalExpressionGet::GetName() const {
#ifdef DEBUG
	if (DBConfigOptions::debug_print_bindings) {
		return LogicalOperator::GetName() + StringUtil::Format(" #%llu", table_index.index);
	}
#endif
	return LogicalOperator::GetName();
}

} // namespace duckdb
