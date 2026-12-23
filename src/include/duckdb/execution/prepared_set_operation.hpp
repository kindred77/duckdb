#pragma once

#include "duckdb/common/arena_linked_list.hpp"
#include "duckdb/execution/operator/join/physical_hash_join.hpp"

namespace duckdb {
class PhysicalPlanGenerator;
class LogicalSetOperation;

class PreparedSetOperation {
public:
	using InputTypes = vector<const_reference<vector<LogicalType>>>;
	PreparedSetOperation(ClientContext &context, const LogicalSetOperation &op, const InputTypes &inputs);
	PhysicalOperator &Build(ClientContext &context, PhysicalPlanGenerator &generator, LogicalSetOperation &op,
	                        const ArenaLinkedList<reference<PhysicalOperator>> &children);

private:
	unique_ptr<PreparedHashJoin> join;
	vector<LogicalType> comparison_types;
	vector<LogicalType> window_types;
	vector<unique_ptr<Expression>> left_window;
	vector<unique_ptr<Expression>> right_window;
	vector<unique_ptr<Expression>> projection;
	vector<unique_ptr<Expression>> groups;
	bool distinct = false;
	bool allow_out_of_order = false;
};
} // namespace duckdb
