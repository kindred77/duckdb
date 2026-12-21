#include "scan_observation.hpp"
#include "duckdb/selfevol/runtime/dictionary_selection.hpp"
#include "duckdb/planner/table_filter_state.hpp"
#include "duckdb/selfevol/feedback/workload_profile.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include <chrono>

namespace duckdb {
namespace selfevol {
namespace {
class ObservedScan final : public ExpressionFilterExecutor {
public:
	ObservedScan(ExpressionFilterState &state_p, shared_ptr<FilterWork> work_p, bool dictionary_p)
	    : state(state_p), native(std::move(state_p.fast_executor)), work(std::move(work_p)), dictionary(dictionary_p) {
	}
	bool CanCache() const override {
		return dictionary || native->CanCache();
	}
	unique_ptr<TableFilterCache> CreateCache(Vector &values, idx_t n) override {
		return dictionary ? ObserveScanCache(*this, values, n, work) : native->CreateCache(values, n);
	}
	idx_t FilterSelection(SelectionVector &sel, Vector &input, idx_t n, idx_t &approved) override {
		if (dictionary) {
			return native ? native->FilterSelection(sel, input, n, approved)
			              : state.ExecuteGeneric(sel, input, n, approved);
		}
		auto rows = approved;
		bool eligible = rows == n && n == input.size() && n >= 256 && n <= STANDARD_VECTOR_SIZE && n % 16 == 0 &&
		                input.GetVectorType() == VectorType::FLAT_VECTOR &&
		                FlatVector::Validity(input).CannotHaveNull();
		using Clock = std::chrono::steady_clock;
		auto start = eligible ? Clock::now() : Clock::time_point();
		auto hits = native->FilterSelection(sel, input, n, approved);
		auto elapsed =
		    eligible ? std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count() : 0;
		work->Add(rows, approved, eligible, elapsed);
		return hits;
	}

private:
	ExpressionFilterState &state;
	unique_ptr<ExpressionFilterExecutor> native;
	shared_ptr<FilterWork> work;
	const bool dictionary;
};
} // namespace

void ObserveScanSelection(ExpressionFilterState &state, shared_ptr<FilterWork> work, bool dictionary) {
	state.fast_executor = make_uniq<ObservedScan>(state, std::move(work), dictionary);
	if (dictionary) {
		state.can_cache_result = false;
	}
}
} // namespace selfevol
} // namespace duckdb
