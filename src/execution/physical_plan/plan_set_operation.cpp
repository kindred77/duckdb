#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/prepared_set_operation.hpp"

#include "duckdb/execution/operator/aggregate/physical_hash_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_window.hpp"
#include "duckdb/execution/operator/join/physical_hash_join.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/operator/set/physical_union.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/function/window/rows_functions.hpp"
#include "duckdb/function/window_function.hpp"
#include "duckdb/execution/set_operation_plan.hpp"
#include "duckdb/common/sorting/hashed_sort.hpp"
#include "duckdb/common/types/row/tuple_data_layout.hpp"

namespace duckdb {

//! The row number of a row among those equal in all columns. The last correlated_column_count columns are compared as
//! they are, the others under their collations
static vector<unique_ptr<Expression>> CreatePartitionedRowNumExpression(ClientContext &client,
                                                                        const vector<LogicalType> &types,
                                                                        idx_t correlated_column_count) {
	vector<unique_ptr<Expression>> res;
	auto expr = GetBuiltinWindowFunction(client, RowNumberFun::Name, {})->Bind(client);
	expr->WindowStartMutable() = WindowBoundary::UNBOUNDED_PRECEDING;
	expr->WindowEndMutable() = WindowBoundary::UNBOUNDED_FOLLOWING;
	for (idx_t i = 0; i < types.size(); i++) {
		expr->PartitionsMutable().push_back(make_uniq<BoundReferenceExpression>(types[i], i));
		if (i + correlated_column_count < types.size()) {
			ExpressionBinder::PushCollation(client, expr->PartitionsMutable().back(), types[i]);
		}
	}
	res.push_back(std::move(expr));
	return res;
}

static JoinCondition CreateNotDistinctComparison(ClientContext &context, const LogicalType &type, idx_t i,
                                                 bool push_collation) {
	auto left = make_uniq<BoundReferenceExpression>(type, i);
	auto right = make_uniq<BoundReferenceExpression>(type, i);
	JoinCondition cond(std::move(left), std::move(right), ExpressionType::COMPARE_NOT_DISTINCT_FROM);
	if (push_collation) {
		ExpressionBinder::PushCollation(context, cond.LeftReference(), type);
		ExpressionBinder::PushCollation(context, cond.RightReference(), type);
	}

	return cond;
}

//! The types to compare the columns of EXCEPT / INTERSECT with - a collation of either side applies (as for UNION)
static vector<LogicalType> GetComparisonTypes(ClientContext &context, const LogicalSetOperation &op,
                                              const vector<LogicalType> &left_types,
                                              const vector<LogicalType> &right_types) {
	if (op.comparison_types.size() == left_types.size()) {
		// the types the binder resolved
		return op.comparison_types;
	}
	// the types only differ in their collations here, but a collation can be missing from a child (e.g. when the
	// projection applying a COLLATE was removed) or from the operator (it takes the types of the left child)
	vector<LogicalType> types;
	for (idx_t i = 0; i < left_types.size(); i++) {
		auto type = LogicalType::ForceMaxLogicalType(context, left_types[i], right_types[i]);
		// the operator types can be outdated (e.g. compressed children), only take a collation from them
		if (i < op.types.size() && op.types[i].id() == type.id()) {
			type = LogicalType::ForceMaxLogicalType(context, op.types[i], type);
		}
		types.push_back(std::move(type));
	}
	return types;
}

vector<SetOperationWindowMaterialization>
GetSetOperationWindowMaterializations(ClientContext &context, const LogicalSetOperation &op,
                                      const vector<vector<LogicalType>> &input_types) {
	if (!op.setop_all ||
	    (op.type != LogicalOperatorType::LOGICAL_EXCEPT && op.type != LogicalOperatorType::LOGICAL_INTERSECT) ||
	    input_types.size() != 2 || input_types[0] != input_types[1]) {
		throw InternalException("Invalid fixed bag Window description");
	}
	auto comparison_types = GetComparisonTypes(context, op, input_types[0], input_types[1]);
	if (op.correlated_column_count > comparison_types.size()) {
		throw InternalException("Invalid correlated bag columns");
	}
	vector<SetOperationWindowMaterialization> result;
	for (auto &types : input_types) {
		auto expressions = CreatePartitionedRowNumExpression(context, comparison_types, op.correlated_column_count);
		auto &window = expressions[0]->Cast<BoundWindowExpression>();
		SetOperationWindowMaterialization description;
		if (!window.Partitions().empty()) {
			HashedSort sort(context, window.Partitions(), window.OrderBy(), types, window.PartitionsStats(), 0);
			auto layout = sort.CreateGroupingLayout();
			description.row_width = layout->GetRowWidth();
			description.variable_width = !layout->AllConstant();
			description.partitioned = true;
			description.sort_key_width = sort.sort->GetKeyLayout().GetRowWidth();
			description.sort_payload_width = sort.sort->GetPayloadLayout().GetRowWidth();
			description.variable_sort_width =
			    !sort.sort->GetKeyLayout().AllConstant() || !sort.sort->GetPayloadLayout().AllConstant();
		}
		result.push_back(description);
	}
	return result;
}

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalSetOperation &op) {
	ArenaLinkedList<reference<PhysicalOperator>> children(physical_plan->ArenaRef());
	for (auto &child : op.children) {
		children.push_back(CreatePlanRecursive(*child));
	}
	PreparedSetOperation::InputTypes inputs;
	for (auto &child : children) {
		inputs.push_back(child.get().GetTypes());
	}
	PreparedSetOperation plan(context, op, inputs);
	return plan.Build(context, *this, op, children);
}

PreparedSetOperation::PreparedSetOperation(ClientContext &context, const LogicalSetOperation &op,
                                           const InputTypes &inputs)
    : distinct(!op.setop_all), allow_out_of_order(op.allow_out_of_order) {
	// Filter pushdown can leave a UNION with one nonempty input.
	if (inputs.empty()) {
		throw InternalException("Set operation requires at least one input");
	}
	for (auto &types : inputs) {
		if (types.get() != inputs[0].get()) {
			throw InvalidInputException("Type mismatch for SET OPERATION");
		}
	}
	if (distinct) {
		for (idx_t i = 0; i < op.types.size(); i++) {
			groups.push_back(make_uniq<BoundReferenceExpression>(op.types[i], i));
		}
	}
	if (op.type == LogicalOperatorType::LOGICAL_UNION) {
		return;
	}
	if ((op.type != LogicalOperatorType::LOGICAL_EXCEPT && op.type != LogicalOperatorType::LOGICAL_INTERSECT) ||
	    inputs.size() != 2) {
		throw InternalException("Invalid binary set operation");
	}
	comparison_types = GetComparisonTypes(context, op, inputs[0], inputs[1]);
	auto &types = comparison_types;
	if (op.correlated_column_count > types.size()) {
		throw InternalException("Invalid correlated set operation width");
	}
	vector<JoinCondition> conditions;
	for (idx_t i = 0; i < types.size(); i++) {
		conditions.push_back(
		    CreateNotDistinctComparison(context, types[i], i, i + op.correlated_column_count < types.size()));
	}
	if (op.setop_all) {
		window_types = types;
		window_types.push_back(LogicalType::BIGINT);
		left_window = CreatePartitionedRowNumExpression(context, types, op.correlated_column_count);
		right_window = CreatePartitionedRowNumExpression(context, types, op.correlated_column_count);
		conditions.push_back(CreateNotDistinctComparison(context, LogicalType::BIGINT, types.size(), false));
		for (idx_t i = 0; i < types.size(); i++) {
			projection.push_back(make_uniq<BoundReferenceExpression>(types[i], i));
		}
	}
	const auto mode = op.type == LogicalOperatorType::LOGICAL_EXCEPT ? JoinType::ANTI : JoinType::SEMI;
	join = make_uniq<PreparedHashJoin>(op.setop_all ? window_types : inputs[0].get(),
	                                   op.setop_all ? window_types : inputs[1].get(), std::move(conditions), mode,
	                                   vector<ProjectionIndex>(), vector<ProjectionIndex>(), vector<LogicalType>(),
	                                   nullptr);
}

PhysicalOperator &PreparedSetOperation::Build(ClientContext &context, PhysicalPlanGenerator &generator,
                                              LogicalSetOperation &op,
                                              const ArenaLinkedList<reference<PhysicalOperator>> &children) {
	optional_ptr<PhysicalOperator> result;
	if (!join) {
		result = generator.Make<PhysicalUnion>(op.types, children, op.estimated_cardinality, allow_out_of_order);
	} else {
		auto left = children[0];
		auto right = children[1];
		if (!window_types.empty()) {
			auto &lhs = generator.Make<PhysicalWindow>(context, window_types, std::move(left_window),
			                                           left.get().estimated_cardinality);
			lhs.children.push_back(left);
			left = lhs;
			auto &rhs = generator.Make<PhysicalWindow>(context, window_types, std::move(right_window),
			                                           right.get().estimated_cardinality);
			rhs.children.push_back(right);
			right = rhs;
			op.types.push_back(LogicalType::BIGINT);
		}
		result = generator.Make<PhysicalHashJoin>(op, left, right, std::move(*join), op.estimated_cardinality);
		if (!window_types.empty()) {
			op.types.pop_back();
			auto &proj =
			    generator.Make<PhysicalProjection>(comparison_types, std::move(projection), op.estimated_cardinality);
			proj.children.push_back(*result);
			result = proj;
		}
	}
	if (distinct) {
		auto &group_by = generator.Make<PhysicalHashAggregate>(context, op.types, vector<unique_ptr<Expression>>(),
		                                                       std::move(groups), result->estimated_cardinality);
		group_by.children.push_back(*result);
		result = group_by;
	}
	return *result;
}

} // namespace duckdb
