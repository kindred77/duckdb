#include "duckdb/execution/operator/order/physical_top_n.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/top_n_plan.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/optimizer/native_dynamic_filter_plan.hpp"
#include "duckdb/optimizer/topn_optimizer.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include <limits>
#include "duckdb/execution/operator/aggregate/physical_window.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/operator/filter/physical_filter.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"

namespace duckdb {

NativeTopNRecipe::NativeTopNRecipe(ClientContext &context, LogicalTopN &logical, TopNStrategy strategy_p)
    : scope(context, logical), strategy(strategy_p),
      input_types(logical.children.size() == 1 ? logical.children[0]->types : vector<LogicalType>()),
      output_types(logical.types), limit(logical.limit), offset(logical.offset),
      unpruned_offset(logical.unpruned_offset), warn_unordered_offset(logical.warn_unordered_offset) {
	if (logical.children.size() != 1 || logical.orders.empty() || limit > std::numeric_limits<idx_t>::max() - offset) {
		throw InternalException("Frozen TopN requires sort keys and a non-overflowing heap size");
	}
	for (auto &order : logical.orders) {
		context.InterruptCheck();
		orders.push_back(order.Copy());
	}
	if (strategy == TopNStrategy::HEAP) {
		dynamic_program = NativeDynamicFilterPlan::ForHeap(context, logical);
	}
}

NativeTopNRecipe::~NativeTopNRecipe() = default;

bool NativeTopNRecipe::HasDynamicFilter() const {
	return bool(dynamic_program);
}

void NativeTopNRecipe::ValidateSignature(const LogicalTopN &logical, const vector<LogicalType> &actual_input,
                                         bool bound) const {
	if (actual_input != input_types || logical.types != output_types || logical.limit != limit ||
	    logical.offset != offset || logical.unpruned_offset != unpruned_offset ||
	    logical.warn_unordered_offset != warn_unordered_offset || logical.orders.size() != orders.size()) {
		throw InternalException("Frozen TopN parameters or schema changed");
	}
	for (idx_t i = 0; i < orders.size(); i++) {
		auto &expected = orders[i];
		auto &actual = logical.orders[i];
		if (actual.type != expected.type || actual.null_order != expected.null_order ||
		    !actual.expression->GetReturnType().EqualsIncludingCollation(expected.expression->GetReturnType()) ||
		    (!bound && !actual.expression->Equals(*expected.expression))) {
			throw InternalException("Frozen TopN key program changed");
		}
	}
}

void NativeTopNRecipe::Bind(ClientContext &context, LogicalTopN &logical) const {
	scope.Validate(context, logical);
	if (logical.children.size() != 1) {
		throw InternalException("Frozen TopN has invalid input arity");
	}
	ValidateSignature(logical, logical.children[0]->types, false);
	if (logical.dynamic_filter) {
		throw InternalException("Frozen TopN already owns a producer");
	}
	if (dynamic_program) {
		logical.dynamic_filter = TopN::BindDynamicFilters(context, logical, *dynamic_program);
	}
}

void NativeTopNRecipe::Validate(ClientContext &context, LogicalTopN &logical) const {
	scope.Validate(context, logical);
	if (logical.children.size() != 1) {
		throw InternalException("Frozen TopN has invalid input arity");
	}
	ValidateSignature(logical, logical.children[0]->types, false);
	if (bool(logical.dynamic_filter) != bool(dynamic_program)) {
		throw InternalException("Frozen TopN producer mode changed");
	}
	if (dynamic_program) {
		TopN::ValidateDynamicFilters(context, logical, *dynamic_program, logical.dynamic_filter);
	}
}

PhysicalOperator &BuildNativeTopN(ClientContext &context, PhysicalPlanGenerator &generator, PhysicalOperator &child,
                                  vector<LogicalType> types, vector<BoundOrderByNode> orders, idx_t limit, idx_t offset,
                                  shared_ptr<DynamicFilterData> dynamic_filter, idx_t estimated_cardinality,
                                  bool warn_unordered_offset) {
	if (types != child.types || orders.empty() || limit > std::numeric_limits<idx_t>::max() - offset) {
		throw InternalException("Native TopN constructor has inconsistent schema or parameters");
	}
	if (warn_unordered_offset) {
		LogicalLimit::WarnUnorderedOffset(context);
	}
	auto &topn = generator.Make<PhysicalTopN>(context, std::move(types), std::move(orders), limit, offset,
	                                          std::move(dynamic_filter), estimated_cardinality);
	topn.children.push_back(child);
	return topn;
}

PhysicalOperator &NativeTopNRecipe::Build(ClientContext &context, PhysicalPlanGenerator &generator,
                                          LogicalTopN &logical, PhysicalOperator &child) const {
	scope.ValidateContext(context);
	if (!logical.children.empty() && logical.children.size() != 1) {
		throw InternalException("Frozen TopN has invalid input arity");
	}
	ValidateSignature(logical, child.types, true);
	if (bool(logical.dynamic_filter) != bool(dynamic_program)) {
		throw InternalException("Frozen TopN physical input schema or construction mode changed");
	}
	if (strategy == TopNStrategy::BUCKET) {
		return BuildBucketTopN(context, generator, logical, child);
	}
	return BuildNativeTopN(context, generator, child, logical.types, std::move(logical.orders), limit, offset,
	                       std::move(logical.dynamic_filter), logical.estimated_cardinality, warn_unordered_offset);
}

static void BindPartitionPrefix(ClientContext &context, const LogicalTopN &top, PhysicalOperator &child) {
	using Experiment = selfevol::AggregateExperiment;
	if (!top.limit || top.limit > 256 || top.offset > 256 - top.limit || top.orders.empty()) {
		return;
	}
	auto &first = top.orders.front();
	if (first.type != OrderType::ASCENDING || first.null_order != OrderByNullType::NULLS_LAST ||
	    first.expression->GetReturnType() != LogicalType::BIGINT) {
		return;
	}
	Experiment::RankObserver observe;
	auto bound = Experiment::RankMode::ANY;
	if (!Experiment::ActiveRank(context, observe, Experiment::RankMode::PARTITION_PREFIX, bound) ||
	    bound != Experiment::RankMode::PARTITION_PREFIX) {
		return;
	}
	for (auto &order : top.orders) {
		if (order.expression->GetExpressionClass() != ExpressionClass::BOUND_REF) {
			return;
		}
	}
	auto key = first.expression->Cast<BoundReferenceExpression>().Index();
	optional_idx rank;
	reference<PhysicalOperator> cursor(child);
	while (cursor.get().children.size() == 1) {
		auto &node = cursor.get();
		if (node.type == PhysicalOperatorType::PROJECTION) {
			auto &list = node.Cast<PhysicalProjection>().select_list;
			for (auto &expr : list) {
				if (expr->GetExpressionClass() != ExpressionClass::BOUND_REF) {
					return;
				}
			}
			if (key >= list.size() || (rank.IsValid() && rank.GetIndex() >= list.size())) {
				return;
			}
			key = list[key]->Cast<BoundReferenceExpression>().Index();
			if (rank.IsValid()) {
				rank = list[rank.GetIndex()]->Cast<BoundReferenceExpression>().Index();
			}
		} else if (node.type == PhysicalOperatorType::FILTER && !rank.IsValid()) {
			auto &expr = *node.Cast<PhysicalFilter>().expression;
			auto type = expr.GetExpressionType();
			if ((type != ExpressionType::COMPARE_LESSTHAN && type != ExpressionType::COMPARE_LESSTHANOREQUALTO) ||
			    !BoundComparisonExpression::IsComparison(expr)) {
				return;
			}
			auto &cmp = expr.Cast<BoundFunctionExpression>();
			auto &lhs = BoundComparisonExpression::Left(cmp);
			auto &rhs = BoundComparisonExpression::Right(cmp);
			if (lhs.GetExpressionClass() != ExpressionClass::BOUND_REF ||
			    rhs.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
			    rhs.GetReturnType() != LogicalType::BIGINT) {
				return;
			}
			auto &v = rhs.Cast<BoundConstantExpression>().GetValue();
			if (v.IsNull() || v.GetValue<int64_t>() < (type == ExpressionType::COMPARE_LESSTHAN ? 2 : 1)) {
				return;
			}
			rank = lhs.Cast<BoundReferenceExpression>().Index();
		} else if (node.type == PhysicalOperatorType::WINDOW) {
			auto &win = node.Cast<PhysicalWindow>();
			if (win.select_list.size() != 1 ||
			    win.select_list[0]->GetExpressionType() != ExpressionType::WINDOW_ROW_NUMBER ||
			    (rank.IsValid() && rank.GetIndex() != node.children[0].get().types.size())) {
				return;
			}
			auto &expr = win.select_list[0]->Cast<BoundWindowExpression>();
			auto &parts = expr.Partitions();
			if (parts.size() != 1 || parts[0]->GetExpressionClass() != ExpressionClass::BOUND_REF ||
			    parts[0]->Cast<BoundReferenceExpression>().Index() != key ||
			    parts[0]->GetReturnType() != LogicalType::BIGINT) {
				return;
			}
			for (auto &order : expr.OrderBy()) {
				if (order.expression->GetExpressionClass() != ExpressionClass::BOUND_REF) {
					return;
				}
			}
			win.prefix_groups = top.limit + top.offset;
			win.prefix_column = key;
			return;
		} else {
			return;
		}
		cursor = node.children[0];
	}
}

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalTopN &op) {
	D_ASSERT(op.children.size() == 1);
	auto &plan = CreatePlanRecursive(*op.children[0]);
	BindPartitionPrefix(context, op, plan);
	return BuildNativeTopN(context, *this, plan, op.types, std::move(op.orders), op.limit, op.offset,
	                       std::move(op.dynamic_filter), op.estimated_cardinality, op.warn_unordered_offset);
}
} // namespace duckdb
