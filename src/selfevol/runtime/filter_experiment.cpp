#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"

namespace duckdb {
namespace selfevol {
namespace {
constexpr const char *EXPERIMENT_KEY = "selfevol.experimental_filter.v1";
const char EXPERIMENT_TAG = 0;

class FilterExperimentState final : public ClientContextState {
public:
	explicit FilterExperimentState(FilterExperiment::Capture capture_p) : capture(std::move(capture_p)) {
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
};
} // namespace

void FilterExperiment::Enable(ClientContext &context, Capture capture) {
	auto &states = context.GetContext().GetRegisteredState();
	auto state = states.GetOrInsert(EXPERIMENT_KEY, make_shared_ptr<FilterExperimentState>(std::move(capture)));
	if (state->GetStateTag() != &EXPERIMENT_TAG) {
		throw InvalidInputException("Filter experiment key already in use");
	}
}

void FilterExperiment::Disable(ClientContext &context) {
	context.GetContext().GetRegisteredState().RemoveIf(
	    EXPERIMENT_KEY, [](ClientContextState &s) { return s.GetStateTag() == &EXPERIMENT_TAG; });
}

unique_ptr<FilterKernel> FilterExperiment::Bind(ClientContext &context, const Expression &expression) {
	unique_ptr<FilterKernel> result;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &EXPERIMENT_TAG) {
			auto &binder = s.Cast<FilterExperimentState>().binder;
			if (binder) {
				result = binder(expression);
			}
		}
	});
	return result;
}
} // namespace selfevol
} // namespace duckdb
