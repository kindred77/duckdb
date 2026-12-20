#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/selfevol/feedback/projection_observation.hpp"
#include <chrono>
#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

namespace duckdb {

class ProjectionState : public OperatorState {
public:
	explicit ProjectionState(ExecutionContext &context, const vector<unique_ptr<Expression>> &expressions)
	    : executor(context.client, expressions),
	      projection(selfevol::ProjectionExperiment::Bind(context.client, expressions)),
	      observation(selfevol::ProjectionObservation::Create(context.client, expressions)) {
	}

	ExpressionExecutor executor;
	unique_ptr<selfevol::ProjectionBinding> projection;
	unique_ptr<selfevol::ProjectionObservation> observation;

public:
	void Finalize(const PhysicalOperator &op, ExecutionContext &context) override {
		context.thread.profiler.Flush(op);
		if (observation) {
			observation->Finalize();
		}
	}

	void Reset() override {
		if (observation) {
			observation->Reset();
		}
	}

	bool SupportsReuse() const override {
		return true;
	}
};

PhysicalProjection::PhysicalProjection(PhysicalPlan &physical_plan, vector<LogicalType> types,
                                       vector<unique_ptr<Expression>> select_list, idx_t estimated_cardinality)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::PROJECTION, std::move(types), estimated_cardinality),
      select_list(std::move(select_list)) {
}

void PhysicalProjection::InitializeOutputChunk(Allocator &allocator, DataChunk &chunk) const {
	// Empty cache entries release borrowed buffers on reset without allocating column data.
	vector<bool> initialize;
	initialize.reserve(select_list.size());
	for (const auto &expression : select_list) {
		initialize.push_back(expression->GetExpressionClass() != ExpressionClass::BOUND_REF);
	}
	chunk.Initialize(allocator, types, initialize);
}

OperatorResultType PhysicalProjection::Execute(ExecutionContext &context, DataChunk &input, DataChunk &chunk,
                                               GlobalOperatorState &gstate, OperatorState &state_p) const {
	auto &state = state_p.Cast<ProjectionState>();
	using Clock = std::chrono::steady_clock;
	auto refusal = state.observation ? state.observation->Check(input) : selfevol::ProjectionRefusal::NONE;
	const bool timed = state.observation && state.observation->ShouldTime();
	auto start = timed ? Clock::now() : Clock::time_point();
	const bool specialized = state.projection && state.projection->TryExecute(input, chunk);
	if (!specialized) {
		state.executor.Execute(input, chunk);
	} else if (!state.projection->native_outputs.empty()) {
		state.executor.SetChunk(input);
		for (auto pos : state.projection->native_outputs) {
			state.executor.ExecuteExpression(pos, chunk.data[pos]);
		}
		chunk.CheckCardinality(input.size());
	}
	if (state.observation) {
		auto ns = timed ? std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count() : 0;
		state.observation->Record(input, refusal, specialized, ns, timed);
	}
	return OperatorResultType::NEED_MORE_INPUT;
}

unique_ptr<OperatorState> PhysicalProjection::GetOperatorState(ExecutionContext &context) const {
	auto result = make_uniq<ProjectionState>(context, select_list);
	if (result->projection && !selfevol::FilterExperiment::Allowed(context.client, *this)) {
		result->projection.reset();
	}
	return std::move(result);
}

bool PhysicalProjection::ParallelOperator() const {
	for (auto &expression : select_list) {
		bool requires_ordered_execution = false;
		ExpressionIterator::VisitExpression<BoundFunctionExpression>(*expression, [&](const auto &function) {
			if (function.RequiresOrderedExecution()) {
				requires_ordered_execution = true;
			}
		});
		if (requires_ordered_execution) {
			return false;
		}
	}
	return true;
}

InsertionOrderPreservingMap<string> PhysicalProjection::ParamsToString() const {
	InsertionOrderPreservingMap<string> result;
	string projections;
	for (idx_t i = 0; i < select_list.size(); i++) {
		if (i > 0) {
			projections += "\n";
		}
		auto &expr = select_list[i];
		projections += expr->GetName();
	}
	result["__projections__"] = projections;
	SetEstimatedCardinality(result, estimated_cardinality);
	return result;
}

} // namespace duckdb
