#include "duckdb/selfevol/feedback/filter_observation.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/selfevol/runtime/smallint_set_input.hpp"
#include "duckdb/selfevol/runtime/nullable_input.hpp"
#include "duckdb/storage/object_cache.hpp"
#include <atomic>

namespace duckdb {
namespace selfevol {
struct PendingFilters {
	explicit PendingFilters(std::optional<idx_t> limit) : discovery(limit.has_value()), remaining(limit.value_or(0)) {
	}
	const bool discovery;
	std::atomic<idx_t> remaining;
	mutex guard;
	FilterWindow window;
};

namespace {
constexpr const char *OBSERVATION_KEY = "selfevol.native_filter_observation.v1";
const char OBSERVATION_TAG = 0;

class FilterStore final : public ObjectCacheEntry {
public:
	string GetObjectType() override {
		return OBSERVATION_KEY;
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}
	static shared_ptr<FilterStore> Get(ClientContext &context) {
		auto entry = ObjectCache::GetObjectCache(context).GetOrCreateObject(
		    OBSERVATION_KEY, [] { return make_shared_ptr<FilterStore>(); });
		if (entry->GetObjectType() != OBSERVATION_KEY) {
			throw InternalException("Unexpected filter observation cache entry");
		}
		return shared_ptr_cast<ObjectCacheEntry, FilterStore>(entry);
	}
	mutex guard;
	FilterWindow window;
};

class FilterQuery final : public ClientContextState {
public:
	FilterQuery(shared_ptr<FilterStore> store_p, std::optional<idx_t> limit_p)
	    : limit(limit_p), store(std::move(store_p)) {
	}
	const void *GetStateTag() const override {
		return &OBSERVATION_TAG;
	}
	void QueryBegin(ClientContext &) override {
		pending = make_shared_ptr<PendingFilters>(limit);
	}
	void QueryEnd(ClientContext &, optional_ptr<ErrorData> error) override {
		// The executor has released the workers. A failed query contributes
		// nothing, including operators finalized in earlier pipelines.
		auto completed = std::move(pending);
		if (error || !completed) {
			return;
		}
		auto &local = completed->window;
		if (local.profile.Entries().empty() && !local.unsupported_blocks && local.patterns.Entries().empty()) {
			return;
		}
		lock_guard<mutex> lock(store->guard);
		auto &result = store->window;
		for (auto &entry : local.profile.Entries()) {
			// One execution per graph per query, independent of parallelism.
			result.profile.Merge(entry.graph, entry.version, entry.work);
		}
		result.patterns.Publish(local.patterns);
		result.unsupported_rows += local.unsupported_rows;
		result.unsupported_blocks += local.unsupported_blocks;
		result.dropped_local += local.profile.Dropped();
	}
	shared_ptr<PendingFilters> pending;
	const std::optional<idx_t> limit;

private:
	shared_ptr<FilterStore> store;
};
} // namespace

static void EnableObservation(ClientContext &context, std::optional<idx_t> limit) {
	auto &states = context.GetContext().GetRegisteredState();
	auto state = states.GetOrInsert(OBSERVATION_KEY, make_shared_ptr<FilterQuery>(FilterStore::Get(context), limit));
	if (state->GetStateTag() != &OBSERVATION_TAG || state->Cast<FilterQuery>().limit != limit) {
		throw InvalidInputException("Filter observation key already in use");
	}
}

void FilterObservation::Enable(ClientContext &context) {
	EnableObservation(context, std::nullopt);
}

void FilterObservation::EnableDiscovery(ClientContext &context, idx_t timed_blocks) {
	EnableObservation(context, timed_blocks);
}

void FilterObservation::Disable(ClientContext &context) {
	context.GetContext().GetRegisteredState().RemoveIf(
	    OBSERVATION_KEY, [](ClientContextState &s) { return s.GetStateTag() == &OBSERVATION_TAG; });
}

FilterWindow FilterObservation::Take(ClientContext &context) {
	auto store = FilterStore::Get(context);
	lock_guard<mutex> lock(store->guard);
	auto result = std::move(store->window);
	store->window = FilterWindow();
	return result;
}

unique_ptr<FilterObservation> FilterObservation::Create(ClientContext &context, const Expression &expr) {
	shared_ptr<PendingFilters> pending;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &state) {
		if (state.GetStateTag() == &OBSERVATION_TAG) {
			pending = state.Cast<FilterQuery>().pending;
		}
	});
	if (!pending) {
		return nullptr;
	}
	return unique_ptr<FilterObservation>(new FilterObservation(std::move(pending), expr));
}

FilterObservation::FilterObservation(shared_ptr<PendingFilters> pending_p, const Expression &expr)
    : pending(std::move(pending_p)) {
	if (pending->discovery) {
		pattern = make_uniq<ComputationPattern>(ComputationPattern::Describe(expr));
		binding = FilterBinding::Lower(expr, pattern->rejection);
	} else {
		binding = FilterBinding::Lower(expr);
	}
}

bool FilterObservation::Eligible(const DataChunk &input) const {
	if (!binding || !input.size() || input.size() > STANDARD_VECTOR_SIZE) {
		return false;
	}
	if (binding->Graph().IsBigIntPredicate() || binding->Graph().IsMultiBigIntPredicate()) {
		for (auto col : binding->Columns()) {
			if (col >= input.ColumnCount() || !BorrowBigIntPredicate(input.data[col], input.size())) {
				return false;
			}
		}
		return true;
	}
	if (binding->IsBigIntSet()) {
		auto col = binding->Columns().front();
		return col < input.ColumnCount() && BigIntInput::TryBorrowIndexed(input.data[col], input.size()).has_value();
	}
	if (binding->Graph().IsCheckedCastComparison()) {
		auto col = binding->Columns().front();
		return col < input.ColumnCount() && BigIntInput::TryBorrow(input.data[col], input.size()).has_value();
	}
	if (binding->IsSmallIntSet()) {
		auto col = binding->Columns().front();
		SmallIntSetInput view;
		return col < input.ColumnCount() && view.Bind(input.data[col], input.size());
	}
	for (auto col : binding->Columns()) {
		if (col >= input.ColumnCount() || !Int32ColumnView::TryBorrow(input.data[col], input.size())) {
			return false;
		}
	}
	return true;
}

bool FilterObservation::ShouldTime(bool eligible) {
	if (!pattern) {
		return eligible;
	}
	auto &remaining = pending->remaining;
	auto budget = remaining.load(std::memory_order_relaxed);
	while (budget) {
		if (remaining.compare_exchange_weak(budget, budget - 1, std::memory_order_relaxed)) {
			return true;
		}
	}
	return false;
}

void FilterObservation::Record(idx_t rows, idx_t hits, bool eligible, uint64_t nanos, bool timed) {
	local.work.Add(rows, hits, eligible, nanos);
	if (timed && pattern) {
		local.timed_blocks++;
		local.timed_rows += rows;
		local.sampled_ns += nanos;
	}
}

void FilterObservation::Finalize(idx_t version) {
	if (!local.work.blocks) {
		return;
	}
	lock_guard<mutex> lock(pending->guard);
	auto &window = pending->window;
	if (pattern) {
		// Partial timings must never enter maintenance's full-cost ranking.
		window.patterns.Merge(*pattern, version, local, false);
	} else if (binding) {
		window.profile.Merge(binding->Graph(), version, local.work);
	} else {
		window.unsupported_rows += local.work.rows;
		window.unsupported_blocks += local.work.blocks;
	}
	Reset();
}

void FilterObservation::Reset() {
	local = PatternWork();
}
} // namespace selfevol
} // namespace duckdb
