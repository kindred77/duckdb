#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"

namespace duckdb {
namespace selfevol {

std::optional<FilterBinding> FilterBinding::Lower(const Expression &expr) {
	FilterRejection reason;
	return Lower(expr, reason);
}

namespace {
struct BigIntPredicateBuilder {
	ProgramBuilder builder;
	vector<idx_t> columns;
	vector<int64_t> constants;
	idx_t terms = 0;

	bool Column(const Expression &expr) {
		if (expr.GetExpressionClass() != ExpressionClass::BOUND_REF || expr.GetReturnType() != LogicalType::BIGINT) {
			return false;
		}
		auto index = expr.Cast<BoundReferenceExpression>().Index();
		if (columns.empty()) {
			columns.push_back(index);
			builder.LoadColumn(0, LogicalType::BIGINT);
		}
		return columns[0] == index;
	}

	std::optional<IUId> Lower(const Expression &expr) {
		if (expr.GetReturnType() != LogicalType::BOOLEAN || ++terms > Program::MAX_TERMS) {
			return std::nullopt;
		}
		auto op = expr.GetExpressionType();
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION) {
			auto &args = expr.Cast<BoundConjunctionExpression>().GetChildren();
			if (args.size() < 2 || args.size() > Program::MAX_TERMS ||
			    (op != ExpressionType::CONJUNCTION_AND && op != ExpressionType::CONJUNCTION_OR)) {
				return std::nullopt;
			}
			// Binary nodes keep the worker request bounded even for n-ary SQL terms.
			terms += args.size() - 2;
			auto result = Lower(*args[0]);
			for (idx_t i = 1; result && i < args.size(); i++) {
				auto next = Lower(*args[i]);
				if (!next) {
					return std::nullopt;
				}
				result = builder.Append({SuboperatorType::CONJUNCTION, {*result, *next}, 0, op});
			}
			return result;
		}
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_OPERATOR &&
		    (op == ExpressionType::OPERATOR_IS_NULL || op == ExpressionType::OPERATOR_IS_NOT_NULL)) {
			auto &args = expr.Cast<BoundOperatorExpression>().GetChildren();
			if (args.size() != 1 || !Column(*args[0])) {
				return std::nullopt;
			}
			auto kind =
			    op == ExpressionType::OPERATOR_IS_NULL ? SuboperatorType::IS_NULL : SuboperatorType::IS_NOT_NULL;
			return builder.Append({kind, {{0}}});
		}
		if (!BoundComparisonExpression::IsComparison(expr)) {
			return std::nullopt;
		}
		auto &cmp = expr.Cast<BoundFunctionExpression>();
		auto &args = cmp.GetChildren();
		if (args.size() != 2 || !Column(*args[0]) || args[1]->GetReturnType() != LogicalType::BIGINT ||
		    args[1]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			return std::nullopt;
		}
		auto &value = args[1]->Cast<BoundConstantExpression>().GetValue();
		if (value.IsNull() || !cmp.Equals(*BoundComparisonExpression::Create(op, args[0]->Copy(), args[1]->Copy()))) {
			return std::nullopt;
		}
		auto id = builder.LoadConstant(constants.size(), LogicalType::BIGINT);
		constants.push_back(value.GetValue<int64_t>());
		return builder.Append({SuboperatorType::COMPARE, {{0}, id}, 0, op});
	}
};
} // namespace

std::optional<FilterBinding> FilterBinding::Lower(const Expression &expr, FilterRejection &reason) {
	auto fixed = LowerFixed(expr, reason);
	if (fixed) {
		return fixed;
	}
	BigIntPredicateBuilder predicate;
	auto result = predicate.Lower(expr);
	if (!result) {
		return std::nullopt;
	}
	predicate.builder.Append({SuboperatorType::EMIT_SELECTION, {*result}});
	auto program = std::move(predicate.builder).FinishFilter();
	if (!program || !program->IsBigIntPredicate()) {
		return std::nullopt;
	}
	FilterBinding binding;
	binding.graph = make_shared_ptr<Program>(std::move(*program));
	binding.columns = std::move(predicate.columns);
	binding.bigint_keys = std::move(predicate.constants);
	reason = FilterRejection::NONE;
	return binding;
}

std::optional<FilterBinding> FilterBinding::LowerFixed(const Expression &expr, FilterRejection &reason) {
	reason = FilterRejection::NONE;
	auto reject = [&](FilterRejection why) {
		reason = why;
		return std::nullopt;
	};
	if (BoundComparisonExpression::IsComparison(expr)) {
		auto &cmp = expr.Cast<BoundFunctionExpression>();
		if (cmp.GetChildren().size() != 2) {
			return reject(FilterRejection::ARITY);
		}
		auto &left = BoundComparisonExpression::Left(cmp);
		auto &right = BoundComparisonExpression::Right(cmp);
		if (!BoundCastExpression::IsCast(left)) {
			return reject(FilterRejection::ROOT);
		}
		auto &cast = left.Cast<BoundFunctionExpression>();
		if (!BoundCastExpression::HasValidBindData(cast) || BoundCastExpression::IsTryCast(cast)) {
			return reject(FilterRejection::IMPLEMENTATION);
		}
		auto &source = BoundCastExpression::Child(cast);
		if (source.GetReturnType() != LogicalType::BIGINT || left.GetReturnType() != LogicalType::INTEGER ||
		    right.GetReturnType() != LogicalType::INTEGER) {
			return reject(FilterRejection::TYPE);
		}
		if (source.GetExpressionClass() != ExpressionClass::BOUND_REF ||
		    right.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
		    right.Cast<BoundConstantExpression>().GetValue().IsNull()) {
			return reject(FilterRejection::OPERAND);
		}
		// Match the default cast function itself. Matching statistics callbacks alone is insufficient.
		CastFunctionSet defaults;
		auto request = GetCastFunctionInput::Default();
		auto builtin = defaults.GetCastFunction(LogicalType::BIGINT, LogicalType::INTEGER, request);
		auto &actual = BoundCastExpression::GetBoundCast(cast);
		if (!actual.Equals(builtin) && actual.HasSameStatisticsCallback(builtin)) {
			// Statistics propagation can replace the default checked loop with its range-proven variant.
			// Reconstruct that function on a private descriptor only. Generated code always checks every value.
			auto stats = NumericStats::CreateEmpty(LogicalType::BIGINT);
			NumericStats::SetMin(stats, Value::BIGINT(INT32_MIN));
			NumericStats::SetMax(stats, Value::BIGINT(INT32_MAX));
			builtin.PropagateStatistics(LogicalType::BIGINT, LogicalType::INTEGER, stats);
		}
		if (actual.GetCastData() || actual.HasInitLocalState() || !actual.Equals(builtin)) {
			return reject(FilterRejection::IMPLEMENTATION);
		}
		auto canonical = BoundCastExpression::Create(source.Copy(), LogicalType::INTEGER, std::move(builtin));
		auto op = expr.GetExpressionType();
		if (!cmp.Equals(*BoundComparisonExpression::Create(op, std::move(canonical), right.Copy()))) {
			return reject(FilterRejection::IMPLEMENTATION);
		}
		ProgramBuilder checked;
		auto col = checked.LoadColumn(0, LogicalType::BIGINT);
		auto converted = checked.Append({SuboperatorType::CHECKED_INT32_CAST, {col}});
		auto literal = checked.LoadConstant(0, LogicalType::INTEGER);
		auto result = checked.Append({SuboperatorType::COMPARE, {converted, literal}, 0, op});
		checked.Append({SuboperatorType::EMIT_SELECTION, {result}});
		auto graph = std::move(checked).FinishFilter();
		if (!graph || !graph->IsCheckedCastComparison()) {
			return reject(FilterRejection::PROGRAM);
		}
		FilterBinding bound;
		bound.columns.push_back(source.Cast<BoundReferenceExpression>().Index());
		bound.constants.push_back(right.Cast<BoundConstantExpression>().GetValue().GetValue<int32_t>());
		bound.graph = make_shared_ptr<Program>(std::move(*graph));
		return bound;
	}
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
			auto &type = left.GetReturnType();
			if ((type != LogicalType::BIGINT && type != LogicalType::SMALLINT) || right.GetReturnType() != type ||
			    (!args.empty() && binding.set_type != type.id())) {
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
				binding.set_type = type.id();
				args.push_back(builder.LoadColumn(0, type.id()));
			} else if (index != binding.columns.front()) {
				return reject(FilterRejection::OPERAND);
			}
			auto canonical =
			    BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL, left.Copy(), right.Copy());
			if (!cmp.Equals(*canonical)) {
				return reject(FilterRejection::IMPLEMENTATION);
			}
			args.push_back(builder.LoadConstant(args.size() - 1, type.id()));
			auto &key = literal->Cast<BoundConstantExpression>().GetValue();
			if (binding.IsBigIntSet()) {
				binding.bigint_keys.push_back(key.GetValue<int64_t>());
			} else {
				binding.constants.push_back(key.GetValue<int16_t>());
			}
		}
		auto result = builder.Append({SuboperatorType::SET_CONTAINS, std::move(args)});
		builder.Append({SuboperatorType::EMIT_SELECTION, {result}});
		auto program = std::move(builder).FinishFilter();
		if (!program || !program->IsIntegerSet(binding.set_type)) {
			return reject(FilterRejection::PROGRAM);
		}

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
