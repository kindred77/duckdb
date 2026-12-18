#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"

namespace duckdb {
namespace selfevol {

std::optional<FilterBinding> FilterBinding::Lower(const Expression &expr) {
	FilterRejection reason;
	return Lower(expr, reason);
}

std::optional<FilterBinding> FilterBinding::Lower(const Expression &expr, FilterRejection &reason) {
	reason = FilterRejection::NONE;
	auto reject = [&](FilterRejection why) {
		reason = why;
		return std::nullopt;
	};
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_CONJUNCTION ||
	    (expr.GetExpressionType() != ExpressionType::CONJUNCTION_AND &&
	     expr.GetExpressionType() != ExpressionType::CONJUNCTION_OR)) {
		return reject(FilterRejection::ROOT);
	}
	const auto &children = expr.Cast<BoundConjunctionExpression>().GetChildren();
	// Bound code growth for the experimental compiler.
	if (children.size() < 2 || children.size() > Program::MAX_TERMS) {
		return reject(FilterRejection::TERM_COUNT);
	}
	FilterBinding binding;
	ProgramBuilder builder;
	if (expr.GetExpressionType() == ExpressionType::CONJUNCTION_OR) {
		vector<IUId> args;
		for (auto &child : children) {
			if (child->GetExpressionType() != ExpressionType::COMPARE_EQUAL ||
			    !BoundComparisonExpression::IsComparison(*child)) {
				return reject(FilterRejection::COMPARISON);
			}
			auto &cmp = child->Cast<BoundFunctionExpression>();
			if (cmp.GetChildren().size() != 2) {
				return reject(FilterRejection::ARITY);
			}
			auto &left = BoundComparisonExpression::Left(cmp);
			auto &right = BoundComparisonExpression::Right(cmp);
			if (left.GetReturnType() != LogicalType::SMALLINT || right.GetReturnType() != LogicalType::SMALLINT) {
				return reject(FilterRejection::TYPE);
			}
			auto col = &left;
			auto literal = &right;
			if (col->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
				std::swap(col, literal);
			}
			if (col->GetExpressionClass() != ExpressionClass::BOUND_REF ||
			    literal->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
			    literal->Cast<BoundConstantExpression>().GetValue().IsNull()) {
				return reject(FilterRejection::OPERAND);
			}
			auto index = col->Cast<BoundReferenceExpression>().Index();
			if (args.empty()) {
				binding.columns.push_back(index);
				args.push_back(builder.LoadColumn(0, LogicalType::SMALLINT));
			} else if (index != binding.columns.front()) {
				return reject(FilterRejection::OPERAND);
			}
			auto canonical =
			    BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL, left.Copy(), right.Copy());
			if (!cmp.Equals(*canonical)) {
				return reject(FilterRejection::IMPLEMENTATION);
			}
			args.push_back(builder.LoadConstant(binding.constants.size(), LogicalType::SMALLINT));
			// The runtime transports signed SMALLINT constants as sign-extended int32 values.
			binding.constants.push_back(literal->Cast<BoundConstantExpression>().GetValue().GetValue<int16_t>());
		}
		auto result = builder.Append({SuboperatorType::SET_CONTAINS, std::move(args)});
		builder.Append({SuboperatorType::EMIT_SELECTION, {result}});
		auto program = std::move(builder).FinishFilter();
		if (!program || !program->IsSmallIntSet()) {
			return reject(FilterRejection::PROGRAM);
		}
		binding.small_int_set = true;
		binding.graph = make_shared_ptr<Program>(std::move(*program));
		return binding;
	}
	vector<IUId> column_ids;
	vector<IUId> comparisons;
	auto load = [&](const Expression &value) {
		if (value.GetExpressionClass() == ExpressionClass::BOUND_REF) {
			auto column = value.Cast<BoundReferenceExpression>().Index();
			for (idx_t slot = 0; slot < binding.columns.size(); slot++) {
				if (binding.columns[slot] == column) {
					return column_ids[slot];
				}
			}
			auto id = builder.LoadColumn(binding.columns.size(), LogicalTypeId::INTEGER);
			binding.columns.push_back(column);
			column_ids.push_back(id);
			return id;
		}
		auto id = builder.LoadConstant(binding.constants.size(), LogicalTypeId::INTEGER);
		binding.constants.push_back(value.Cast<BoundConstantExpression>().GetValue().GetValue<int32_t>());
		return id;
	};
	for (auto &child : children) {
		if (!BoundComparisonExpression::IsComparison(*child)) {
			return reject(FilterRejection::COMPARISON);
		}
		auto type = child->GetExpressionType();
		auto &cmp = child->Cast<BoundFunctionExpression>();
		if (cmp.GetChildren().size() != 2) {
			return reject(FilterRejection::ARITY);
		}
		for (auto &arg : cmp.GetChildren()) {
			if (arg->GetReturnType() != LogicalType::INTEGER) {
				return reject(FilterRejection::TYPE);
			}
			if (arg->GetExpressionClass() == ExpressionClass::BOUND_REF) {
				continue;
			}
			if (arg->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
			    arg->Cast<BoundConstantExpression>().GetValue().IsNull()) {
				return reject(FilterRejection::OPERAND);
			}
		}
		const auto &left = BoundComparisonExpression::Left(cmp);
		const auto &right = BoundComparisonExpression::Right(cmp);
		// Confirm the canonical built-in implementation and binding, not just the
		// opcode.
		auto canonical = BoundComparisonExpression::Create(type, left.Copy(), right.Copy());
		if (!cmp.Equals(*canonical)) {
			return reject(FilterRejection::IMPLEMENTATION);
		}
		auto lhs = load(left);
		auto rhs = load(right);
		comparisons.push_back(builder.Append({SuboperatorType::COMPARE, {lhs, rhs}, 0, type}));
	}
	auto result =
	    builder.Append({SuboperatorType::CONJUNCTION, std::move(comparisons), 0, ExpressionType::CONJUNCTION_AND});
	builder.Append({SuboperatorType::EMIT_SELECTION, {result}});
	auto program = std::move(builder).Finish(children.size());
	if (!program) {
		return reject(FilterRejection::PROGRAM);
	}
	binding.graph = make_shared_ptr<Program>(std::move(*program));
	return binding;
}

} // namespace selfevol
} // namespace duckdb
