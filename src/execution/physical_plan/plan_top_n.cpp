#include "duckdb/execution/operator/order/physical_top_n.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/top_n_plan.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/optimizer/native_dynamic_filter_plan.hpp"
#include "duckdb/optimizer/topn_optimizer.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include <limits>

namespace duckdb {

NativeTopNRecipe::NativeTopNRecipe(ClientContext &context, LogicalTopN &logical)
    : scope(context, logical),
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
	dynamic_program = TopN::DescribeDynamicFilters(context, logical);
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
	return BuildNativeTopN(context, generator, child, logical.types, std::move(logical.orders), limit, offset,
	                       std::move(logical.dynamic_filter), logical.estimated_cardinality, warn_unordered_offset);
}

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalTopN &op) {
	D_ASSERT(op.children.size() == 1);
	auto &plan = CreatePlanRecursive(*op.children[0]);
	return BuildNativeTopN(context, *this, plan, op.types, std::move(op.orders), op.limit, op.offset,
	                       std::move(op.dynamic_filter), op.estimated_cardinality, op.warn_unordered_offset);
}
} // namespace duckdb
