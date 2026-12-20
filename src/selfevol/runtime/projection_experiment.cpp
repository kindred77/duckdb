#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"
#include "duckdb/execution/operator/scan/physical_column_data_scan.hpp"
#include "duckdb/common/operator/multiply.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/common/operator/add.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/common/operator/numeric_binary_operators.hpp"
#include "duckdb/common/operator/subtract.hpp"
#include "duckdb/common/enums/date_part_specifier.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/function/scalar/compressed_materialization_utils.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/selfevol/runtime/nullable_input.hpp"
#include "duckdb/selfevol/program/numeric_cast.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

namespace duckdb {
namespace selfevol {
namespace {
constexpr const char *PROJECTION_KEY = "selfevol.experimental_projection.v1";
const char PROJECTION_TAG = 0;
class ProjectionExperimentState final : public ClientContextState {
public:
	explicit ProjectionExperimentState(shared_ptr<const ProjectionKernel> code_p) : code(std::move(code_p)) {
	}
	const void *GetStateTag() const override {
		return &PROJECTION_TAG;
	}
	shared_ptr<const ProjectionKernel> code;
	FusionMode mode = FusionMode::OFF;
};

//! Check the actual implementation in the host binary, never a SQL spelling or alias.
bool BindCast(const Expression &expr, const LogicalType &source, const LogicalType &target, vector<idx_t> &slots) {
	if (expr.GetReturnType() != target || !BoundCastExpression::IsCast(expr)) {
		return false;
	}
	auto &cast = expr.Cast<BoundFunctionExpression>();
	if (!BoundCastExpression::HasValidBindData(cast) || BoundCastExpression::IsTryCast(cast)) {
		return false;
	}
	auto &left = BoundCastExpression::Child(cast);
	if (left.GetExpressionClass() != ExpressionClass::BOUND_REF || left.GetReturnType() != source) {
		return false;
	}
	auto canonical = CanonicalNumericCast(cast, left, target);
	if (canonical && CMUtils::GetExpressionType(cast) == CMExpressionType::CAST) {
		CMUtils::MarkCast(canonical->Cast<BoundFunctionExpression>());
	}
	if (!canonical || !cast.Equals(*canonical)) {
		return false;
	}
	slots = {left.Cast<BoundReferenceExpression>().Index()};
	return true;
}

bool BindDifference(const Expression &expr, vector<idx_t> &slots) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION || expr.GetReturnType() != LogicalType::BIGINT) {
		return false;
	}
	auto &fn = expr.Cast<BoundFunctionExpression>();
	auto &args = fn.GetChildren();
	if (fn.BindInfo() || args.size() != 2) {
		return false;
	}
	using Callback = void (*)(DataChunk &, ExpressionState &, Vector &);
	auto callback = fn.Function().GetFunctionCallback();
	auto target = callback.target<Callback>();
	if (!target || *target != &ScalarFunction::BinaryFunction<date_t, date_t, int64_t, SubtractOperator>) {
		return false;
	}
	for (auto &arg : args) {
		if (arg->GetExpressionClass() != ExpressionClass::BOUND_REF || arg->GetReturnType() != LogicalType::DATE) {
			return false;
		}
	}
	slots = {args[0]->Cast<BoundReferenceExpression>().Index(), args[1]->Cast<BoundReferenceExpression>().Index()};
	return true;
}

bool BindProduct(const Expression &expr, vector<idx_t> &slots) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION || expr.GetReturnType() != LogicalType::DOUBLE) {
		return false;
	}
	auto &fn = expr.Cast<BoundFunctionExpression>();
	auto &args = fn.GetChildren();
	if (fn.BindInfo() || args.size() != 2 || args[0]->GetReturnType() != LogicalType::DOUBLE ||
	    args[1]->GetReturnType() != LogicalType::DOUBLE || !BoundCastExpression::IsCast(*args[0]) ||
	    args[1]->GetExpressionClass() != ExpressionClass::BOUND_REF) {
		return false;
	}
	using Callback = void (*)(DataChunk &, ExpressionState &, Vector &);
	auto callback = fn.Function().GetFunctionCallback();
	auto target = callback.target<Callback>();
	if (!target || *target != &ScalarFunction::BinaryFunction<double, double, double, MultiplyOperator>) {
		return false;
	}
	if (!BindCast(*args[0], LogicalType::BIGINT, LogicalType::DOUBLE, slots)) {
		return false;
	}
	slots.push_back(args[1]->Cast<BoundReferenceExpression>().Index());
	return true;
}

bool BindTrunc(ClientContext &context, const Expression &expr, vector<idx_t> &slots, DatePartSpecifier expected_part) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION ||
	    expr.GetReturnType() != LogicalType::TIMESTAMP) {
		return false;
	}
	auto &fn = expr.Cast<BoundFunctionExpression>();
	auto &args = fn.GetChildren();
	if (fn.BindInfo() || args.size() != 2 || fn.Function().GetName() != "date_trunc" ||
	    args[0]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
	    args[0]->GetReturnType() != LogicalType::VARCHAR ||
	    args[1]->GetExpressionClass() != ExpressionClass::BOUND_REF || args[1]->GetReturnType() != LogicalType::DATE) {
		return false;
	}
	auto &unit = args[0]->Cast<BoundConstantExpression>().GetValue();
	DatePartSpecifier part;
	if (unit.IsNull() || !TryGetDatePartSpecifier(unit.GetValue<string>(), part) || part != expected_part) {
		return false;
	}
	// The original definition and the currently bound callback must both match the system overload.
	auto builtin = GetBuiltinScalarFunction(context, "date_trunc", {LogicalType::VARCHAR, LogicalType::DATE});
	using Callback = void (*)(DataChunk &, ExpressionState &, Vector &);
	auto actual = fn.Function().GetFunctionCallback();
	auto expected = builtin->GetFunctionCallback();
	auto a = actual.target<Callback>();
	auto b = expected.target<Callback>();
	if (fn.Function().GetDefinition() != builtin || !a || !b || *a != *b) {
		return false;
	}
	slots = {args[1]->Cast<BoundReferenceExpression>().Index()};
	return true;
}

// Preserve binding and physical slots separately from the reusable computation.
struct ProjectionLowering {
	ClientContext &context;
	ProjectionBinding &binding;
	ProgramBuilder builder;
	idx_t remaining = Program::MAX_TERMS;
	bool literal_tuple = false;

	static bool SupportedType(const LogicalType &type) {
		switch (type.id()) {
		case LogicalTypeId::BOOLEAN:
		case LogicalTypeId::TINYINT:
		case LogicalTypeId::SMALLINT:
		case LogicalTypeId::HUGEINT:
		case LogicalTypeId::UHUGEINT:
		case LogicalTypeId::USMALLINT:
		case LogicalTypeId::UTINYINT:
		case LogicalTypeId::UINTEGER:
		case LogicalTypeId::UBIGINT:
		case LogicalTypeId::FLOAT:
		case LogicalTypeId::VARCHAR:
		case LogicalTypeId::INTEGER:
		case LogicalTypeId::BIGINT:
		case LogicalTypeId::DATE:
		case LogicalTypeId::DOUBLE:
		case LogicalTypeId::TIMESTAMP:
			return type == LogicalType(type.id());
		case LogicalTypeId::DECIMAL:
			return DecimalType::GetWidth(type) <= 18;
		default:
			return false;
		}
	}
	IUId Append(Suboperator op, const LogicalType &type) {
		if (type.id() == LogicalTypeId::DECIMAL && op.kind != SuboperatorType::CASE_WHEN) {
			op.width = NumericCast<uint8_t>(DecimalType::GetWidth(type));
			op.scale = NumericCast<uint8_t>(DecimalType::GetScale(type));
		}
		return builder.Intern(std::move(op));
	}

	// Compress literal arms once with the canonical host function, preserving CASE order and NULL semantics.
	std::optional<IUId> CompressedCase(const BoundFunctionExpression &fn, const BoundCaseExpression &c) {
		if (c.Operand() || c.CaseChecks().empty() || c.CaseChecks().size() > remaining) {
			return std::nullopt;
		}
		auto label = [&](const Expression &arm) -> std::optional<IUId> {
			if (arm.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
			    arm.GetReturnType() != LogicalType::VARCHAR) {
				return std::nullopt;
			}
			auto &text = arm.Cast<BoundConstantExpression>().GetValue();
			if (text.IsNull() || StringValue::Get(text).size() >= GetTypeIdSize(fn.GetReturnType().InternalType())) {
				return std::nullopt;
			}
			auto packed = fn.Copy();
			packed->Cast<BoundFunctionExpression>().GetChildrenMutable()[0] = arm.Copy();
			auto value = ExpressionExecutor::EvaluateScalar(context, *packed);
			return Lower(BoundConstantExpression(std::move(value)));
		};
		vector<std::pair<IUId, IUId>> cases;
		for (auto &check : c.CaseChecks()) {
			auto &test = *check.when_expr;
			unique_ptr<Expression> inclusive;
			if (test.GetExpressionType() == ExpressionType::COMPARE_LESSTHAN &&
			    BoundComparisonExpression::IsComparison(test)) {
				auto &cmp = test.Cast<BoundFunctionExpression>();
				auto &lhs = BoundComparisonExpression::Left(cmp);
				auto &rhs = BoundComparisonExpression::Right(cmp);
				if (lhs.GetReturnType() == LogicalType::BIGINT && rhs.GetReturnType() == LogicalType::BIGINT &&
				    rhs.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT &&
				    cmp.Equals(*BoundComparisonExpression::Create(test.GetExpressionType(), lhs.Copy(), rhs.Copy()))) {
					auto &key = rhs.Cast<BoundConstantExpression>().GetValue();
					if (!key.IsNull() && key.GetValueUnsafe<int64_t>() > INT64_MIN) {
						inclusive = BoundComparisonExpression::Create(
						    ExpressionType::COMPARE_LESSTHANOREQUALTO, lhs.Copy(),
						    make_uniq<BoundConstantExpression>(Value::BIGINT(key.GetValueUnsafe<int64_t>() - 1)));
					}
				}
			}
			auto when = Lower(inclusive ? *inclusive : test);
			auto then = label(*check.then_expr);
			if (!when || !then) {
				return std::nullopt;
			}
			cases.emplace_back(*when, *then);
		}
		auto value = label(c.Else());
		if (!value) {
			return std::nullopt;
		}
		for (auto it = cases.rbegin(); it != cases.rend(); ++it) {
			value = builder.Intern({SuboperatorType::CASE_WHEN, {it->first, it->second, *value}});
		}
		return value;
	}
	std::optional<IUId> Lower(const Expression &expr) {
		auto &type = expr.GetReturnType();
		if (!remaining || !SupportedType(type)) {
			return std::nullopt;
		}
		--remaining;
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_REF) {
			auto column = expr.Cast<BoundReferenceExpression>().Index();
			idx_t slot = 0;
			while (slot < binding.slots.size() && binding.slots[slot] != column) {
				slot++;
			}
			if (slot == binding.slots.size()) {
				binding.slots.push_back(column);
			}
			return Append({SuboperatorType::LOAD_COLUMN, {}, slot, ExpressionType::INVALID, type.id()}, type);
		}
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			auto &literal = expr.Cast<BoundConstantExpression>().GetValue();
			if (type == LogicalType::UHUGEINT && literal.IsNull()) {
				return std::nullopt;
			}
			if (!literal_tuple && type == LogicalType::VARCHAR && !literal.IsNull() &&
			    StringValue::Get(literal).size() > 7) {
				return std::nullopt;
			}
			if (IsRegionInteger(type.id()) || type == LogicalType::DATE || type == LogicalType::BOOLEAN ||
			    type == LogicalType::VARCHAR) {
				for (idx_t j = 0; j < binding.constants.size(); j++) {
					if (binding.constants[j].type() == type && Value::NotDistinctFrom(literal, binding.constants[j])) {
						return Append({SuboperatorType::LOAD_CONSTANT, {}, j, ExpressionType::INVALID, type.id()},
						              type);
					}
				}
			}
			binding.constants.push_back(literal);
			return Append(
			    {SuboperatorType::LOAD_CONSTANT, {}, binding.constants.size() - 1, ExpressionType::INVALID, type.id()},
			    type);
		}
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_CASE) {
			auto &c = expr.Cast<BoundCaseExpression>();
			if (c.Operand() || c.CaseChecks().empty() || c.CaseChecks().size() > remaining) {
				return std::nullopt;
			}
			vector<std::pair<IUId, IUId>> cases;
			for (auto &check : c.CaseChecks()) {
				auto when = Lower(*check.when_expr);
				auto then = Lower(*check.then_expr);
				if (!when || !then) {
					return std::nullopt;
				}
				cases.emplace_back(*when, *then);
			}
			auto value = Lower(c.Else());
			if (!value) {
				return std::nullopt;
			}
			for (auto it = cases.rbegin(); it != cases.rend(); ++it) {
				value = builder.Intern({SuboperatorType::CASE_WHEN, {it->first, it->second, *value}});
			}
			return value;
		}
		auto op = expr.GetExpressionType();
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION) {
			auto &args = expr.Cast<BoundConjunctionExpression>().GetChildren();
			if (args.size() < 2 || args.size() > remaining) {
				return std::nullopt;
			}
			auto value = Lower(*args.front());
			for (idx_t i = 1; value && i < args.size(); i++) {
				auto right = Lower(*args[i]);
				if (!right) {
					return std::nullopt;
				}
				value = builder.Intern({SuboperatorType::CONJUNCTION, {*value, *right}, 0, op});
			}
			return value;
		}
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_OPERATOR &&
		    (op == ExpressionType::COMPARE_IN || op == ExpressionType::COMPARE_NOT_IN)) {
			auto &args = expr.Cast<BoundOperatorExpression>().GetChildren();
			if (args.size() < 2 || args.size() > remaining) {
				return std::nullopt;
			}
			auto key = Lower(*args[0]);
			if (!key) {
				return std::nullopt;
			}
			std::optional<IUId> match;
			for (idx_t i = 1; i < args.size(); i++) {
				if (args[i]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
					return std::nullopt;
				}
				auto item = Lower(*args[i]);
				if (!item) {
					return std::nullopt;
				}
				auto equal =
				    builder.Intern({SuboperatorType::COMPARE, {*key, *item}, 0, ExpressionType::COMPARE_EQUAL});
				match = match ? builder.Intern(
				                    {SuboperatorType::CONJUNCTION, {*match, equal}, 0, ExpressionType::CONJUNCTION_OR})
				              : equal;
			}
			if (op == ExpressionType::COMPARE_NOT_IN) {
				return builder.Intern({SuboperatorType::BOOLEAN_NOT, {*match}});
			}
			return match;
		}
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_OPERATOR &&
		    (op == ExpressionType::OPERATOR_NOT || op == ExpressionType::OPERATOR_IS_NULL ||
		     op == ExpressionType::OPERATOR_IS_NOT_NULL)) {
			auto &args = expr.Cast<BoundOperatorExpression>().GetChildren();
			if (args.size() != 1) {
				return std::nullopt;
			}
			auto a = Lower(*args[0]);
			if (!a) {
				return std::nullopt;
			}
			return builder.Intern({op == ExpressionType::OPERATOR_NOT       ? SuboperatorType::BOOLEAN_NOT
			                       : op == ExpressionType::OPERATOR_IS_NULL ? SuboperatorType::IS_NULL
			                                                                : SuboperatorType::IS_NOT_NULL,
			                       {*a}});
		}
		if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
			return std::nullopt;
		}
		auto &fn = expr.Cast<BoundFunctionExpression>();
		auto &args = fn.GetChildren();
		if (fn.Function().GetName() == "contains" && args.size() == 2 &&
		    args[0]->GetExpressionClass() == ExpressionClass::BOUND_REF &&
		    args[1]->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT && FilterBinding::LowerRow(expr)) {
			auto a = Lower(*args[0]);
			if (!a) {
				return std::nullopt;
			}
			auto &needle = args[1]->Cast<BoundConstantExpression>().GetValue();
			if (needle.type() != LogicalType::VARCHAR || needle.IsNull() || StringValue::Get(needle).size() > 64) {
				return std::nullopt;
			}
			auto key = builder.LoadConstant(binding.constants.size(), LogicalTypeId::VARCHAR);
			binding.constants.push_back(needle);
			return builder.Intern({SuboperatorType::TEXT_CONTAINS, {*a, key}});
		}
		auto direction = CMUtils::GetExpressionType(fn);
		if (direction == CMExpressionType::COMPRESS || direction == CMExpressionType::DECOMPRESS) {
			if (args.empty() || fn.BindInfo()) {
				return std::nullopt;
			}
			bool pack = direction == CMExpressionType::COMPRESS;
			auto &source = args.front()->GetReturnType();
			auto &packed = pack ? type : source;
			auto canonical = [&](const ScalarFunction &function) {
				using Callback = void (*)(DataChunk &, ExpressionState &, Vector &);
				auto actual = fn.Function().GetFunctionCallback();
				auto expected = function.GetFunctionCallback();
				auto left = actual.target<Callback>(), right = expected.target<Callback>();
				return left && right && *left == *right;
			};
			if (pack &&
			    (type == LogicalType::UHUGEINT || type == LogicalType::UBIGINT || type == LogicalType::UINTEGER) &&
			    source == LogicalType::VARCHAR && args.size() == 1 &&
			    args.front()->GetExpressionClass() == ExpressionClass::BOUND_CASE &&
			    canonical(CMStringCompressFun::GetFunction(type))) {
				auto &c = args.front()->Cast<BoundCaseExpression>();
				auto literal = [](const Expression &e) {
					return e.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT &&
					       !e.Cast<BoundConstantExpression>().GetValue().IsNull();
				};
				if (literal(c.Else()) &&
				    std::all_of(c.CaseChecks().begin(), c.CaseChecks().end(),
				                [&](const BoundCaseCheck &check) { return literal(*check.then_expr); })) {
					return CompressedCase(fn, c);
				}
			}
			if (args.size() == 1 && (pack ? source : type) == LogicalType::VARCHAR &&
			    (packed == LogicalType::UBIGINT || packed == LogicalType::UINTEGER)) {
				if (!canonical(pack ? CMStringCompressFun::GetFunction(type)
				                    : CMStringDecompressFun::GetFunction(source))) {
					return std::nullopt;
				}
				auto a = Lower(*args.front());
				if (!a) {
					return std::nullopt;
				}
				if (!pack) {
					return builder.Intern({SuboperatorType::DECOMPRESS_TEXT, {*a}});
				}
				return builder.Intern({SuboperatorType::COMPRESS_TEXT, {*a}, 0, ExpressionType::INVALID, type.id()});
			}
			if (args.size() == 2 && (packed == LogicalType::UTINYINT || packed == LogicalType::USMALLINT) &&
			    (pack ? source : type) == LogicalType::BIGINT &&
			    args[1]->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT &&
			    args[1]->GetReturnType() == LogicalType::BIGINT) {
				if (!canonical(pack ? CMIntegralCompressFun::GetFunction(source, type)
				                    : CMIntegralDecompressFun::GetFunction(source, type))) {
					return std::nullopt;
				}
				auto a = Lower(*args.front()), b = Lower(*args[1]);
				if (!a || !b) {
					return std::nullopt;
				}
				return builder.Intern(
				    {pack ? SuboperatorType::COMPRESS_INTEGER : SuboperatorType::DECOMPRESS_INTEGER,
				     {*a, *b},
				     0,
				     ExpressionType::INVALID,
				     pack && packed == LogicalType::USMALLINT ? packed.id() : LogicalTypeId::INVALID});
			}
			return std::nullopt;
		}
		if (BoundCastExpression::IsCast(expr)) {
			if (!BoundCastExpression::HasValidBindData(fn) || BoundCastExpression::IsTryCast(fn)) {
				return std::nullopt;
			}
			auto &child = *args[0];
			auto &source = child.GetReturnType();
			SuboperatorType kind;
			if ((source == LogicalType::INTEGER || source == LogicalType::BIGINT) && type == LogicalType::HUGEINT) {
				kind = SuboperatorType::BIGINT_TO_HUGEINT;
			} else if (source == LogicalType::HUGEINT && type == LogicalType::BIGINT) {
				kind = SuboperatorType::HUGEINT_TO_BIGINT;
			} else if ((source == LogicalType::HUGEINT || source == LogicalType::BIGINT) &&
			           type == LogicalType::INTEGER) {
				kind = SuboperatorType::CHECKED_INT32_CAST;
			} else if (source == LogicalType::INTEGER && type == LogicalType::BIGINT) {
				kind = SuboperatorType::INTEGER_TO_BIGINT;
			} else if (IsRegionInteger(source.id()) && type == LogicalType::DOUBLE) {
				kind = SuboperatorType::BIGINT_TO_DOUBLE;
			} else if (IsRegionInteger(source.id()) && IsRegionInteger(type.id())) {
				kind = SuboperatorType::SIGNED_CAST;
			} else if (source == LogicalType::FLOAT && type == LogicalType::DOUBLE) {
				kind = SuboperatorType::FLOAT_TO_DOUBLE;
			} else if (source == LogicalType::DOUBLE && type.id() == LogicalTypeId::DECIMAL &&
			           DecimalType::GetWidth(type) <= 18) {
				kind = SuboperatorType::SCALE_DECIMAL;
			} else if (source == LogicalType::TIMESTAMP && type == LogicalType::DATE) {
				kind = SuboperatorType::TIMESTAMP_TO_DATE;
			} else if (source.id() == LogicalTypeId::DECIMAL && type.id() == LogicalTypeId::DECIMAL &&
			           DecimalType::GetScale(source) != DecimalType::GetScale(type)) {
				kind = SuboperatorType::SCALE_DECIMAL;
			} else if (source.id() == LogicalTypeId::DECIMAL && type.id() == LogicalTypeId::DECIMAL &&
			           DecimalType::GetScale(source) == DecimalType::GetScale(type) &&
			           DecimalType::GetWidth(source) <= DecimalType::GetWidth(type)) {
				kind = SuboperatorType::WIDEN_DECIMAL;
			} else {
				return std::nullopt;
			}
			auto input = Lower(child);
			if (!input) {
				return std::nullopt;
			}
			auto canonical = CanonicalNumericCast(fn, child, type);
			if (canonical && CMUtils::GetExpressionType(fn) == CMExpressionType::CAST) {
				CMUtils::MarkCast(canonical->Cast<BoundFunctionExpression>());
			}
			if (!canonical || !fn.Equals(*canonical)) {
				return std::nullopt;
			}
			if (kind == SuboperatorType::BIGINT_TO_DOUBLE && source != LogicalType::BIGINT) {
				input = builder.Intern(
				    {SuboperatorType::SIGNED_CAST, {*input}, 0, ExpressionType::INVALID, LogicalTypeId::BIGINT});
			} else if (kind == SuboperatorType::BIGINT_TO_HUGEINT && source == LogicalType::INTEGER) {
				input = builder.Intern({SuboperatorType::INTEGER_TO_BIGINT, {*input}});
			} else if (kind == SuboperatorType::CHECKED_INT32_CAST && source == LogicalType::HUGEINT) {
				input = builder.Intern({SuboperatorType::HUGEINT_TO_BIGINT, {*input}});
			}
			if (kind == SuboperatorType::SIGNED_CAST) {
				return builder.Intern({kind, {*input}, 0, ExpressionType::INVALID, type.id()});
			}
			return Append({kind, {*input}}, type);
		}
		if (fn.Function().GetName() == "date_trunc") {
			vector<idx_t> slots;
			bool month = BindTrunc(context, expr, slots, DatePartSpecifier::MONTH);
			if (!month && !BindTrunc(context, expr, slots, DatePartSpecifier::QUARTER)) {
				return std::nullopt;
			}
			auto a = Lower(*args[1]);
			if (!a) {
				return std::nullopt;
			}
			return builder.Intern(
			    {month ? SuboperatorType::DATE_TRUNC_MONTH : SuboperatorType::DATE_TRUNC_QUARTER, {*a}});
		}
		if (op == ExpressionType::COMPARE_BETWEEN && args.size() == 3 && BoundBetweenExpression::HasValidBindData(fn)) {
			auto canonical = BoundBetweenExpression::Create(context, args[0]->Copy(), args[1]->Copy(), args[2]->Copy(),
			                                                BoundBetweenExpression::LowerInclusive(fn),
			                                                BoundBetweenExpression::UpperInclusive(fn));
			if (!fn.Equals(*canonical)) {
				return std::nullopt;
			}
			auto value = Lower(*args[0]), lo = Lower(*args[1]), hi = Lower(*args[2]);
			if (!value || !lo || !hi) {
				return std::nullopt;
			}
			auto l = builder.Intern(
			    {SuboperatorType::COMPARE, {*value, *lo}, 0, BoundBetweenExpression::LowerComparisonType(fn)});
			auto h = builder.Intern(
			    {SuboperatorType::COMPARE, {*value, *hi}, 0, BoundBetweenExpression::UpperComparisonType(fn)});
			return builder.Intern({SuboperatorType::CONJUNCTION, {l, h}, 0, ExpressionType::CONJUNCTION_AND});
		}
		if (args.empty() || args.size() > 2) {
			return std::nullopt;
		}
		auto a = Lower(*args[0]);
		if (!a) {
			return std::nullopt;
		}
		using Callback = void (*)(DataChunk &, ExpressionState &, Vector &);
		auto callback = fn.Function().GetFunctionCallback();
		auto actual = callback.target<Callback>();
		if (args.size() == 1) {
			auto &name = fn.Function().GetName();
			auto &source = args[0]->GetReturnType();
			bool date = (name == "dayofweek" || name == "year" || name == "month" || name == "day") &&
			            (source == LogicalType::DATE || source == LogicalType::TIMESTAMP) &&
			            type == LogicalType::BIGINT;
			bool bytes = name == "strlen" && source == LogicalType::VARCHAR && type == LogicalType::BIGINT;
			bool sign = name == "sign" && IsRegionInteger(source.id()) && type == LogicalType::TINYINT;
			if ((!date && !bytes && !sign) || fn.BindInfo()) {
				return std::nullopt;
			}
			auto builtin = GetBuiltinScalarFunction(context, name, {source});
			auto cb = builtin->GetFunctionCallback();
			auto expected = cb.target<Callback>();
			if (!actual || !expected || *actual != *expected || fn.Function().GetDefinition() != builtin) {
				return std::nullopt;
			}
			if (!date) {
				return builder.Intern({bytes ? SuboperatorType::TEXT_BYTES : SuboperatorType::INTEGER_SIGN, {*a}});
			}
			if (source == LogicalType::TIMESTAMP) {
				a = builder.Intern({SuboperatorType::TIMESTAMP_TO_DATE, {*a}});
			}
			auto part = name == "dayofweek" ? SuboperatorType::DAY_OF_WEEK
			            : name == "year"    ? SuboperatorType::DATE_YEAR
			            : name == "month"   ? SuboperatorType::DATE_MONTH
			                                : SuboperatorType::DATE_DAY;
			return builder.Intern({part, {*a}});
		}
		auto b = Lower(*args[1]);
		if (!b) {
			return std::nullopt;
		}
		if (args[0]->GetReturnType() == LogicalType::VARCHAR && args[1]->GetReturnType() == LogicalType::VARCHAR &&
		    args[0]->GetExpressionClass() == ExpressionClass::BOUND_REF &&
		    args[1]->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			auto &literal = args[1]->Cast<BoundConstantExpression>().GetValue();
			if (literal.IsNull() || StringValue::Get(literal).size() > 7) {
				return std::nullopt;
			}
			if (BoundComparisonExpression::IsComparison(expr) && op == ExpressionType::COMPARE_EQUAL &&
			    fn.Equals(*BoundComparisonExpression::Create(op, args[0]->Copy(), args[1]->Copy()))) {
				return builder.Intern({SuboperatorType::TEXT_EQUAL, {*a, *b}});
			}
			if (fn.Function().GetName() != "prefix" || !actual || fn.BindInfo()) {
				return std::nullopt;
			}
			auto builtin = GetBuiltinScalarFunction(context, "prefix", {LogicalType::VARCHAR, LogicalType::VARCHAR});
			auto cb = builtin->GetFunctionCallback();
			auto expected = cb.target<Callback>();
			if (!expected || *actual != *expected || fn.Function().GetDefinition() != builtin) {
				return std::nullopt;
			}
			return builder.Intern({SuboperatorType::TEXT_PREFIX, {*a, *b}});
		}
		if (BoundComparisonExpression::IsComparison(expr)) {
			if (!fn.Equals(*BoundComparisonExpression::Create(op, args[0]->Copy(), args[1]->Copy()))) {
				return std::nullopt;
			}
			if (args[0]->GetReturnType() == LogicalType::HUGEINT && args[1]->GetReturnType() == LogicalType::HUGEINT) {
				// A value outside the signed 64-bit fast path declines the entire batch.
				a = builder.Intern({SuboperatorType::HUGEINT_TO_BIGINT, {*a}});
				b = builder.Intern({SuboperatorType::HUGEINT_TO_BIGINT, {*b}});
			}
			if (args[0]->GetReturnType() == LogicalType::FLOAT && args[1]->GetReturnType() == LogicalType::FLOAT) {
				a = builder.Intern({SuboperatorType::FLOAT_TO_DOUBLE, {*a}});
				b = builder.Intern({SuboperatorType::FLOAT_TO_DOUBLE, {*b}});
			}
			return builder.Intern({SuboperatorType::COMPARE, {*a, *b}, 0, op});
		}
		if (!actual) {
			return std::nullopt;
		}
		vector<idx_t> slots;
		if (BindDifference(expr, slots)) {
			return builder.Intern({SuboperatorType::DATE_DIFFERENCE, {*a, *b}});
		}
		auto &name = fn.Function().GetName();
		if ((name != "+" && name != "-" && name != "*" && name != "/") ||
		    (type != LogicalType::DOUBLE && type.id() != LogicalTypeId::DECIMAL && !IsRegionInteger(type.id()) &&
		     !(type == LogicalType::HUGEINT && name == "*"))) {
			return std::nullopt;
		}
		auto decimal = type.id() == LogicalTypeId::DECIMAL;
		if ((type != LogicalType::DOUBLE && name == "/") || args[0]->GetReturnType().id() != type.id() ||
		    args[1]->GetReturnType().id() != type.id()) {
			return std::nullopt;
		}
		vector<unique_ptr<Expression>> operands;
		auto &logical = fn.Function().GetLogicalArguments();
		if (decimal && logical.size() != 2) {
			return std::nullopt;
		}
		operands.push_back(make_uniq<BoundReferenceExpression>(decimal ? logical[0] : args[0]->GetReturnType(), 0));
		operands.push_back(make_uniq<BoundReferenceExpression>(decimal ? logical[1] : args[1]->GetReturnType(), 1));
		auto builtin = BindBuiltinScalarFunction(context, name, std::move(operands));
		auto cb = builtin->Function().GetFunctionCallback();
		auto expected = cb.target<Callback>();
		auto proven = [&](auto tag) {
			using T = decltype(tag);
			return (name == "+" && *actual == &ScalarFunction::BinaryFunction<T, T, T, AddOperator>) ||
			       (name == "-" && *actual == &ScalarFunction::BinaryFunction<T, T, T, SubtractOperator>) ||
			       (name == "*" && *actual == &ScalarFunction::BinaryFunction<T, T, T, MultiplyOperator>);
		};
		bool range_proven = (type == LogicalType::TINYINT && proven(int8_t(0))) ||
		                    (type == LogicalType::SMALLINT && proven(int16_t(0))) ||
		                    (type == LogicalType::INTEGER && proven(int32_t(0))) ||
		                    (type == LogicalType::BIGINT && proven(int64_t(0))) ||
		                    (type == LogicalType::HUGEINT && proven(hugeint_t(0)));
		if (!expected || builtin->Function().GetDefinition() != fn.Function().GetDefinition() ||
		    builtin->GetReturnType() != type ||
		    (*actual != *expected && !range_proven &&
		     !(name == "/" && *actual == &ScalarFunction::BinaryFunction<double, double, double, DivideOperator>))) {
			return std::nullopt;
		}
		if (type == LogicalType::HUGEINT) {
			auto lhs = builder.Intern({SuboperatorType::HUGEINT_TO_BIGINT, {*a}});
			auto rhs = builder.Intern({SuboperatorType::HUGEINT_TO_BIGINT, {*b}});
			auto product = builder.Intern({SuboperatorType::MULTIPLY_SIGNED, {lhs, rhs}});
			return builder.Intern({SuboperatorType::BIGINT_TO_HUGEINT, {product}});
		}
		SuboperatorType kind;
		if (IsRegionInteger(type.id())) {
			kind = name == "+"   ? SuboperatorType::ADD_SIGNED
			       : name == "-" ? SuboperatorType::SUBTRACT_SIGNED
			                     : SuboperatorType::MULTIPLY_SIGNED;
		} else if (name == "+") {
			kind = decimal ? SuboperatorType::ADD_DECIMAL : SuboperatorType::ADD_DOUBLE;
		} else if (name == "-") {
			kind = decimal ? SuboperatorType::SUBTRACT_DECIMAL : SuboperatorType::SUBTRACT_DOUBLE;
		} else if (name == "*") {
			kind = decimal ? SuboperatorType::MULTIPLY_DECIMAL : SuboperatorType::MULTIPLY_DOUBLE;
		} else {
			kind = SuboperatorType::DIVIDE_DOUBLE;
		}
		return Append({kind, {*a, *b}}, type);
	}
};
} // namespace

Program ProjectionBinding::Graph() const {
	switch (kind) {
	case ProjectionKind::PAIRED_BANDS:
	case ProjectionKind::TEXT_EQUAL:
	case ProjectionKind::REGION:
		return region.value();
	case ProjectionKind::PRODUCT:
		return ProjectionExperiment::Product();
	case ProjectionKind::QUARTER:
		return ProjectionExperiment::Quarter();
	case ProjectionKind::MONTH:
		return ProjectionExperiment::Month();
	case ProjectionKind::WIDEN:
		return ProjectionExperiment::Widen();
	case ProjectionKind::DATE_DIFFERENCE:
		return ProjectionExperiment::DateDifference();
	default:
		throw InternalException("Unknown projection kind");
	}
}
Program ProjectionExperiment::Widen() {
	ProgramBuilder b;
	auto input = b.LoadColumn(0, LogicalType::INTEGER);
	auto value = b.Append({SuboperatorType::INTEGER_TO_BIGINT, {input}});
	b.Append({SuboperatorType::EMIT_VALUES, {value}});
	return std::move(b).FinishProjection().value();
}
Program ProjectionExperiment::DateDifference() {
	ProgramBuilder b;
	auto left = b.LoadColumn(0, LogicalType::DATE);
	auto right = b.LoadColumn(1, LogicalType::DATE);
	auto value = b.Append({SuboperatorType::DATE_DIFFERENCE, {left, right}});
	b.Append({SuboperatorType::EMIT_VALUES, {value}});
	return std::move(b).FinishProjection().value();
}

static Program UnaryDateGraph(SuboperatorType kind) {
	ProgramBuilder b;
	auto input = b.LoadColumn(0, LogicalType::DATE);
	auto value = b.Append({kind, {input}});
	b.Append({SuboperatorType::EMIT_VALUES, {value}});
	return std::move(b).FinishProjection().value();
}

Program ProjectionExperiment::Month() {
	return UnaryDateGraph(SuboperatorType::DATE_TRUNC_MONTH);
}
Program ProjectionExperiment::Quarter() {
	return UnaryDateGraph(SuboperatorType::DATE_TRUNC_QUARTER);
}

Program ProjectionExperiment::DayOfWeek() {
	return UnaryDateGraph(SuboperatorType::DAY_OF_WEEK);
}
Program ProjectionExperiment::PackedBands(LogicalTypeId input_type, idx_t count) {
	if ((input_type != LogicalTypeId::BIGINT && input_type != LogicalTypeId::DOUBLE &&
	     input_type != LogicalTypeId::DATE) ||
	    (count != 3 && !(count == 4 && input_type == LogicalTypeId::BIGINT))) {
		throw InvalidInputException("Unsupported packed key configuration");
	}
	ProgramBuilder b;
	const auto comparison = input_type != LogicalTypeId::BIGINT ? ExpressionType::COMPARE_LESSTHAN
	                                                            : ExpressionType::COMPARE_LESSTHANOREQUALTO;
	auto input = b.LoadColumn(0, input_type);
	vector<std::pair<IUId, IUId>> checks;
	for (idx_t j = 0; j < count; j++) {
		auto threshold = b.LoadConstant(2 * j, input_type);
		auto cmp = b.Append({SuboperatorType::COMPARE, {input, threshold}, 0, comparison});
		checks.emplace_back(cmp, b.LoadConstant(2 * j + 1, LogicalType::UHUGEINT));
	}
	auto result = b.LoadConstant(2 * count, LogicalType::UHUGEINT);
	for (auto it = checks.rbegin(); it != checks.rend(); ++it) {
		result = b.Append({SuboperatorType::CASE_WHEN, {it->first, it->second, result}});
	}
	b.Append({SuboperatorType::EMIT_VALUES, {result}});
	return std::move(b).FinishProjection().value();
}
Program ProjectionExperiment::WideProduct() {
	ProgramBuilder b;
	auto x = b.LoadColumn(0, LogicalType::BIGINT);
	auto n = b.LoadColumn(1, LogicalType::BIGINT);
	auto left = b.Append({SuboperatorType::MULTIPLY_SIGNED, {x, n}});
	left = b.Append({SuboperatorType::BIGINT_TO_HUGEINT, {left}});
	auto total = b.LoadColumn(2, LogicalType::HUGEINT);
	auto scale = b.LoadConstant(0, LogicalType::HUGEINT);
	total = b.Append({SuboperatorType::HUGEINT_TO_BIGINT, {total}});
	scale = b.Append({SuboperatorType::HUGEINT_TO_BIGINT, {scale}});
	auto right = b.Append({SuboperatorType::MULTIPLY_SIGNED, {total, scale}});
	right = b.Append({SuboperatorType::BIGINT_TO_HUGEINT, {right}});
	left = b.Append({SuboperatorType::HUGEINT_TO_BIGINT, {left}});
	right = b.Append({SuboperatorType::HUGEINT_TO_BIGINT, {right}});
	auto result = b.Append({SuboperatorType::COMPARE, {left, right}, 0, ExpressionType::COMPARE_GREATERTHAN});
	b.Append({SuboperatorType::EMIT_VALUES, {result}});
	return std::move(b).FinishProjection().value();
}
Program ProjectionExperiment::PairedBands() {
	ProgramBuilder builder;
	vector<IUId> values;
	for (idx_t col = 0; col < 2; col++) {
		auto type = col ? LogicalTypeId::DOUBLE : LogicalTypeId::INTEGER;
		auto label = col ? LogicalTypeId::UHUGEINT : LogicalTypeId::UBIGINT;
		auto input = builder.LoadColumn(col, type);
		vector<std::pair<IUId, IUId>> checks;
		for (idx_t j = 0; j < 3; j++) {
			auto threshold = builder.LoadConstant(7 * col + 2 * j, type);
			auto op = col ? ExpressionType::COMPARE_LESSTHAN
			          : j ? ExpressionType::COMPARE_LESSTHANOREQUALTO
			              : ExpressionType::COMPARE_EQUAL;
			auto test = builder.Append({SuboperatorType::COMPARE, {input, threshold}, 0, op});
			checks.emplace_back(test, builder.LoadConstant(7 * col + 2 * j + 1, label));
		}
		auto result = builder.LoadConstant(7 * col + 6, label);
		for (auto it = checks.rbegin(); it != checks.rend(); ++it) {
			result = builder.Append({SuboperatorType::CASE_WHEN, {it->first, it->second, result}});
		}
		values.push_back(result);
	}
	builder.Append({SuboperatorType::EMIT_VALUES, std::move(values)});
	return std::move(builder).FinishProjection().value();
}
vector<unique_ptr<Expression>> ProjectionExperiment::ReferenceBands() {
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
Program ProjectionExperiment::TextEqual() {
	ProgramBuilder builder;
	auto col = builder.LoadColumn(0, LogicalTypeId::VARCHAR);
	auto constant = builder.LoadConstant(0, LogicalTypeId::VARCHAR);
	auto equal = builder.Append({SuboperatorType::TEXT_EQUAL, {col, constant}});
	builder.Append({SuboperatorType::EMIT_VALUES, {equal}});
	return std::move(builder).FinishProjection().value();
}
ProjectionKind ProjectionExperiment::Classify(const Program &graph) {
	if (graph.GetRegion().constant_count == 14 && graph.GetRegion().column_count == 2 && graph.Matches(PairedBands())) {
		return ProjectionKind::PAIRED_BANDS;
	}
	if (graph.GetRegion().column_count == 1 && graph.GetRegion().constant_count == 1 && graph.Matches(TextEqual())) {
		return ProjectionKind::TEXT_EQUAL;
	}
	if (graph.GetRegion().column_count == 3 && graph.GetRegion().constant_count == 1 && graph.Matches(WideProduct())) {
		return ProjectionKind::WIDE_PRODUCT;
	}
	if (graph.GetRegion().constant_count == 7 && graph.GetRegion().column_count == 1) {
		if (graph.Matches(PackedBands(LogicalTypeId::DOUBLE, 3))) {
			return ProjectionKind::DOUBLE_BANDS;
		}
		if (graph.Matches(PackedBands(LogicalTypeId::DATE, 3))) {
			return ProjectionKind::DATE_BANDS;
		}
		if (graph.Matches(PackedBands(LogicalTypeId::BIGINT, 3))) {
			return ProjectionKind::PACKED_BANDS;
		}
	}
	if (graph.GetRegion().constant_count == 9 && graph.Matches(PackedBands())) {
		return ProjectionKind::PACKED_BANDS;
	}
	if (graph.Matches(DayOfWeek())) {
		return ProjectionKind::DAY_OF_WEEK;
	}
	if (graph.Matches(Month())) {
		return ProjectionKind::MONTH;
	}
	if (graph.Matches(Quarter())) {
		return ProjectionKind::QUARTER;
	}
	if (graph.Matches(Product())) {
		return ProjectionKind::PRODUCT;
	}
	if (graph.Matches(Widen())) {
		return ProjectionKind::WIDEN;
	}
	if (graph.Matches(DateDifference())) {
		return ProjectionKind::DATE_DIFFERENCE;
	}
	return ProjectionKind::REGION;
}

Program ProjectionExperiment::Product() {
	ProgramBuilder b;
	auto left = b.LoadColumn(0, LogicalType::BIGINT);
	auto right = b.LoadColumn(1, LogicalType::DOUBLE);
	auto converted = b.Append({SuboperatorType::BIGINT_TO_DOUBLE, {left}});
	auto product = b.Append({SuboperatorType::MULTIPLY_DOUBLE, {converted, right}});
	b.Append({SuboperatorType::EMIT_VALUES, {product}});
	return std::move(b).FinishProjection().value();
}

unique_ptr<Expression> ProjectionExperiment::ReferenceExpression(ClientContext &context, const Program &graph) {
	vector<unique_ptr<Expression>> args;
	vector<unique_ptr<Expression>> expressions;
	auto kind = Classify(graph);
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
	auto binding = Describe(context, expressions);
	if (!binding || !binding->Graph().Matches(graph)) {
		return nullptr;
	}
	return std::move(expressions.front());
}

void ProjectionExperiment::Enable(ClientContext &context, shared_ptr<const ProjectionKernel> code) {
	if (!code || !code->Graph().IsScalarRegion()) {
		throw InvalidInputException("Unsupported projection program");
	}
	auto state = make_shared_ptr<ProjectionExperimentState>(std::move(code));
	auto registered = context.GetContext().GetRegisteredState().GetOrInsert(PROJECTION_KEY, state);
	if (registered.get() != state.get()) {
		throw InvalidInputException("Projection experiment already registered");
	}
}
void ProjectionExperiment::EnableFusion(ClientContext &context, FusionMode mode) {
	auto state = make_shared_ptr<ProjectionExperimentState>(nullptr);
	state->mode = mode;
	if (context.GetContext().GetRegisteredState().GetOrInsert(PROJECTION_KEY, state) != state) {
		throw InvalidInputException("Projection experiment already registered");
	}
}

FusionMode ProjectionExperiment::Fusion(ClientContext &context) {
	auto mode = FusionMode::OFF;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &PROJECTION_TAG) {
			mode = s.Cast<ProjectionExperimentState>().mode;
		}
	});
	return mode;
}

void ProjectionExperiment::Disable(ClientContext &context) {
	context.GetContext().GetRegisteredState().RemoveIf(
	    PROJECTION_KEY, [](ClientContextState &s) { return s.GetStateTag() == &PROJECTION_TAG; });
}

static shared_ptr<const ProjectionKernel> ActiveProjection(ClientContext &context) {
	shared_ptr<const ProjectionKernel> code;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &PROJECTION_TAG) {
			code = s.Cast<ProjectionExperimentState>().code;
		}
	});
	return code;
}

bool ProjectionExperiment::Active(ClientContext &context) {
	return ActiveProjection(context) != nullptr;
}

vector<unique_ptr<Expression>> ProjectionExperiment::Singleton(const PhysicalColumnDataScan &scan) {
	if (scan.type != PhysicalOperatorType::COLUMN_DATA_SCAN || !scan.collection || scan.collection->Count() != 1 ||
	    scan.types.empty() || scan.types.size() > Program::MAX_OUTPUTS || scan.column_ids.size() != scan.types.size() ||
	    scan.collection->Types().size() > Program::MAX_OUTPUTS || scan.collection->ChunkCount() != 1) {
		return {};
	}
	for (auto &type : scan.collection->Types()) {
		if (!ProjectionLowering::SupportedType(type) || type == LogicalType::HUGEINT || type == LogicalType::UHUGEINT) {
			return {};
		}
	}
	vector<unique_ptr<Expression>> result;
	ColumnDataScanState state;
	scan.collection->InitializeScan(state, ColumnDataScanProperties::ALLOW_ZERO_COPY);
	DataChunk rows;
	scan.collection->InitializeScanChunk(rows);
	if (!scan.collection->Scan(state, rows) || rows.size() != 1) {
		return {};
	}
	for (idx_t j = 0; j < scan.types.size(); j++) {
		auto id = scan.column_ids[j];
		if (id >= scan.collection->Types().size() || scan.collection->Types()[id] != scan.types[j]) {
			return {};
		}
		if (scan.types[j] == LogicalType::VARCHAR) {
			auto strings = rows.data[id].Values<string_t>();
			auto entry = strings[0];
			if (entry.IsValid() && entry.GetValue().GetSize() > 64) {
				return {};
			}
		}
		auto value = rows.GetValue(id, 0);
		result.push_back(make_uniq<BoundConstantExpression>(std::move(value)));
	}
	return result;
}

unique_ptr<ProjectionBinding> ProjectionExperiment::BindCounts(ClientContext &context,
                                                               const vector<unique_ptr<Expression>> &aggregates) {
	if (aggregates.size() < 2 || aggregates.size() > Program::MAX_OUTPUTS || !ActiveProjection(context)) {
		return nullptr;
	}
	vector<unique_ptr<Expression>> predicates;
	auto builtin = GetBuiltinAggregateFunction(context, "count_star", {});
	for (auto &entry : aggregates) {
		auto &agg = entry->Cast<BoundAggregateExpression>();
		auto &fn = agg.Function();
		auto &filter = agg.GetFilter();
		if (!filter || !filter->IsConsistent() || filter->CanThrow() || filter->IsVolatile() || agg.IsDistinct() ||
		    agg.GetOrderBys() || agg.BindInfo() || !agg.GetChildren().empty() || fn.GetDefinition() != builtin ||
		    fn.GetStateClusterUpdateCallback() != builtin->GetStateClusterUpdateCallback() ||
		    fn.GetStateUpdateCallback() != builtin->GetStateUpdateCallback() ||
		    fn.GetStateCombineCallback() != builtin->GetStateCombineCallback() ||
		    fn.GetStateFinalizeCallback() != builtin->GetStateFinalizeCallback()) {
			return nullptr;
		}
		predicates.push_back(filter->Copy());
	}
	auto binding = Bind(context, predicates);
	if (!binding || !binding->region || binding->outputs.size() != predicates.size()) {
		return nullptr;
	}
	return binding;
}
unique_ptr<ProjectionBinding> ProjectionExperiment::BindResidual(ClientContext &context, const Expression &predicate,
                                                                 vector<idx_t> &widen) {
	auto code = ActiveProjection(context);
	if (!code || predicate.GetReturnType() != LogicalType::BOOLEAN || !code->Graph().IsScalarRegion()) {
		return nullptr;
	}
	vector<unique_ptr<Expression>> expressions;
	bool wide = Classify(code->Graph()) == ProjectionKind::WIDE_PRODUCT;
	expressions.push_back(
	    ExpressionIterator::PreorderReplace(predicate.Copy(), [&](const Expression &expr) -> unique_ptr<Expression> {
		    vector<idx_t> refs;
		    if (!wide || !BindCast(expr, LogicalType::INTEGER, LogicalType::BIGINT, refs)) {
			    return nullptr;
		    }
		    widen.push_back(refs.front());
		    return make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, refs.front());
	    }));
	auto binding = Describe(context, expressions);
	if (!binding || !binding->region || !code->Graph().Matches(*binding->region) || binding->outputs.size() != 1 ||
	    binding->masked_payload.IsValid()) {
		return nullptr;
	}
	binding->kernel = std::move(code);
	return binding;
}

unique_ptr<ProjectionBinding> ProjectionExperiment::Bind(ClientContext &context,
                                                         const vector<unique_ptr<Expression>> &expressions) {
	auto code = ActiveProjection(context);
	if (!code) {
		return nullptr;
	}
	auto binding = Describe(context, expressions);
	if (!binding || !code->Graph().Matches(binding->Graph())) {
		// A packed key can be reused independently of other pure outputs.
		if (!binding || binding->outputs.size() < 2) {
			return nullptr;
		}
		const auto kind = Classify(code->Graph());
		if (kind != ProjectionKind::DOUBLE_BANDS && kind != ProjectionKind::PACKED_BANDS &&
		    kind != ProjectionKind::DATE_BANDS) {
			return nullptr;
		}
		for (auto pos : binding->outputs) {
			if (expressions[pos]->GetReturnType() != LogicalType::UHUGEINT) {
				continue;
			}
			vector<unique_ptr<Expression>> single;
			single.push_back(expressions[pos]->Copy());
			auto part = Describe(context, single);
			if (!part || !code->Graph().Matches(part->Graph())) {
				continue;
			}
			part->output = part->outputs.front() = pos;
			for (idx_t j = 0; j < expressions.size(); j++) {
				if (j != pos) {
					part->native_outputs.push_back(j);
				}
			}
			part->kernel = std::move(code);
			return part;
		}
		return nullptr;
	}
	binding->kernel = std::move(code);
	return binding;
}

unique_ptr<ProjectionBinding> ProjectionExperiment::Describe(ClientContext &context,
                                                             const vector<unique_ptr<Expression>> &expressions) {
	auto binding = make_uniq<ProjectionBinding>();
	for (idx_t i = 0; i < expressions.size(); i++) {
		auto &expr = *expressions[i];
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_REF) {
			binding->references.emplace_back(i, expr.Cast<BoundReferenceExpression>().Index());
		} else if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			auto &value = expr.Cast<BoundConstantExpression>().GetValue();
			if (!ProjectionLowering::SupportedType(value.type()) ||
			    binding->literal_outputs.size() >= Program::MAX_OUTPUTS ||
			    (value.type() == LogicalType::VARCHAR && !value.IsNull() && StringValue::Get(value).size() > 64)) {
				return nullptr;
			}
			binding->literal_outputs.emplace_back(i, value);
		} else {
			binding->outputs.push_back(i);
		}
	}
	if (binding->outputs.empty() && binding->references.empty()) {
		for (auto &literal : binding->literal_outputs) {
			auto &type = literal.second.type();
			if (type == LogicalType::HUGEINT || type == LogicalType::UHUGEINT) {
				return nullptr;
			}
			binding->outputs.push_back(literal.first);
		}
		binding->literal_outputs.clear();
	}
	if (binding->outputs.empty() || binding->outputs.size() > Program::MAX_OUTPUTS) {
		return nullptr;
	}
	binding->output = binding->outputs.front();
	if (binding->outputs.size() == 1) {
		auto &expr = *expressions[binding->output];
		if (BindProduct(expr, binding->slots)) {
			binding->kind = ProjectionKind::PRODUCT;
		} else if (BindTrunc(context, expr, binding->slots, DatePartSpecifier::MONTH)) {
			binding->kind = ProjectionKind::MONTH;
		} else if (BindTrunc(context, expr, binding->slots, DatePartSpecifier::QUARTER)) {
			binding->kind = ProjectionKind::QUARTER;
		} else if (BindCast(expr, LogicalType::INTEGER, LogicalType::BIGINT, binding->slots)) {
			binding->kind = ProjectionKind::WIDEN;
		} else if (BindDifference(expr, binding->slots)) {
			binding->kind = ProjectionKind::DATE_DIFFERENCE;
		}
		if (!binding->slots.empty()) {
			return binding;
		}
	}
	ProjectionLowering lowering {context, *binding, {}};
	lowering.literal_tuple = std::all_of(expressions.begin(), expressions.end(), [](const auto &expr) {
		return expr->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT;
	});
	vector<IUId> values;
	for (auto pos : binding->outputs) {
		auto source = expressions[pos].get();
		if (binding->outputs.size() == 1 && source->GetExpressionClass() == ExpressionClass::BOUND_CASE &&
		    (source->GetReturnType() == LogicalType::VARCHAR || source->GetReturnType() == LogicalType::BIGINT)) {
			auto &c = source->Cast<BoundCaseExpression>();
			if (!c.Operand() && c.CaseChecks().size() == 1 &&
			    c.Else().GetExpressionClass() == ExpressionClass::BOUND_CONSTANT &&
			    c.Else().Cast<BoundConstantExpression>().GetValue().IsNull() &&
			    c.CaseChecks()[0].then_expr->GetExpressionClass() == ExpressionClass::BOUND_REF) {
				auto &test = *c.CaseChecks()[0].when_expr;
				if (source->GetReturnType() == LogicalType::VARCHAR ||
				    (BoundComparisonExpression::IsComparison(test) &&
				     test.GetExpressionType() == ExpressionType::COMPARE_EQUAL &&
				     test.Cast<BoundFunctionExpression>().GetChildren().size() == 2 &&
				     BoundComparisonExpression::Left(test.Cast<BoundFunctionExpression>()).GetReturnType() ==
				         LogicalType::VARCHAR)) {
					binding->masked_payload = c.CaseChecks()[0].then_expr->Cast<BoundReferenceExpression>().Index();
					source = &test;
				}
			}
		}
		auto value = lowering.Lower(*source);
		if (!value) {
			return nullptr;
		}
		values.push_back(*value);
	}
	lowering.builder.Append({SuboperatorType::EMIT_VALUES, std::move(values)});
	binding->region = std::move(lowering.builder).FinishProjection();
	if (!binding->region || !binding->region->IsScalarRegion()) {
		return nullptr;
	}
	binding->kind = ProjectionKind::REGION;
	return binding;
}

bool ProjectionBinding::TryExecute(const DataChunk &input, DataChunk &result) const {
	if (result.ColumnCount() != references.size() + outputs.size() + literal_outputs.size() + native_outputs.size() ||
	    input.size() > result.GetCapacity()) {
		return false;
	}
	for (auto &ref : references) {
		if (ref.second >= input.ColumnCount() || result.data[ref.first].GetType() != input.data[ref.second].GetType()) {
			return false;
		}
	}
	if (masked_payload.IsValid()) {
		auto col = masked_payload.GetIndex();
		using Strings = NullableInput<string_t, LogicalTypeId::VARCHAR>;
		if (col >= input.ColumnCount() || result.data[output].GetType() != input.data[col].GetType() ||
		    input.size() > STANDARD_VECTOR_SIZE) {
			return false;
		}
		auto &values = input.data[col];
		if (values.GetType() == LogicalType::VARCHAR ? !Strings::TryBorrowProjection(values, input.size())
		                                             : !BigIntInput::TryBorrowProjection(values, input.size())) {
			return false;
		}
		Vector mask(LogicalType::BOOLEAN, input.size());
		if (!kernel->TryProjectBatch(input, slots, constants, {mask})) {
			return false;
		}
		if (!kernel->MapPayload(mask, input.data[col], result.data[output])) {
			return false;
		}
	} else if (region) {
		vector<reference<Vector>> targets;
		for (auto pos : outputs) {
			targets.emplace_back(result.data[pos]);
		}
		if (slots.empty()) {
			// Evaluate one tuple of bound literals and preserve constant vector layout.
			DataChunk single;
			single.SetChildCardinality(1);
			if (!input.size() || !kernel->TryProjectBatch(single, slots, constants, targets)) {
				return false;
			}
			for (auto &target : targets) {
				auto value = target.get().GetValue(0);
				target.get().Reference(value, count_t(input.size()));
			}
		} else if (!kernel->TryProjectBatch(input, slots, constants, targets)) {
			return false;
		}
	} else if (!kernel->TryProject(input, slots, result.data[output])) {
		return false;
	}
	for (auto &ref : references) {
		result.data[ref.first].Reference(input.data[ref.second]);
	}
	for (auto &literal : literal_outputs) {
		result.data[literal.first].Reference(literal.second, count_t(input.size()));
	}
	if (native_outputs.empty()) {
		result.CheckCardinality(input.size());
	}
	return true;
}
} // namespace selfevol
} // namespace duckdb
