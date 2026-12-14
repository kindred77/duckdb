#include "duckdb/execution/operator/filter/physical_top_key_filter.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/top_key_plan.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/optimizer/native_dynamic_filter_plan.hpp"
#include "duckdb/optimizer/topn_optimizer.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/operator/logical_top_key_filter.hpp"

namespace duckdb {
NativeTopKeyRecipe::NativeTopKeyRecipe(ClientContext &context, LogicalTopKeyFilter &logical, bool dynamic_candidate)
    : scope(context, logical),
      input_types(logical.children.size() == 1 ? logical.children[0]->types : vector<LogicalType>()),
      output_types(logical.types), limit(logical.limit) {
	if (logical.children.size() != 1 || logical.orders.empty() || !limit) {
		throw InternalException("Frozen TopKey requires valid parameters");
	}
	for (auto &order : logical.orders) {
		context.InterruptCheck();
		orders.push_back(order.Copy());
	}
	if (dynamic_candidate && logical.orders[0].expression->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		auto &first = logical.orders[0];
		auto &key = first.expression->Cast<BoundColumnRefExpression>();
		const auto comparison = first.type == OrderType::ASCENDING ? ExpressionType::COMPARE_LESSTHANOREQUALTO
		                                                           : ExpressionType::COMPARE_GREATERTHANOREQUALTO;
		dynamic_program =
		    TopN::DescribeDynamicFilterIntoScans(context, *logical.children[0], key.Binding(), key.GetReturnType(),
		                                         first.null_order == OrderByNullType::NULLS_FIRST, comparison);
	}
}

NativeTopKeyRecipe::~NativeTopKeyRecipe() = default;

bool NativeTopKeyRecipe::HasDynamicFilter() const {
	return bool(dynamic_program);
}

void NativeTopKeyRecipe::ValidateSignature(const LogicalTopKeyFilter &logical, const vector<LogicalType> &actual_input,
                                           bool bound) const {
	if (actual_input != input_types || logical.types != output_types || logical.limit != limit ||
	    logical.orders.size() != orders.size()) {
		throw InternalException("Frozen TopKey parameters or schema changed");
	}
	for (idx_t i = 0; i < orders.size(); i++) {
		auto &expected = orders[i];
		auto &actual = logical.orders[i];
		if (actual.type != expected.type || actual.null_order != expected.null_order ||
		    !actual.expression->GetReturnType().EqualsIncludingCollation(expected.expression->GetReturnType()) ||
		    (!bound && !actual.expression->Equals(*expected.expression))) {
			throw InternalException("Frozen TopKey key program changed");
		}
	}
}

void NativeTopKeyRecipe::Bind(ClientContext &context, LogicalTopKeyFilter &logical) const {
	scope.Validate(context, logical);
	if (logical.children.size() != 1) {
		throw InternalException("Frozen TopKey has invalid input arity");
	}
	ValidateSignature(logical, logical.children[0]->types, false);
	if (logical.dynamic_filter) {
		throw InternalException("Frozen TopKey already owns a producer");
	}
	if (dynamic_program) {
		logical.dynamic_filter = TopN::BindDynamicFilterIntoScans(context, *logical.children[0], *dynamic_program);
	}
}

void NativeTopKeyRecipe::Validate(ClientContext &context, const LogicalTopKeyFilter &logical) const {
	scope.Validate(context, logical);
	if (logical.children.size() != 1) {
		throw InternalException("Frozen TopKey has invalid input arity");
	}
	ValidateSignature(logical, logical.children[0]->types, false);

	if (bool(logical.dynamic_filter) != bool(dynamic_program)) {
		throw InternalException("Frozen TopKey producer mode changed");
	}
	if (dynamic_program) {
		TopN::ValidateDynamicFilterBinding(context, *logical.children[0], *dynamic_program, logical.dynamic_filter);
	}
}

PhysicalOperator &BuildNativeTopKeyFilter(ClientContext &context, PhysicalPlanGenerator &generator,
                                          PhysicalOperator &child, vector<LogicalType> types,
                                          vector<BoundOrderByNode> orders, idx_t limit,
                                          shared_ptr<DynamicFilterData> dynamic_filter, idx_t estimated_cardinality) {
	if (types != child.types || orders.empty() || !limit) {
		throw InternalException("Native TopKey constructor has inconsistent schema or parameters");
	}
	auto &filter = generator.Make<PhysicalTopKeyFilter>(context, std::move(types), std::move(orders), limit,
	                                                    std::move(dynamic_filter), estimated_cardinality);
	filter.children.push_back(child);
	return filter;
}

PhysicalOperator &NativeTopKeyRecipe::Build(ClientContext &context, PhysicalPlanGenerator &generator,
                                            LogicalTopKeyFilter &logical, PhysicalOperator &child) const {
	scope.ValidateContext(context);
	if (!logical.children.empty() && logical.children.size() != 1) {
		throw InternalException("Frozen TopKey has invalid input arity");
	}
	ValidateSignature(logical, child.types, true);
	if (bool(logical.dynamic_filter) != bool(dynamic_program)) {
		throw InternalException("Frozen TopKey construction mode changed");
	}
	return BuildNativeTopKeyFilter(context, generator, child, logical.types, std::move(logical.orders), limit,
	                               std::move(logical.dynamic_filter), logical.estimated_cardinality);
}

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalTopKeyFilter &op) {
	D_ASSERT(op.children.size() == 1);
	auto &plan = CreatePlanRecursive(*op.children[0]);
	return BuildNativeTopKeyFilter(context, *this, plan, op.types, std::move(op.orders), op.limit,
	                               std::move(op.dynamic_filter), op.estimated_cardinality);
}

} // namespace duckdb
