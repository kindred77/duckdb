#include "duckdb/optimizer/cbo/native_candidate_plan.hpp"
#include "duckdb/common/value_operations/value_operations.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include <limits>

namespace duckdb {

NativeCandidatePlan NativeCandidatePlan::CreatePartitionedOrder(const Memo &memo, GroupExpressionId source,
                                                                vector<Value> boundaries, TableIndex union_index,
                                                                const std::function<void()> &checkpoint,
                                                                vector<idx_t> row_counts, vector<idx_t> overlaps) {
	const auto version = memo.GetVersion();
	auto step = [&]() {
		if (checkpoint) {
			checkpoint();
		}
		if (version != memo.GetVersion()) {
			throw InvalidInputException("Native partition cover has a stale Memo");
		}
	};
	step();
	const auto &snapshot = memo.GetOperatorSnapshot(source);
	const auto &op = snapshot.GetOperator();
	const auto &children = memo.GetChildGroups(source);
	if (op.type != LogicalOperatorType::LOGICAL_ORDER_BY || children.size() != 1 || boundaries.empty() ||
	    boundaries.size() > 10000) {
		throw InvalidInputException("Native partition cover requires an ORDER and bounded cut points");
	}
	const auto &order = op.Cast<LogicalOrder>();
	if (order.orders.empty() || order.orders[0].expression->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
	    (order.orders[0].type != OrderType::ASCENDING && order.orders[0].type != OrderType::DESCENDING) ||
	    (order.orders[0].null_order != OrderByNullType::NULLS_FIRST &&
	     order.orders[0].null_order != OrderByNullType::NULLS_LAST)) {
		throw InvalidInputException("Native partition cover requires a resolved leading column order");
	}
	const auto &key = *order.orders[0].expression;
	if (key.Cast<BoundColumnRefExpression>().Depth()) {
		throw InvalidInputException("Native partition cover requires a local leading column");
	}
	const auto &type = key.GetReturnType();
	if (type.id() == LogicalTypeId::VARCHAR && !StringType::GetCollation(type).empty()) {
		throw InvalidInputException("Native partition cover requires the key comparison order");
	}
	for (idx_t i = 0; i < boundaries.size(); i++) {
		step();
		if (boundaries[i].IsNull() || !boundaries[i].type().EqualsIncludingCollation(type) ||
		    (i && !ValueOperations::LessThan(boundaries[i - 1], boundaries[i]))) {
			throw InvalidInputException("Native partition cut points must be typed non-NULL increasing values");
		}
	}
	auto current = source;
	for (idx_t depth = 0;; depth++) {
		step();
		if (depth >= 1000) {
			throw InvalidInputException("Native partition cover input depth exceeded");
		}
		const auto &node = memo.GetOperatorSnapshot(current).GetOperator();
		const auto &inputs = memo.GetChildGroups(current);
		bool unsafe = node.HasVolatileExpressions() || node.HasSideEffects();
		LogicalOperatorVisitor::EnumerateExpressions(node, [&](const unique_ptr<Expression> *expression) {
			step();
			unsafe = unsafe || (*expression)->HasParameter();
		});
		if (unsafe) {
			throw InvalidInputException("Native partition cover cannot repeat parameters or effects");
		}
		if (node.type == LogicalOperatorType::LOGICAL_GET) {
			if (!inputs.empty() || node.Cast<LogicalGet>().function.stability == FunctionStability::VOLATILE) {
				throw InvalidInputException("Native partition cover requires a repeatable leaf scan");
			}
			break;
		}
		if (inputs.size() != 1 || (current != source && node.type != LogicalOperatorType::LOGICAL_FILTER &&
		                           node.type != LogicalOperatorType::LOGICAL_PROJECTION)) {
			throw InvalidInputException("Native partition cover requires a pure unary scan input");
		}
		current = memo.GetRepresentativeExpressionId(inputs[0]);
	}
	const auto &input_types = snapshot.GetChildOutputTypes()[0];
	const auto &input_bindings = snapshot.GetChildOutputBindings()[0];
	auto carrier = [](const vector<LogicalType> &types, const vector<ColumnBinding> &bindings) {
		return make_uniq<LogicalEmptyResult>(types, bindings);
	};
	NativeCandidatePlan result;
	vector<unique_ptr<LogicalOperator>> union_children;
	vector<NativeCandidateInput> union_inputs;
	const auto count = boundaries.size() + 1;
	if ((!row_counts.empty() && row_counts.size() != count) || (!overlaps.empty() && overlaps.size() != count)) {
		throw InvalidInputException("Native partition weights have an incompatible range count");
	}
	vector<idx_t> cumulative(count + 1, 0);
	if (!row_counts.empty()) {
		for (idx_t i = 0; i < count; i++) {
			step();
			if (row_counts[i] > std::numeric_limits<idx_t>::max() - cumulative[i]) {
				throw InvalidInputException("Native partition row weights overflow");
			}
			cumulative[i + 1] = cumulative[i] + row_counts[i];
		}
	}
	for (idx_t branch = 0; branch < count; branch++) {
		step();
		const auto range = order.orders[0].type == OrderType::ASCENDING ? branch : count - branch - 1;
		vector<unique_ptr<Expression>> comparisons;
		if (range) {
			comparisons.push_back(
			    BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHANOREQUALTO, key.Copy(),
			                                      make_uniq<BoundConstantExpression>(boundaries[range - 1])));
		}
		if (range < boundaries.size()) {
			comparisons.push_back(BoundComparisonExpression::Create(
			    ExpressionType::COMPARE_LESSTHAN, key.Copy(), make_uniq<BoundConstantExpression>(boundaries[range])));
		}
		auto predicate = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(comparisons));
		const bool includes_null =
		    order.orders[0].null_order == OrderByNullType::NULLS_FIRST ? branch == 0 : branch == count - 1;
		if (includes_null) {
			auto is_null =
			    make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_IS_NULL, LogicalType::BOOLEAN, key.Copy());
			predicate = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_OR, std::move(predicate),
			                                                  std::move(is_null));
		}
		auto filter = make_uniq<LogicalFilter>(std::move(predicate));
		filter->children.push_back(carrier(input_types, input_bindings));
		filter->ResolveOperatorTypes();
		auto captured_filter = NativeOperatorSnapshot::CaptureOperator(std::move(filter));
		auto filter_id = result.AddExpression(std::move(captured_filter.snapshot),
		                                      {NativeCandidateInput::ExistingGroup(children[0])});
		result.SetPartitionEstimate(filter_id,
		                            {children[0], cumulative[range], cumulative[range + 1], cumulative.back(),
		                             overlaps.empty() ? 0 : overlaps[range]},
		                            memo);
		auto ordered = snapshot.CopyOperatorWithoutChildren();
		ordered->children.push_back(carrier(input_types, input_bindings));
		ordered->ResolveOperatorTypes();
		auto captured_order = NativeOperatorSnapshot::CaptureOperator(std::move(ordered));
		auto order_id =
		    result.AddExpression(std::move(captured_order.snapshot), {NativeCandidateInput::NewExpression(filter_id)});
		union_children.push_back(carrier(op.types, snapshot.GetOutputBindings()));
		union_inputs.push_back(NativeCandidateInput::NewExpression(order_id));
	}
	auto combined = make_uniq<LogicalSetOperation>(union_index, op.types.size(), std::move(union_children),
	                                               LogicalOperatorType::LOGICAL_UNION, true, false);
	combined->ResolveOperatorTypes();
	auto captured_union = NativeOperatorSnapshot::CaptureOperator(std::move(combined));
	result.partitioned_order_root = result.AddExpression(std::move(captured_union.snapshot), std::move(union_inputs));
	result.partitioned_order_source = source;
	result.partitioned_order_memo = memo;
	step();
	return result;
}

void NativeCandidatePlan::SetPartitionEstimate(CandidateExpressionId expression, NativePartitionEstimate estimate,
                                               const Memo &memo) {
	if (expression.index >= expressions.size() || estimate.lower_rows > estimate.upper_rows ||
	    estimate.upper_rows > estimate.total_rows) {
		throw InvalidInputException("Native partition estimate has invalid bounds");
	}
	if (partition_statistics_memo && partition_statistics_memo != optional_ptr<const Memo>(memo)) {
		throw InvalidInputException("Native partition estimates require a single Memo");
	}
	partition_statistics_memo = memo;
	expressions[expression.index].partition_estimate = estimate;
}

NativeCandidateInput NativeCandidateInput::ExistingGroup(GroupId group) {
	return {group, CandidateExpressionId()};
}

NativeCandidateInput NativeCandidateInput::NewExpression(CandidateExpressionId expression) {
	return {GroupId(), expression};
}

CandidateExpressionId NativeCandidatePlan::AddExpression(unique_ptr<NativeOperatorSnapshot> snapshot,
                                                         vector<NativeCandidateInput> children) {
	if (!snapshot || snapshot->GetChildOutputBindings().size() != children.size()) {
		throw InternalException("Native candidate expression has no snapshot or incompatible arity");
	}
	if (expressions.size() >= 100000) {
		throw InvalidInputException("Native candidate expression limit exceeded");
	}
	for (auto &child : children) {
		if (child.group.IsValid() == child.expression.IsValid()) {
			throw InternalException("Native candidate input requires exactly one group or expression");
		}
		if (child.expression.IsValid() && child.expression.index >= expressions.size()) {
			throw InvalidInputException("Native candidate input must reference an earlier expression");
		}
	}
	auto id = CandidateExpressionId(expressions.size());
	expressions.push_back({std::move(snapshot), std::move(children), GroupExpressionId(), nullopt});
	return id;
}

CandidateExpressionId NativeCandidatePlan::AddScanExpression(unique_ptr<NativeOperatorSnapshot> snapshot,
                                                             GroupExpressionId source) {
	if (!source.IsValid() || !snapshot || snapshot->GetOperator().type != LogicalOperatorType::LOGICAL_GET ||
	    !snapshot->GetChildOutputBindings().empty()) {
		throw InvalidInputException("Native scan candidate requires a source expression and a leaf scan");
	}
	auto id = AddExpression(std::move(snapshot), {});
	expressions[id.index].scan_source = source;
	return id;
}

CandidateExpressionId NativeCandidatePlan::AddEmptyScanExpression(unique_ptr<NativeOperatorSnapshot> snapshot,
                                                                  GroupExpressionId source) {
	if (!source.IsValid() || !snapshot || snapshot->GetOperator().type != LogicalOperatorType::LOGICAL_EMPTY_RESULT ||
	    !snapshot->GetChildOutputBindings().empty()) {
		throw InvalidInputException("Native empty scan candidate requires a source and a leaf empty result");
	}
	auto id = AddExpression(std::move(snapshot), {});
	expressions[id.index].scan_source = source;
	return id;
}

const NativeOperatorSnapshot &NativeCandidatePlan::GetRootSnapshot() const {
	if (expressions.empty()) {
		throw InvalidInputException("Native candidate plan has no root expression");
	}
	return *expressions.back().snapshot;
}

idx_t NativeCandidatePlan::GetExpressionCount() const {
	return expressions.size();
}

} // namespace duckdb
