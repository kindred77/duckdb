#include "duckdb/function/window/window_executor.hpp"

#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/function/window/window_shared_expressions.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"

namespace duckdb {

namespace {

struct WindowExpressionLayoutInfo final : WindowFunctionInfo {
	WindowExpressionLayoutInfo(WindowExpressionLayout::callback_t callback,
	                           WindowExpressionLayout::streaming_callback_t streaming)
	    : callback(callback), streaming(streaming) {
	}

	static void Register(WindowExecutor &executor, WindowSharedExpressions &shared) {
		const auto &function = *executor.wexpr.WindowFunction();
		auto &info = function.GetExtraFunctionInfo().Cast<WindowExpressionLayoutInfo>();
		WindowExpressionLayout layout {executor.wexpr, executor.range_idx, {}, {}, {}};
		info.callback(layout, shared);
		executor.range_idx = layout.range_idx;
		executor.child_idx = std::move(layout.child_idx);
		executor.arg_order_idx = std::move(layout.arg_order_idx);
		executor.aux_idx = std::move(layout.aux_idx);
	}

	const WindowExpressionLayout::callback_t callback;
	const WindowExpressionLayout::streaming_callback_t streaming;
};

} // namespace

void WindowExpressionLayout::SetCallback(WindowFunction &function, callback_t callback,
                                         streaming_callback_t streaming) {
	D_ASSERT(!function.HasExtraFunctionInfo() && !function.HasSharingCallback());
	function.SetExtraFunctionInfo<WindowExpressionLayoutInfo>(callback, streaming);
	function.SetSharingCallback(WindowExpressionLayoutInfo::Register);
}

bool WindowExpressionLayout::Describe(const BoundWindowExpression &window, column_t range_idx,
                                      WindowSharedExpressions &shared) {
	const auto &function = *window.WindowFunction();
	if (!function.HasSharingCallback()) {
		WindowSharedExpressions::RegisterArguments(window.GetChildren(), shared.eval_shared);
		return true;
	}
	if (function.GetSharingCallback() != WindowExpressionLayoutInfo::Register) {
		return false;
	}
	auto &info = function.GetExtraFunctionInfo().Cast<WindowExpressionLayoutInfo>();
	WindowExpressionLayout layout {window, range_idx, {}, {}, {}};
	info.callback(layout, shared);
	return true;
}

optional<vector<double>> WindowExpressionLayout::DescribeStreaming(ClientContext &client,
                                                                   const BoundWindowExpression &window, double rows) {
	const auto &function = *window.WindowFunction();
	if (function.GetSharingCallback() != WindowExpressionLayoutInfo::Register) {
		return nullopt;
	}
	const auto &info = function.GetExtraFunctionInfo().Cast<WindowExpressionLayoutInfo>();
	if (!info.streaming) {
		return nullopt;
	}
	vector<double> argument_rows(window.GetChildren().size(), MinValue(1.0, rows));
	if (!info.streaming(client, window, rows, argument_rows)) {
		return nullopt;
	}
	return argument_rows;
}

//===--------------------------------------------------------------------===//
// WindowExecutor
//===--------------------------------------------------------------------===//
WindowExecutor::WindowExecutor(BoundWindowExpression &wexpr, WindowSharedExpressions &shared) : wexpr(wexpr) {
	const auto slots = shared.RegisterFrame(wexpr);
	range_idx = slots.range;
	if (range_idx != DConstants::INVALID_INDEX) {
		range_expr = wexpr.OrderBy()[0].expression.get();
	}
	boundary_start_idx = slots.start;
	boundary_end_idx = slots.end;

	if (wexpr.WindowFunction()) {
		if (wexpr.WindowFunction()->HasSharingCallback()) {
			wexpr.WindowFunction()->GetSharing(*this, shared);
		} else {
			//	If no one overrides, assume the arguments are only needed at evaluate time
			child_idx = WindowSharedExpressions::RegisterArguments(wexpr.GetChildren(), shared.eval_shared);
		}
	}
}

void WindowExecutor::Evaluate(ExecutionContext &context, idx_t row_idx, DataChunk &eval_chunk, Vector &result,
                              OperatorSinkInput &sink, idx_t count) const {
	//	Nothing to evaluate for an empty block - the bounds are empty, so skip the executors entirely
	if (count == 0) {
		FlatVector::SetSize(result, 0);
		return;
	}

	auto &lbstate = sink.local_state.Cast<WindowExecutorLocalState>();
	lbstate.state.UpdateBounds(row_idx, eval_chunk, count);

	EvaluateInternal(context, eval_chunk, lbstate.state.bounds, result, row_idx, sink);

	FlatVector::SetSize(result, count_t(count));
	result.Verify();
}

WindowExecutorGlobalState::WindowExecutorGlobalState(ClientContext &client, const WindowExecutor &executor,
                                                     const idx_t payload_count, const ValidityMask &partition_mask,
                                                     const ValidityMask &order_mask)
    : client(client), executor(executor), payload_count(payload_count), partition_mask(partition_mask),
      order_mask(order_mask) {
	for (const auto &child : executor.wexpr.GetChildren()) {
		arg_types.emplace_back(child->GetReturnType());
	}
}

WindowExecutorLocalState::WindowExecutorLocalState(ExecutionContext &context, const WindowExecutorGlobalState &gstate)
    : state(context, gstate) {
}

void WindowExecutorLocalState::Sink(ExecutionContext &context, DataChunk &sink_chunk, DataChunk &coll_chunk,
                                    idx_t input_idx, OperatorSinkInput &sink) {
}

void WindowExecutorLocalState::Finalize(ExecutionContext &context, CollectionPtr collection, OperatorSinkInput &sink) {
}

unique_ptr<GlobalSinkState> WindowExecutor::GetGlobalState(ClientContext &client, const idx_t payload_count,
                                                           const ValidityMask &partition_mask,
                                                           const ValidityMask &order_mask) const {
	if (wexpr.WindowFunction() && wexpr.WindowFunction()->HasGlobalCallback()) {
		return wexpr.WindowFunction()->GetGlobalState(client, *this, payload_count, partition_mask, order_mask);
	}
	return make_uniq<WindowExecutorGlobalState>(client, *this, payload_count, partition_mask, order_mask);
}

unique_ptr<LocalSinkState> WindowExecutor::GetLocalState(ExecutionContext &context,
                                                         const GlobalSinkState &gstate) const {
	if (wexpr.WindowFunction() && wexpr.WindowFunction()->HasLocalCallback()) {
		return wexpr.WindowFunction()->GetLocalState(context, gstate);
	}
	return make_uniq<WindowExecutorLocalState>(context, gstate.Cast<WindowExecutorGlobalState>());
}

void WindowExecutor::Sink(ExecutionContext &context, DataChunk &sink_chunk, DataChunk &coll_chunk,
                          const idx_t input_idx, OperatorSinkInput &sink) const {
	if (wexpr.WindowFunction() && wexpr.WindowFunction()->HasSinkCallback()) {
		wexpr.WindowFunction()->Sink(context, sink_chunk, coll_chunk, input_idx, sink);
	} else {
		auto &lbstate = sink.local_state.Cast<WindowExecutorLocalState>();
		lbstate.Sink(context, sink_chunk, coll_chunk, input_idx, sink);
	}
}

void WindowExecutor::Finalize(ExecutionContext &context, CollectionPtr collection, OperatorSinkInput &sink) const {
	auto &lbstate = sink.local_state.Cast<WindowExecutorLocalState>();
	lbstate.state.Finalize(collection);

	if (wexpr.WindowFunction() && wexpr.WindowFunction()->HasFinalizeCallback()) {
		wexpr.WindowFunction()->Finalize(context, collection, sink);
	} else {
		lbstate.Finalize(context, collection, sink);
	}
}

void WindowExecutor::EvaluateInternal(ExecutionContext &context, DataChunk &eval_chunk, DataChunk &bounds,
                                      Vector &result, idx_t row_idx, OperatorSinkInput &sink) const {
	if (wexpr.WindowFunction() && wexpr.WindowFunction()->HasEvaluateCallback()) {
		wexpr.WindowFunction()->Evaluate(context, eval_chunk, bounds, result, row_idx, sink);
	}
}

} // namespace duckdb
