#pragma once

#include "duckdb/planner/expression.hpp"

namespace duckdb {
class ClientContext;
class LogicalComparisonJoin;
class PhysicalOperator;
class PhysicalPlanGenerator;
struct PreparedRecursiveProbe {
	static PreparedRecursiveProbe BindSelected(ClientContext &context, LogicalComparisonJoin &op,
	                                           const vector<LogicalType> &probe, const vector<LogicalType> &state,
	                                           const vector<idx_t> &keys, idx_t residual_count);

	bool TryBind(ClientContext &context, LogicalComparisonJoin &op, const vector<LogicalType> &left,
	             const vector<LogicalType> &right, const vector<idx_t> &keys, bool state_left);
	PhysicalOperator &Build(PhysicalPlanGenerator &generator, LogicalComparisonJoin &op, PhysicalOperator &left,
	                        PhysicalOperator &right);

private:
	bool state_on_left = false;
	vector<idx_t> distinct_idx;
	vector<idx_t> state_key_indices, probe_key_indices;
	vector<ExpressionType> key_comparisons;
	vector<unique_ptr<Expression>> probe_key_normalizers;
	vector<bool> normalized;
	vector<idx_t> left_projection_map, right_projection_map;
	vector<unique_ptr<Expression>> residuals;
};
} // namespace duckdb
