#include "duckdb/selfevol/feedback/filter_observation.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/selfevol/runtime/int32_column_view.hpp"
#include "duckdb/storage/object_cache.hpp"

namespace duckdb {
namespace selfevol {
struct PendingFilters {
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
	explicit FilterQuery(shared_ptr<FilterStore> store_p) : store(std::move(store_p)) {
	}
	const void *GetStateTag() const override {
		return &OBSERVATION_TAG;
	}
	void QueryBegin(ClientContext &) override {
		pending = make_shared_ptr<PendingFilters>();
	}
	void QueryEnd(ClientContext &, optional_ptr<ErrorData> error) override {
		// The executor has released the workers. A failed query contributes
		// nothing, including operators finalized in earlier pipelines.
		auto completed = std::move(pending);
		if (error || !completed) {
			return;
		}
		auto &local = completed->window;
		if (local.profile.Entries().empty() && !local.unsupported_blocks) {
			return;
		}
		lock_guard<mutex> lock(store->guard);
		auto &result = store->window;
		for (auto &entry : local.profile.Entries()) {
			// One execution per graph per query, independent of parallelism.
			result.profile.Merge(entry.graph, entry.version, entry.work);
		}
		result.unsupported_rows += local.unsupported_rows;
		result.unsupported_blocks += local.unsupported_blocks;
		result.dropped_local += local.profile.Dropped();
	}
	shared_ptr<PendingFilters> pending;

private:
	shared_ptr<FilterStore> store;
};
} // namespace

void FilterObservation::Enable(ClientContext &context) {
	auto &states = context.GetContext().GetRegisteredState();
	auto state = states.GetOrInsert(OBSERVATION_KEY, make_shared_ptr<FilterQuery>(FilterStore::Get(context)));
	if (state->GetStateTag() != &OBSERVATION_TAG) {
		throw InvalidInputException("Filter observation key already in use");
	}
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
    : pending(std::move(pending_p)), binding(FilterBinding::Lower(expr)) {
}

bool FilterObservation::Eligible(const DataChunk &input) const {
	if (!binding || !input.size() || input.size() > STANDARD_VECTOR_SIZE) {
		return false;
	}
	for (auto col : binding->Columns()) {
		if (col >= input.ColumnCount() || !Int32ColumnView::TryBorrow(input.data[col], input.size())) {
			return false;
		}
	}
	return true;
}

void FilterObservation::Record(idx_t rows, idx_t hits, bool eligible, uint64_t nanos) {
	local.Add(rows, hits, eligible, nanos);
}

void FilterObservation::Finalize(idx_t version) {
	if (!local.blocks) {
		return;
	}
	lock_guard<mutex> lock(pending->guard);
	auto &window = pending->window;
	if (binding) {
		window.profile.Merge(binding->Graph(), version, local);
	} else {
		window.unsupported_rows += local.rows;
		window.unsupported_blocks += local.blocks;
	}
	Reset();
}

void FilterObservation::Reset() {
	local = FilterWork();
}
} // namespace selfevol
} // namespace duckdb
