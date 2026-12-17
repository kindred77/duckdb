#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"

namespace duckdb {
namespace selfevol {

idx_t FilterProgram::AddInput(const Expression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_REF) {
		auto column = expr.Cast<BoundReferenceExpression>().Index();
		for (idx_t i = 0; i < inputs.size(); i++) {
			if (!inputs[i].constant && columns[inputs[i].slot] == column) {
				return i;
			}
		}
		inputs.push_back({false, columns.size()});
		columns.push_back(column);
	} else {
		inputs.push_back({true, constants.size()});
		constants.push_back(expr.Cast<BoundConstantExpression>().GetValue().GetValue<int32_t>());
	}
	return inputs.size() - 1;
}

std::optional<FilterProgram> FilterProgram::Lower(const Expression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_CONJUNCTION ||
	    expr.GetExpressionType() != ExpressionType::CONJUNCTION_AND) {
		return std::nullopt;
	}
	const auto &children = expr.Cast<BoundConjunctionExpression>().GetChildren();
	// Bound code growth for the experimental compiler.
	if (children.size() < 2 || children.size() > 32) {
		return std::nullopt;
	}
	FilterProgram program;
	for (auto &child : children) {
		if (!BoundComparisonExpression::IsComparison(*child)) {
			return std::nullopt;
		}
		auto type = child->GetExpressionType();
		switch (type) {
		case ExpressionType::COMPARE_EQUAL:
		case ExpressionType::COMPARE_LESSTHAN:
		case ExpressionType::COMPARE_GREATERTHAN:
		case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
			break;
		default:
			return std::nullopt;
		}
		auto &cmp = child->Cast<BoundFunctionExpression>();
		if (cmp.GetChildren().size() != 2) {
			return std::nullopt;
		}
		for (auto &arg : cmp.GetChildren()) {
			if (arg->GetReturnType() != LogicalType::INTEGER) {
				return std::nullopt;
			}
			if (arg->GetExpressionClass() == ExpressionClass::BOUND_REF) {
				continue;
			}
			if (arg->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
			    arg->Cast<BoundConstantExpression>().GetValue().IsNull()) {
				return std::nullopt;
			}
		}
		const auto &left = BoundComparisonExpression::Left(cmp);
		const auto &right = BoundComparisonExpression::Right(cmp);
		// Confirm the canonical built-in implementation and binding, not just the
		// opcode.
		auto canonical = BoundComparisonExpression::Create(type, left.Copy(), right.Copy());
		if (!cmp.Equals(*canonical)) {
			return std::nullopt;
		}
		program.terms.push_back({type, program.AddInput(left), program.AddInput(right)});
	}
	if (program.columns.empty()) {
		return std::nullopt;
	}
	return program;
}

} // namespace selfevol
} // namespace duckdb
