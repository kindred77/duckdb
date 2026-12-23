#pragma once
#include "duckdb/planner/expression.hpp"

namespace duckdb {
class ClientContext;
class LogicalRecursiveCTE;
enum class RecursiveCTEMode : uint8_t;
struct PreparedRecursiveUnion {
	PreparedRecursiveUnion(ClientContext &context, LogicalRecursiveCTE &op, idx_t columns);
	RecursiveCTEMode mode;
	bool keyed;
	vector<LogicalType> distinct_types, payload_types;
	vector<idx_t> distinct_idx, payload_idx;
	vector<unique_ptr<Expression>> payload_aggregates;
	vector<unique_ptr<Expression>> payload_comparisons;
	vector<unique_ptr<Expression>> payload_distinct_from;

	vector<LogicalType> hash_key_types;
	vector<LogicalType> aggregate_types;
	vector<unique_ptr<Expression>> key_normalizers;
	vector<bool> key_requires_normalization;
	vector<idx_t> key_representative_indices;
};
} // namespace duckdb
