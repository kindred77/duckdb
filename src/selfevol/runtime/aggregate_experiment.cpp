#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

namespace duckdb {
namespace selfevol {
namespace {
constexpr const char *SUM_KEY = "selfevol.experimental_sum.v1";
const char SUM_TAG = 0;
class SumExperimentState final : public ClientContextState {
public:
	const void *GetStateTag() const override {
		return &SUM_TAG;
	}
	shared_ptr<BigIntSumKernel> code;
};
} // namespace

void SumExperiment::Enable(ClientContext &context, shared_ptr<BigIntSumKernel> code) {
	auto state = make_shared_ptr<SumExperimentState>();
	state->code = std::move(code);
	if (!state->code || context.GetContext().GetRegisteredState().GetOrInsert(SUM_KEY, state) != state) {
		throw InvalidInputException("Missing or duplicate aggregate experiment");
	}
}
void SumExperiment::Disable(ClientContext &context) {
	context.GetContext().GetRegisteredState().RemoveIf(
	    SUM_KEY, [](ClientContextState &s) { return s.GetStateTag() == &SUM_TAG; });
}
unique_ptr<SumExperiment> SumExperiment::Bind(ClientContext &context,
                                              const vector<unique_ptr<Expression>> &aggregates) {
	if (aggregates.size() != 1) {
		return nullptr;
	}
	shared_ptr<BigIntSumKernel> code;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &SUM_TAG) {
			code = s.Cast<SumExperimentState>().code;
		}
	});
	if (!code) {
		return nullptr;
	}
	auto &agg = aggregates.front()->Cast<BoundAggregateExpression>();
	auto &args = agg.GetChildren();
	if (agg.IsDistinct() || agg.GetFilter() || agg.BindInfo() || args.size() != 1 ||
	    args.front()->GetExpressionClass() != ExpressionClass::BOUND_REF ||
	    args.front()->GetReturnType() != LogicalType::BIGINT || agg.GetReturnType() != LogicalType::HUGEINT ||
	    agg.Function().GetName() != "sum") {
		return nullptr;
	}
	auto builtin = GetBuiltinAggregateFunction(context, "sum", {LogicalType::BIGINT});
	auto &fn = agg.Function();
	if (fn.GetDefinition() != builtin || fn.GetStateUpdateCallback() != builtin->GetStateUpdateCallback() ||
	    fn.GetStateClusterUpdateCallback() != builtin->GetStateClusterUpdateCallback()) {
		return nullptr;
	}
	auto result = make_uniq<SumExperiment>();
	result->code = std::move(code);
	result->column = args.front()->Cast<BoundReferenceExpression>().Index();
	result->partial.Initialize(context, {LogicalType::BIGINT});
	return result;
}
} // namespace selfevol
} // namespace duckdb
