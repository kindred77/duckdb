#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/planner/table_filter_state.hpp"

namespace duckdb {
namespace selfevol {
namespace {
constexpr const char *EXPERIMENT_KEY = "selfevol.experimental_filter.v1";
const char EXPERIMENT_TAG = 0;

class FilterExperimentState final : public ClientContextState {
public:
	explicit FilterExperimentState(FilterExperiment::Capture capture_p, bool scan)
	    : capture(std::move(capture_p)), scan_only(scan) {
	}
	const void *GetStateTag() const override {
		return &EXPERIMENT_TAG;
	}
	void QueryBegin(ClientContext &) override {
		binder = capture();
	}
	void QueryEnd(ClientContext &, optional_ptr<ErrorData>) override {
		binder = nullptr;
	}
	FilterExperiment::Capture capture;
	FilterExperiment::Binder binder;
	const bool scan_only;
};
} // namespace

void FilterExperiment::Enable(ClientContext &context, Capture capture, bool scan_only) {
	auto &states = context.GetContext().GetRegisteredState();
	auto state =
	    states.GetOrInsert(EXPERIMENT_KEY, make_shared_ptr<FilterExperimentState>(std::move(capture), scan_only));
	if (state->GetStateTag() != &EXPERIMENT_TAG) {
		throw InvalidInputException("Filter experiment key already in use");
	}
}

void FilterExperiment::Disable(ClientContext &context) {
	context.GetContext().GetRegisteredState().RemoveIf(
	    EXPERIMENT_KEY, [](ClientContextState &s) { return s.GetStateTag() == &EXPERIMENT_TAG; });
}

static unique_ptr<FilterKernel> BindKernel(ClientContext &context, const Expression &expression, bool scan) {
	unique_ptr<FilterKernel> result;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &EXPERIMENT_TAG) {
			auto &binder = s.Cast<FilterExperimentState>().binder;
			if (binder && s.Cast<FilterExperimentState>().scan_only == scan) {
				result = binder(expression);
			}
		}
	});
	return result;
}
unique_ptr<FilterKernel> FilterExperiment::Bind(ClientContext &context, const Expression &expression) {
	return BindKernel(context, expression, false);
}
namespace {
class ScanSelection final : public ExpressionFilterExecutor {
public:
	ScanSelection(unique_ptr<FilterKernel> kernel_p, unique_ptr<ExpressionFilterExecutor> native_p)
	    : kernel(std::move(kernel_p)), native(std::move(native_p)) {
	}
	idx_t FilterSelection(SelectionVector &sel, Vector &column, idx_t scanned, idx_t &approved) override {
		if (!approved || approved > STANDARD_VECTOR_SIZE || approved > scanned || scanned > column.size() ||
		    (sel.IsSet() && sel.Capacity() < approved)) {
			return native->FilterSelection(sel, column, scanned, approved);
		}
		DataChunk input;
		input.InitializeEmpty({column.GetType()});
		bool identity = approved == column.size();
		if (sel.IsSet()) {
			for (idx_t i = 0; i < approved; i++) {
				identity = identity && sel.get_index(i) == i;
				if (sel.get_index(i) >= scanned) {
					return native->FilterSelection(sel, column, scanned, approved);
				}
			}
		}
		if (identity) {
			input.data[0].Reference(column);
		} else if (sel.IsSet()) {
			input.data[0].Slice(column, sel, approved);

		} else {
			return native->FilterSelection(sel, column, scanned, approved);
		}
		input.CheckCardinality(approved);
		SelectionVector hits(STANDARD_VECTOR_SIZE);
		auto count = kernel->TrySelect(input, hits);
		if (!count) {
			return native->FilterSelection(sel, column, scanned, approved);
		}
		if (*count > approved) {
			throw InternalException("Invalid scan selection size");
		}
		for (idx_t i = 0; i < *count; i++) {
			auto row = hits.get_index(i);
			if (row >= approved) {
				throw InternalException("Invalid scan selection index");
			}
			if (!identity) {
				hits.set_index(i, sel.get_index(row));
			}
		}
		if (*count != approved) {
			sel.Initialize(hits);
		}
		approved = *count;
		return approved;
	}

private:
	unique_ptr<FilterKernel> kernel;
	unique_ptr<ExpressionFilterExecutor> native;
};
} // namespace
void FilterExperiment::BindScan(ClientContext &context, const Expression &expression, ExpressionFilterState &state) {
	if (!state.fast_executor) {
		return;
	}
	auto code = BindKernel(context, expression, true);
	if (code) {
		state.fast_executor = make_uniq<ScanSelection>(std::move(code), std::move(state.fast_executor));
		state.can_cache = false;
	}
}
} // namespace selfevol
} // namespace duckdb
