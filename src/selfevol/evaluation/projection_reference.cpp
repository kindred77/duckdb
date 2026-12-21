#include "duckdb/selfevol/program/projection_program.hpp"
#include "duckdb/selfevol/evaluation/projection_reference.hpp"
#include "duckdb/selfevol/lowering/projection_lowering.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/function/scalar/compressed_materialization_utils.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

namespace duckdb {
namespace selfevol {

vector<unique_ptr<Expression>> ProjectionReference::ReferenceBands() {
	vector<unique_ptr<Expression>> result;
	for (idx_t col = 0; col < 2; col++) {
		auto type = col ? LogicalType::UHUGEINT : LogicalType::UBIGINT;
		auto labels = make_uniq<BoundCaseExpression>(LogicalType::VARCHAR);
		for (int32_t j = 0; j < 3; j++) {
			auto threshold = col ? Value::DOUBLE(j * 40.5 + 0.25) : Value::INTEGER(j * 71);
			auto op = col ? ExpressionType::COMPARE_LESSTHAN
			          : j ? ExpressionType::COMPARE_LESSTHANOREQUALTO
			              : ExpressionType::COMPARE_EQUAL;
			auto cmp = BoundComparisonExpression::Create(op, make_uniq<BoundReferenceExpression>(threshold.type(), col),
			                                             make_uniq<BoundConstantExpression>(threshold));
			labels->CaseChecksMutable().push_back({std::move(cmp), make_uniq<BoundConstantExpression>(Value(
			                                                           (col ? "bracket_" : "unit_") + to_string(j)))});
		}
		labels->ElseMutable() = make_uniq<BoundConstantExpression>(Value("outside"));
		vector<unique_ptr<Expression>> args;
		args.push_back(std::move(labels));
		BoundScalarFunction pack(CMStringCompressFun::GetFunction(type));
		pack.SetReturnType(type);
		result.push_back(make_uniq<BoundFunctionExpression>(std::move(pack), std::move(args), nullptr));
	}
	return result;
}
unique_ptr<Expression> ProjectionReference::ReferenceExpression(ClientContext &context, const Program &graph) {
	vector<unique_ptr<Expression>> args;
	vector<unique_ptr<Expression>> expressions;
	auto kind = ProjectionPrograms::Classify(graph);
	if (kind == ProjectionKind::TEXT_EQUAL) {
		expressions.push_back(BoundComparisonExpression::Create(
		    ExpressionType::COMPARE_EQUAL, make_uniq<BoundReferenceExpression>(LogicalType::VARCHAR, 0),
		    make_uniq<BoundConstantExpression>(Value("amber"))));
	} else if (kind == ProjectionKind::WIDE_PRODUCT) {
		args.push_back(make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0));
		args.push_back(make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 1));
		auto left = BoundCastExpression::AddCastToType(
		    context, BindBuiltinScalarExpression(context, "*", std::move(args)), LogicalType::HUGEINT);
		vector<unique_ptr<Expression>> rhs;
		rhs.push_back(make_uniq<BoundReferenceExpression>(LogicalType::HUGEINT, 2));
		rhs.push_back(make_uniq<BoundConstantExpression>(Value::HUGEINT(hugeint_t(5))));
		auto right = BindBuiltinScalarExpression(context, "*", std::move(rhs));
		expressions.push_back(
		    BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHAN, std::move(left), std::move(right)));
	} else if (kind == ProjectionKind::PACKED_BANDS || kind == ProjectionKind::DOUBLE_BANDS ||
	           kind == ProjectionKind::DATE_BANDS) {
		const bool floating = kind == ProjectionKind::DOUBLE_BANDS;
		const bool date = kind == ProjectionKind::DATE_BANDS;
		const auto count = NumericCast<int64_t>(graph.GetRegion().constant_count / 2);
		auto labels = make_uniq<BoundCaseExpression>(LogicalType::VARCHAR);
		for (int64_t j = 0; j < count; j++) {
			auto threshold = date       ? Value::DATE(date_t(int32_t(j * 5000 - 5000)))
			                 : floating ? Value::DOUBLE(double(j) * 400 - 399.5)
			                            : Value::BIGINT(j * 400 - 600);
			auto cmp = BoundComparisonExpression::Create((floating || date) ? ExpressionType::COMPARE_LESSTHAN
			                                                                : ExpressionType::COMPARE_LESSTHANOREQUALTO,
			                                             make_uniq<BoundReferenceExpression>(threshold.type(), 0),
			                                             make_uniq<BoundConstantExpression>(threshold));
			labels->CaseChecksMutable().push_back(
			    {std::move(cmp), make_uniq<BoundConstantExpression>(Value("bucket_set_" + to_string(j)))});
		}
		labels->ElseMutable() = make_uniq<BoundConstantExpression>(Value("outside"));
		args.push_back(std::move(labels));
		BoundScalarFunction pack(CMStringCompressFun::GetFunction(LogicalType::UHUGEINT));
		pack.SetReturnType(LogicalType::UHUGEINT);
		expressions.push_back(make_uniq<BoundFunctionExpression>(std::move(pack), std::move(args), nullptr));
	} else if (kind == ProjectionKind::MONTH || kind == ProjectionKind::QUARTER) {
		args.push_back(make_uniq<BoundConstantExpression>(Value(kind == ProjectionKind::MONTH ? "month" : "quarter")));
		args.push_back(make_uniq<BoundReferenceExpression>(LogicalType::DATE, 0));
		expressions.push_back(BindBuiltinScalarExpression(context, "date_trunc", std::move(args)));
	} else if (kind == ProjectionKind::DAY_OF_WEEK) {
		args.push_back(make_uniq<BoundReferenceExpression>(LogicalType::DATE, 0));
		expressions.push_back(BindBuiltinScalarExpression(context, "dayofweek", std::move(args)));
	} else if (kind == ProjectionKind::WIDEN) {
		expressions.push_back(BoundCastExpression::AddCastToType(
		    context, make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0), LogicalType::BIGINT));
	} else if (kind == ProjectionKind::DATE_DIFFERENCE) {
		args.push_back(make_uniq<BoundReferenceExpression>(LogicalType::DATE, 0));
		args.push_back(make_uniq<BoundReferenceExpression>(LogicalType::DATE, 1));
		expressions.push_back(BindBuiltinScalarExpression(context, "-", std::move(args)));
	} else if (kind == ProjectionKind::PRODUCT) {
		auto left = make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0);
		args.push_back(BoundCastExpression::AddCastToType(context, std::move(left), LogicalType::DOUBLE));
		args.push_back(make_uniq<BoundReferenceExpression>(LogicalType::DOUBLE, 1));
		expressions.push_back(BindBuiltinScalarExpression(context, "*", std::move(args)));
	} else {
		return nullptr;
	}
	auto binding = ProjectionLowering::Describe(context, expressions);
	if (!binding || !binding->Graph().Matches(graph)) {
		return nullptr;
	}
	return std::move(expressions.front());
}

} // namespace selfevol
} // namespace duckdb
