#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include "duckdb/common/operator/multiply.hpp"
#include "duckdb/common/enums/date_part_specifier.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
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
	auto &cast = args[0]->Cast<BoundFunctionExpression>();
	if (!BoundCastExpression::HasValidBindData(cast) || BoundCastExpression::IsTryCast(cast)) {
		return false;
	}
	auto &left = BoundCastExpression::Child(cast);
	if (left.GetExpressionClass() != ExpressionClass::BOUND_REF || left.GetReturnType() != LogicalType::BIGINT) {
		return false;
	}
	CastFunctionSet defaults;
	auto request = GetCastFunctionInput::Default();
	auto builtin = defaults.GetCastFunction(LogicalType::BIGINT, LogicalType::DOUBLE, request);
	auto &actual = BoundCastExpression::GetBoundCast(cast);
	if (actual.GetCastData() || actual.HasInitLocalState() || !actual.Equals(builtin) ||
	    !cast.Equals(*BoundCastExpression::Create(left.Copy(), LogicalType::DOUBLE, std::move(builtin)))) {
		return false;
	}
	slots = {left.Cast<BoundReferenceExpression>().Index(), args[1]->Cast<BoundReferenceExpression>().Index()};
	return true;
}

bool BindMonth(ClientContext &context, const Expression &expr, vector<idx_t> &slots) {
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
	if (unit.IsNull() || !TryGetDatePartSpecifier(unit.GetValue<string>(), part) || part != DatePartSpecifier::MONTH) {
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
} // namespace

Program ProjectionExperiment::Month() {
	ProgramBuilder b;
	auto input = b.LoadColumn(0, LogicalType::DATE);
	auto month = b.Append({SuboperatorType::DATE_TRUNC_MONTH, {input}});
	b.Append({SuboperatorType::EMIT_VALUES, {month}});
	return std::move(b).FinishProjection().value();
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
	const bool month = graph.Matches(Month());
	if (month) {
		args.push_back(make_uniq<BoundConstantExpression>(Value("month")));
		args.push_back(make_uniq<BoundReferenceExpression>(LogicalType::DATE, 0));
		expressions.push_back(BindBuiltinScalarExpression(context, "date_trunc", std::move(args)));
	} else if (graph.Matches(Product())) {
		auto left = make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0);
		args.push_back(BoundCastExpression::AddCastToType(context, std::move(left), LogicalType::DOUBLE));
		args.push_back(make_uniq<BoundReferenceExpression>(LogicalType::DOUBLE, 1));
		expressions.push_back(BindBuiltinScalarExpression(context, "*", std::move(args)));
	} else {
		return nullptr;
	}
	auto binding = Describe(context, expressions);
	if (!binding || binding->month != month) {
		return nullptr;
	}
	return std::move(expressions.front());
}

void ProjectionExperiment::Enable(ClientContext &context, shared_ptr<const ProjectionKernel> code) {
	if (!code || (!Product().Matches(code->Graph()) && !Month().Matches(code->Graph()))) {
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

unique_ptr<ProjectionBinding> ProjectionExperiment::Bind(ClientContext &context,
                                                         const vector<unique_ptr<Expression>> &expressions) {
	shared_ptr<const ProjectionKernel> code;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &PROJECTION_TAG) {
			code = s.Cast<ProjectionExperimentState>().code;
		}
	});
	if (!code) {
		return nullptr;
	}
	auto binding = Describe(context, expressions);
	if (!binding || !code->Graph().Matches(binding->month ? Month() : Product())) {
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
		} else {
			if (!binding->slots.empty()) {
				return nullptr;
			}
			if (!BindProduct(expr, binding->slots)) {
				if (!BindMonth(context, expr, binding->slots)) {
					return nullptr;
				}
				binding->month = true;
			}
			binding->output = i;
		}
	}
	return binding->slots.empty() ? nullptr : std::move(binding);
}

bool ProjectionBinding::TryExecute(const DataChunk &input, DataChunk &result) const {
	if (result.ColumnCount() != references.size() + 1 || input.size() > result.GetCapacity()) {
		return false;
	}
	for (auto &ref : references) {
		if (ref.second >= input.ColumnCount() || result.data[ref.first].GetType() != input.data[ref.second].GetType()) {
			return false;
		}
	}
	if (!kernel->TryProject(input, slots, result.data[output])) {
		return false;
	}
	for (auto &ref : references) {
		result.data[ref.first].Reference(input.data[ref.second]);
	}
	result.CheckCardinality(input.size());
	return true;
}
} // namespace selfevol
} // namespace duckdb
