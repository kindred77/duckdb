#include "duckdb/execution/operator/filter/physical_filter.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/selfevol/feedback/filter_observation.hpp"
#include <chrono>

namespace duckdb {

PhysicalFilter::PhysicalFilter(PhysicalPlan &physical_plan, vector<LogicalType> types,
                               vector<unique_ptr<Expression>> select_list, idx_t estimated_cardinality)
    : CachingPhysicalOperator(physical_plan, PhysicalOperatorType::FILTER, std::move(types), estimated_cardinality),
      expression(BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(select_list))) {
}

class FilterState : public CachingOperatorState {
public:
	explicit FilterState(ExecutionContext &context, Expression &expr)
	    : executor(context.client, expr), sel(STANDARD_VECTOR_SIZE),
	      observation(selfevol::FilterObservation::Create(context.client, expr)) {
	}

	ExpressionExecutor executor;
	SelectionVector sel;
	unique_ptr<selfevol::FilterObservation> observation;

public:
	void Finalize(const PhysicalOperator &op, ExecutionContext &context) override {
		context.thread.profiler.Flush(op);
		if (observation) {
			auto &kernel = op.Cast<PhysicalFilter>().kernel;
			observation->Finalize(kernel ? kernel->Id() : 0);
		}
	}

	bool SupportsReuse() const override {
		return true;
	}

	void Reset() override {
		ResetCachingState();
		if (observation) {
			observation->Reset();
		}
	}
};

void PhysicalFilter::InitializeOutputChunk(Allocator &allocator, DataChunk &chunk) const {
	// every output column only references or slices the input
	chunk.Initialize(allocator, types, vector<bool>(types.size(), false));
}

unique_ptr<OperatorState> PhysicalFilter::GetOperatorState(ExecutionContext &context) const {
	return make_uniq<FilterState>(context, *expression);
}

OperatorResultType PhysicalFilter::ExecuteInternal(ExecutionContext &context, DataChunk &input, DataChunk &chunk,
                                                   GlobalOperatorState &gstate, OperatorState &state_p) const {
	auto &state = state_p.Cast<FilterState>();
	idx_t result_count;
	if (kernel) {
		using Clock = std::chrono::steady_clock;
		const bool timed = state.observation && state.observation->ShouldTime(true);
		auto start = timed ? Clock::now() : Clock::time_point();
		auto selected = kernel->TrySelect(input, state.sel);
		// A valid zero count must not trigger a second evaluation.
		result_count = selected ? *selected : state.executor.SelectExpression(input, state.sel);
		if (state.observation) {
			auto ns = timed ? std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count() : 0;
			state.observation->Record(input.size(), result_count, selected.has_value(), ns, timed);
		}
	} else if (!state.observation) {
		result_count = state.executor.SelectExpression(input, state.sel);
	} else {
		const bool eligible = state.observation->Eligible(input);
		using Clock = std::chrono::steady_clock;
		const bool timed = state.observation->ShouldTime(eligible);
		auto start = timed ? Clock::now() : Clock::time_point();
		result_count = state.executor.SelectExpression(input, state.sel);
		auto ns = timed ? std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count() : 0;
		state.observation->Record(input.size(), result_count, eligible, ns, timed);
	}
	if (result_count == input.size()) {
		// nothing was filtered: skip adding any selection vectors
		chunk.Reference(input);
	} else if (result_count > 0) {
		chunk.Slice(input, state.sel, result_count);
	}
	return OperatorResultType::NEED_MORE_INPUT;
}

InsertionOrderPreservingMap<string> PhysicalFilter::ParamsToString() const {
	InsertionOrderPreservingMap<string> result;
	result["__expression__"] = expression->GetName().GetIdentifierName();
	if (kernel) {
		result["SelfEvol"] = string("experimental ") + kernel->Implementation() + " v" + to_string(kernel->Id());
		result["Fallback"] = "native batch";
	}
	SetEstimatedCardinality(result, estimated_cardinality);
	return result;
}

} // namespace duckdb
