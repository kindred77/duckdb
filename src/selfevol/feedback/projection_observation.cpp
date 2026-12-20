#include "duckdb/selfevol/feedback/projection_observation.hpp"
#include "duckdb/selfevol/runtime/nullable_input.hpp"
#include "duckdb/selfevol/runtime/month_input.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/storage/object_cache.hpp"
#include <atomic>

namespace duckdb {
namespace selfevol {

bool ProjectionPattern::Matches(const ProjectionPattern &other) const {
	if (graph.has_value() != other.graph.has_value() || (graph && !graph->Matches(*other.graph))) {
		return false;
	}
	if (count != other.count || truncated != other.truncated || computation != other.computation) {
		return false;
	}
	for (idx_t i = 0; i < count; i++) {
		if (!outputs[i].Matches(other.outputs[i])) {
			return false;
		}
	}
	return true;
}

void ProjectionLayoutWork::Accumulate(const ProjectionLayoutWork &other) {
	rows += other.rows;
	blocks += other.blocks;
	eligible_rows += other.eligible_rows;
	timed_rows += other.timed_rows;
	eligible_native_rows += other.eligible_native_rows;
	eligible_native_ns += other.eligible_native_ns;
	native_ns += other.native_ns;
	specialized_ns += other.specialized_ns;
}

void ProjectionWork::Accumulate(const ProjectionWork &other) {
	work.Accumulate(other.work);
	timed_blocks += other.timed_blocks;
	timed_rows += other.timed_rows;
	native_ns += other.native_ns;
	specialized_ns += other.specialized_ns;
	specialized_rows += other.specialized_rows;
	for (idx_t i = 0; i < layouts.size(); i++) {
		layouts[i].Accumulate(other.layouts[i]);
	}
	for (idx_t i = 0; i < refusal_rows.size(); i++) {
		refusal_rows[i] += other.refusal_rows[i];
	}
}

void ProjectionWindow::Merge(const ProjectionPattern &pattern, const ProjectionWork &work, bool query_end) {
	if (!work.work.blocks) {
		return;
	}
	auto delta = work;
	delta.work.executions = query_end ? 1 : 0;
	for (auto &entry : entries) {
		if (entry.pattern.Matches(pattern)) {
			entry.Accumulate(delta);
			return;
		}
	}
	if (entries.size() == CAPACITY) {
		delta.work.executions = 0;
		overflow.Accumulate(delta);
		return;
	}
	ObservedProjection entry;
	entry.pattern = pattern;
	entry.Accumulate(delta);
	entries.push_back(std::move(entry));
}

const ObservedProjection *ProjectionWindow::HottestNative() const {
	const ObservedProjection *best = nullptr;
	for (auto &entry : entries) {
		if (!entry.pattern.graph || ProjectionExperiment::Classify(*entry.pattern.graph) == ProjectionKind::REGION ||
		    entry.pattern.truncated || entry.specialized_rows || entry.work.executions < 2 || !entry.work.eligible_ns) {
			continue;
		}
		if (!best || entry.work.eligible_ns > best->work.eligible_ns) {
			best = &entry;
		}
	}
	return best;
}

struct PendingProjections {
	explicit PendingProjections(idx_t budget) : remaining(budget), reserve(budget > 1 ? 1 : 0) {
	}
	std::atomic<idx_t> remaining;
	const idx_t reserve;
	mutex guard;
	ProjectionWindow window;
};

namespace {
constexpr const char *KEY = "selfevol.projection_observation.v1";
const char TAG = 0;
class ProjectionStore final : public ObjectCacheEntry {
public:
	string GetObjectType() override {
		return KEY;
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}
	static shared_ptr<ProjectionStore> Get(ClientContext &context) {
		auto entry = ObjectCache::GetObjectCache(context).GetOrCreateObject(
		    KEY, [] { return make_shared_ptr<ProjectionStore>(); });
		if (entry->GetObjectType() != KEY) {
			throw InternalException("Unexpected projection observation cache entry");
		}
		return shared_ptr_cast<ObjectCacheEntry, ProjectionStore>(entry);
	}
	mutex guard;
	ProjectionWindow window;
};

class ProjectionQuery final : public ClientContextState {
public:
	ProjectionQuery(shared_ptr<ProjectionStore> store, idx_t budget) : store(std::move(store)), budget(budget) {
	}
	const void *GetStateTag() const override {
		return &TAG;
	}
	void QueryBegin(ClientContext &) override {
		pending = make_shared_ptr<PendingProjections>(budget);
	}
	void QueryEnd(ClientContext &, optional_ptr<ErrorData> error) override {
		auto completed = std::move(pending);
		if (error || !completed) {
			return;
		}
		lock_guard<mutex> lock(store->guard);
		for (auto &entry : completed->window.entries) {
			store->window.Merge(entry.pattern, entry, true);
		}
		store->window.overflow.Accumulate(completed->window.overflow);
	}
	shared_ptr<ProjectionStore> store;
	idx_t budget;
	shared_ptr<PendingProjections> pending;
};
} // namespace

void ProjectionObservation::Enable(ClientContext &context, idx_t timed_blocks) {
	auto state = context.GetContext().GetRegisteredState().GetOrInsert(
	    KEY, make_shared_ptr<ProjectionQuery>(ProjectionStore::Get(context), timed_blocks));
	if (state->GetStateTag() != &TAG || state->Cast<ProjectionQuery>().budget != timed_blocks) {
		throw InvalidInputException("Disable projection observation before changing its budget");
	}
}
void ProjectionObservation::Disable(ClientContext &context) {
	context.GetContext().GetRegisteredState().RemoveIf(KEY,
	                                                   [](ClientContextState &s) { return s.GetStateTag() == &TAG; });
}
ProjectionWindow ProjectionObservation::Take(ClientContext &context) {
	auto store = ProjectionStore::Get(context);
	lock_guard<mutex> lock(store->guard);
	auto result = std::move(store->window);
	store->window = ProjectionWindow();
	return result;
}
static shared_ptr<PendingProjections> PendingWindow(ClientContext &context) {
	shared_ptr<PendingProjections> pending;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &state) {
		if (state.GetStateTag() == &TAG) {
			pending = state.Cast<ProjectionQuery>().pending;
		}
	});
	return pending;
}
bool ProjectionObservation::Enabled(ClientContext &context) {
	return PendingWindow(context) != nullptr;
}
unique_ptr<ProjectionObservation> ProjectionObservation::Create(ClientContext &context,
                                                                const vector<unique_ptr<Expression>> &expressions) {
	auto pending = PendingWindow(context);
	return pending
	           ? unique_ptr<ProjectionObservation>(new ProjectionObservation(std::move(pending), context, expressions))
	           : nullptr;
}
ProjectionObservation::ProjectionObservation(shared_ptr<PendingProjections> pending, ClientContext &context,
                                             const vector<unique_ptr<Expression>> &expressions)
    : pending(std::move(pending)) {
	// Describe limits computed outputs separately from pass-through columns.
	if (expressions.size() <= Program::MAX_INPUTS) {
		binding = ProjectionExperiment::Describe(context, expressions);
	}
	if (binding) {
		pattern.computation = static_cast<uint8_t>(binding->kind);
		pattern.graph = binding->Graph();
	}
	pattern.count = MinValue<idx_t>(expressions.size(), ProjectionPattern::MAX_OUTPUTS);
	pattern.truncated = expressions.size() > pattern.count;
	for (idx_t i = 0; i < pattern.count; i++) {
		pattern.outputs[i] = ComputationPattern::Describe(*expressions[i]);
	}
}

ProjectionRefusal ProjectionObservation::Check(const DataChunk &input) const {
	if (!binding) {
		return ProjectionRefusal::SEMANTICS;
	}
	if (!input.size() || input.size() > STANDARD_VECTOR_SIZE) {
		return ProjectionRefusal::LAYOUT;
	}
	for (auto slot : binding->slots) {
		if (slot >= input.ColumnCount()) {
			return ProjectionRefusal::LAYOUT;
		}
	}
	if (binding->region) {
		for (auto slot : binding->slots) {
			auto &col = input.data[slot];
			auto layout = col.GetVectorType();
			if (col.size() != input.size() ||
			    (layout != VectorType::CONSTANT_VECTOR && layout != VectorType::FLAT_VECTOR &&
			     layout != VectorType::DICTIONARY_VECTOR &&
			     !(layout == VectorType::SEQUENCE_VECTOR && col.GetType() == LogicalType::BIGINT) &&
			     !(layout == VectorType::FSST_VECTOR && col.GetType() == LogicalType::VARCHAR))) {
				return ProjectionRefusal::LAYOUT;
			}
		}
		return ProjectionRefusal::NONE;
	}
	if (binding->kind == ProjectionKind::WIDEN) {
		return IntegerInput::TryBorrowProjection(input.data[binding->slots[0]], input.size())
		           ? ProjectionRefusal::NONE
		           : ProjectionRefusal::LAYOUT;
	}
	if (binding->kind == ProjectionKind::DATE_DIFFERENCE) {
		return DatePairInput::TryBorrow(input.data[binding->slots[0]], input.data[binding->slots[1]], input.size())
		           ? ProjectionRefusal::NONE
		           : ProjectionRefusal::LAYOUT;
	}
	if (binding->kind == ProjectionKind::MONTH || binding->kind == ProjectionKind::QUARTER) {
		auto view = DateInput::TryBorrowProjection(input.data[binding->slots[0]], input.size());
		if (!view) {
			return ProjectionRefusal::LAYOUT;
		}
		return MonthInputRange(input.data[binding->slots[0]], binding->kind == ProjectionKind::QUARTER)
		           ? ProjectionRefusal::NONE
		           : ProjectionRefusal::DATE_RANGE;
	}
	return ProductInput::TryBorrow(input.data[binding->slots[0]], input.data[binding->slots[1]], input.size())
	           ? ProjectionRefusal::NONE
	           : ProjectionRefusal::LAYOUT;
}
bool ProjectionObservation::ShouldTime() {
	auto budget = pending->remaining.load(std::memory_order_relaxed);
	// Keep one sample for a recognized computation late in the pipeline.
	while (budget > (binding ? 0 : pending->reserve)) {
		if (pending->remaining.compare_exchange_weak(budget, budget - 1, std::memory_order_relaxed)) {
			return true;
		}
	}
	return false;
}
void ProjectionObservation::Record(const DataChunk &input, ProjectionRefusal refusal, bool specialized, uint64_t nanos,
                                   bool timed) {
	const bool eligible = refusal == ProjectionRefusal::NONE;
	local.work.Add(input.size(), input.size(), eligible, timed && !specialized ? nanos : 0);
	local.refusal_rows[static_cast<idx_t>(refusal)] += input.size();
	local.specialized_rows += specialized ? input.size() : 0;
	if (timed) {
		local.timed_blocks++;
		local.timed_rows += input.size();
		(specialized ? local.specialized_ns : local.native_ns) += nanos;
	}
	idx_t layout = 3;
	bool first = true;
	for (idx_t i = 0; i < (binding ? binding->slots.size() : input.ColumnCount()); i++) {
		auto slot = binding ? binding->slots[i] : i;
		auto type = slot < input.ColumnCount() ? input.data[slot].GetVectorType() : VectorType::FLAT_VECTOR;
		idx_t next = type == VectorType::FLAT_VECTOR         ? 0
		             : type == VectorType::DICTIONARY_VECTOR ? 1
		             : type == VectorType::CONSTANT_VECTOR   ? 2
		                                                     : 3;
		if (!first && next != layout) {
			layout = 3;
			break;
		}
		layout = next;
		first = false;
	}
	auto &stats = local.layouts[layout];
	stats.rows += input.size();
	stats.blocks++;
	stats.eligible_rows += eligible ? input.size() : 0;
	if (timed) {
		stats.timed_rows += input.size();
		if (eligible && !specialized) {
			stats.eligible_native_rows += input.size();
			stats.eligible_native_ns += nanos;
		}
		(specialized ? stats.specialized_ns : stats.native_ns) += nanos;
	}
}
void ProjectionObservation::Finalize() {
	lock_guard<mutex> lock(pending->guard);
	pending->window.Merge(pattern, local, false);
	Reset();
}
void ProjectionObservation::Reset() {
	local = ProjectionWork();
}
} // namespace selfevol
} // namespace duckdb
