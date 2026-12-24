#pragma once
#include "duckdb/planner/bound_result_modifier.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/optimizer/cbo/cost/cost_preparation.hpp"
#include "duckdb/execution/column_binding_resolver.hpp"
#include "duckdb/optimizer/cbo/base/native_type_width.hpp"
namespace duckdb {
namespace cbo {
struct SortCostProgress {
	idx_t EncodingWork() const;

	vector<ColumnBinding> bindings;
	vector<idx_t> projections;
	vector<LogicalType> types;
	unique_ptr<ColumnBindingResolver> resolver;
	vector<BoundOrderByNode> orders;
	NativeTypeWidthWalk key_width;
	idx_t next_key = 0;
	double encoded_bytes = 0;
	bool variable_key = false;
	idx_t inline_capacity = 0;
	double key_bytes = 0;
	double payload_bytes = 0;
	bool variable_state = false;
	bool ready = false;
};

struct OrderEnforcement {
	bool Prepare(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics, GroupId group,
	             const RequiredProperties &required, const SearchEnvironment &environment, NativeCandidateWork &work);
	vector<PropertyColumn> columns;
	idx_t collation_functions = 0;
	unique_ptr<Expression> expression;
	vector<reference<const Expression>> pending;
	shared_ptr<vector<BoundOrderByNode>> keys = make_shared_ptr<vector<BoundOrderByNode>>();
	SortCostProgress cost;
	optional<SearchCandidate> candidate;
	idx_t estimated_rows = 0;
};

struct VisibleOrder {
	void Derive(const RequestCostInputs &inputs, const NativeOperatorSnapshot &snapshot,
	            const vector<BoundOrderByNode> &orders, DerivedProperties &properties);

private:
	column_binding_map_t<idx_t> positions;
	idx_t mapped = 0;
	OrderSpec order;
	bool complete = false;
};
} // namespace cbo
} // namespace duckdb
