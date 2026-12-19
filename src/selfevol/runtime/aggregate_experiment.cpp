#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

namespace duckdb {
namespace selfevol {
namespace {
constexpr const char *AGGREGATE_KEY = "selfevol.experimental_aggregate.v2";
const char AGGREGATE_TAG = 0;
class AggregateExperimentState final : public ClientContextState {
public:
	const void *GetStateTag() const override {
		return &AGGREGATE_TAG;
	}
	shared_ptr<BigIntAggregateKernel> code;
};
} // namespace

void AggregateExperiment::Enable(ClientContext &context, shared_ptr<BigIntAggregateKernel> code) {
	auto state = make_shared_ptr<AggregateExperimentState>();
	state->code = std::move(code);
	if (!state->code || context.GetContext().GetRegisteredState().GetOrInsert(AGGREGATE_KEY, state) != state) {
		throw InvalidInputException("Missing or duplicate aggregate experiment");
	}
}
void AggregateExperiment::Disable(ClientContext &context) {
	context.GetContext().GetRegisteredState().RemoveIf(
	    AGGREGATE_KEY, [](ClientContextState &s) { return s.GetStateTag() == &AGGREGATE_TAG; });
}
unique_ptr<AggregateExperiment> AggregateExperiment::Bind(ClientContext &context,
                                                          const vector<unique_ptr<Expression>> &aggregates) {
	if (aggregates.size() != 1) {
		return nullptr;
	}
	shared_ptr<BigIntAggregateKernel> code;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &AGGREGATE_TAG) {
			code = s.Cast<AggregateExperimentState>().code;
		}
	});
	if (!code) {
		return nullptr;
	}
	auto op = Describe(context, aggregates);
	if (!op || *op != code->operation) {
		return nullptr;
	}
	auto &args = aggregates.front()->Cast<BoundAggregateExpression>().GetChildren();
	auto result = make_uniq<AggregateExperiment>();
	result->code = std::move(code);
	result->column = args.front()->Cast<BoundReferenceExpression>().Index();
	result->partial.Initialize(context, {LogicalType::BIGINT});
	if (*op == BigIntReduction::COUNT) {
		ConstantVector::Reference(result->partial.data[0], Value::BIGINT(1), count_t(1));
	}
	return result;
}

std::optional<BigIntReduction> AggregateExperiment::Describe(ClientContext &context,
                                                             const vector<unique_ptr<Expression>> &aggregates) {
	if (aggregates.size() != 1) {
		return std::nullopt;
	}
	auto &agg = aggregates.front()->Cast<BoundAggregateExpression>();
	auto &args = agg.GetChildren();
	auto &fn = agg.Function();
	auto &name = fn.GetName();
	BigIntReduction op;
	if (name == "sum") {
		op = BigIntReduction::SUM;
	} else if (name == "min") {
		op = BigIntReduction::MIN;
	} else if (name == "max") {
		op = BigIntReduction::MAX;
	} else if (name == "count") {
		op = BigIntReduction::COUNT;
	} else {
		return std::nullopt;
	}
	auto result_type = op == BigIntReduction::SUM ? LogicalType::HUGEINT : LogicalType::BIGINT;
	if (agg.IsDistinct() || agg.GetFilter() || agg.GetOrderBys() || agg.BindInfo() || args.size() != 1 ||
	    args.front()->GetExpressionClass() != ExpressionClass::BOUND_REF ||
	    args.front()->GetReturnType() != LogicalType::BIGINT || agg.GetReturnType() != result_type) {
		return std::nullopt;
	}
	auto builtin = GetBuiltinAggregateFunction(context, name, {LogicalType::BIGINT});
	if (fn.GetDefinition() != builtin) {
		return std::nullopt;
	}
	// MIN and MAX install type-specific callbacks at bind time.
	vector<unique_ptr<Expression>> children;
	children.push_back(args.front()->Copy());
	auto bound = FunctionBinder(context).BindAggregateFunction(builtin, std::move(children));
	auto &expected = bound->Function();
	if (fn.GetStateUpdateCallback() != expected.GetStateUpdateCallback() ||
	    fn.GetStateClusterUpdateCallback() != expected.GetStateClusterUpdateCallback() ||
	    fn.GetStateCombineCallback() != expected.GetStateCombineCallback() ||
	    fn.GetStateFinalizeCallback() != expected.GetStateFinalizeCallback()) {
		return std::nullopt;
	}
	return op;
}
std::optional<idx_t> AggregateExperiment::PreparePartial(const DataChunk &chunk) {
	auto value = code->Partial(chunk.data[column]);
	if (!value) {
		return std::nullopt;
	}
	// COUNT consumes one non-null constant run of exactly the valid input cardinality.
	auto count = code->operation == BigIntReduction::COUNT ? NumericCast<idx_t>(*value) : 1;
	if (count > chunk.size()) {
		throw InternalException("Invalid aggregate partial count");
	}
	if (count) {
		if (code->operation == BigIntReduction::COUNT) {
			partial.data[0].BufferMutable().SetVectorSize(count);
		} else {
			auto writer = FlatVector::Writer<int64_t>(partial.data[0], 1);
			writer.WriteValue(*value);
		}
		partial.CheckCardinality(count);
	}
	return count;
}
} // namespace selfevol
} // namespace duckdb
