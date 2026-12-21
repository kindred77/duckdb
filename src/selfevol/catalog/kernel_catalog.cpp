#include "duckdb/selfevol/program/projection_program.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/selfevol/feedback/filter_observation.hpp"
#include "duckdb/selfevol/maintenance/kernel_evaluation.hpp"
#include "duckdb/selfevol/maintenance/set_cost.hpp"
#include "duckdb/selfevol/feedback/projection_observation.hpp"
#include <chrono>
#include "duckdb/main/query_result.hpp"
#include "duckdb/execution/perfect_hash_join_table.hpp"
#include "duckdb/common/clustered_aggregate.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"

namespace duckdb {
namespace selfevol {
static double CalibrateGroups(BigIntAggregateKernel &code, MaintenanceReport &report) {
	using Clock = std::chrono::steady_clock;
	constexpr idx_t groups = 12;
	std::array<uint64_t, STANDARD_VECTOR_SIZE> gids;
	Vector payload(LogicalType::BIGINT);
	{
		auto writer = FlatVector::Writer<int64_t>(payload, STANDARD_VECTOR_SIZE);
		for (idx_t j = 0; j < gids.size(); j++) {
			gids[j] = (j * 17) % groups;
			if (code.operation == BigIntReduction::COUNT && j % 5 == 1) {
				writer.WriteNull();
			} else {
				writer.WriteValue(int64_t(j % 103) - 51);
			}
		}
	}
	ClusteredAggrState state;
	state.Initialize();
	GroupScratch scratch;
	scratch.slots.resize(groups);
	sel_t reps[STANDARD_VECTOR_SIZE], ids[STANDARD_VECTOR_SIZE];
	if (code.ProbeGroups({gids.data(), gids.size()}, {reps, gids.size()}, {ids, gids.size()}) != groups) {
		throw InternalException("Invalid group probe cardinality");
	}
	for (idx_t j = 0; j < gids.size(); j++) {
		if (ids[j] >= groups || reps[ids[j]] > j || gids[j] != gids[reps[ids[j]]]) {
			throw InternalException("Invalid group probe");
		}
	}
	for (idx_t rep = 0; rep < 16; rep++) {
		std::array<uint64_t, groups> expected {};
		auto begin = Clock::now();
		ClusteredAggr clustered;
		if (!state.TryBuild(clustered, gids.data(), gids.size())) {
			throw InternalException("No calibration runs");
		}
		auto values = payload.Values<int64_t>();
		for (auto &run : clustered.runs()) {
			int64_t sum = 0;
			idx_t present = 0;
			for (idx_t j = 0; j < run.count; j++) {
				auto entry = values[run.sel ? run.sel[j] : j];
				if (entry.IsValid()) {
					present++;
					if (code.operation == BigIntReduction::SUM) {
						sum += entry.GetValue();
					}
				}
			}
			expected[run.gid] += (uint64_t(sum) << 24) + (present << 12) + run.count;
		}
		auto middle = Clock::now();
		if (!code.Group(payload, nullptr, gids.data(), scratch)) {
			throw InternalException("Rejected calibration groups");
		}
		auto end = Clock::now();
		if (scratch.used != groups || !std::equal(expected.begin(), expected.end(), scratch.slots.begin())) {
			throw InternalException("Grouped differential failed");
		}
		for (idx_t j = 0; j < scratch.used; j++) {
			scratch.slots[scratch.active[j]] = 0;
		}
		report.native_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(middle - begin).count();
		report.fixed_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(end - middle).count();
		report.validation_rows += gids.size();
	}
	return report.native_ns > 0 ? 1 - report.fixed_ns / report.native_ns : 0;
}
uint64_t KernelRetention::ElapsedNs() const {
	auto now = Clock::now();
	auto elapsed = final_ns.load();
	return elapsed >= 0 ? elapsed : std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count();
}

std::optional<double> KernelRetention::ByteSeconds() const {
	if (!bytes) {
		return std::nullopt;
	}
	return double(bytes) * double(ElapsedNs()) / 1e9;
}

struct KernelSlot {
	explicit KernelSlot(shared_ptr<std::atomic<idx_t>> count_p) : count(std::move(count_p)) {
		++*count;
	}
	~KernelSlot() {
		if (retention) {
			retention->final_ns = retention->ElapsedNs();
		}
		--*count;
	}
	KernelSlot(const KernelSlot &) = delete;
	shared_ptr<std::atomic<idx_t>> count;
	shared_ptr<KernelRetention> retention;
};

struct KernelVersion {
	// Destroy executable code before returning the reservation.
	unique_ptr<KernelSlot> slot;
	unique_ptr<CompiledFilter> code;
	unique_ptr<SetCostModel> cardinality_cost;
	shared_ptr<const ProjectionKernel> projection;
	shared_ptr<BigIntAggregateKernel> summary;
	shared_ptr<const KernelCandidate> descriptor;
	std::atomic<bool> unsafe {false};
	std::optional<uint64_t> lifetime_ns;
	std::atomic<idx_t> executed_rows {0};
	template <class T>
	T Record(T result, idx_t rows) {
		if (result) {
			executed_rows.fetch_add(rows, std::memory_order_relaxed);
		}
		return result;
	}
	idx_t last_review = 0;
	bool watching = false;
};

class SummaryLease final : public BigIntAggregateKernel {
public:
	explicit SummaryLease(shared_ptr<KernelVersion> owner_p)
	    : BigIntAggregateKernel(owner_p->summary->operation), owner(std::move(owner_p)) {
	}
	std::optional<int64_t> Partial(const Vector &, optional_ptr<idx_t>) const override {
		return std::nullopt;
	}
	idx_t ProbeGroups(array_ptr<const uint64_t> keys, array_ptr<sel_t> reps, array_ptr<sel_t> ids) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined group probe");
		}
		return owner->summary->ProbeGroups(keys, reps, ids);
	}
	bool Group(const Vector &input, const sel_t *dict, const uint64_t *ht, GroupScratch &scratch) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined grouped sum");
		}
		return owner->summary->Group(input, dict, ht, scratch);
	}
	std::optional<idx_t> Compact(const Vector &input, array_ptr<int64_t> out, bool descending,
	                             int64_t cutoff) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined ranked keys");
		}
		return owner->summary->Compact(input, out, descending, cutoff);
	}
	bool Window(ExpressionType type, idx_t first, array_ptr<const idx_t> starts, array_ptr<const idx_t> ends,
	            idx_t argument, array_ptr<int64_t> out) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined window kernel");
		}
		return owner->summary->Window(type, first, starts, ends, argument, out);
	}
	bool Pack(const Vector &left, const Vector &right, uint64_t mask, array_ptr<uint64_t> out) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined ranked keys");
		}
		return owner->summary->Pack(left, right, mask, out);
	}
	std::optional<idx_t> BeforePair(const Vector &a, const Vector &b, int64_t x, int64_t y, bool desc_x, bool desc_y,
	                                bool null_first, bool cutoff_null, SelectionVector &out) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined ranked keys");
		}
		return owner->summary->BeforePair(a, b, x, y, desc_x, desc_y, null_first, cutoff_null, out);
	}
	idx_t RankEncoded(array_ptr<const string_t> input, array_ptr<const string_t> prior,
	                  array_ptr<sel_t> order) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined ranked keys");
		}
		return owner->summary->RankEncoded(input, prior, order);
	}
	bool Rank(const Vector &input, array_ptr<int64_t> keys, bool descending) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined ranked keys");
		}
		return owner->summary->Rank(input, keys, descending);
	}
	std::optional<uint64_t> Present(array_ptr<const sel_t> indices) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined dictionary extrema");
		}
		return owner->summary->Present(indices);
	}
	std::optional<DictionarySummary> Summarize(const Vector &input) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined dictionary summary");
		}
		return owner->summary->Summarize(input);
	}

private:
	shared_ptr<KernelVersion> owner;
};
shared_ptr<BigIntAggregateKernel> KernelCatalog::AcquireSummary(idx_t version) {
	auto snapshot = Capture();
	auto &current = snapshot.version;
	if (!current || !current->summary || current->unsafe.load() || current->descriptor->version != version) {
		return nullptr;
	}
	return make_shared_ptr<SummaryLease>(current);
}

class ProjectionLease final : public ProjectionKernel {
public:
	explicit ProjectionLease(shared_ptr<KernelVersion> owner_p) : owner(std::move(owner_p)) {
	}
	const Program &Graph() const override {
		return owner->projection->Graph();
	}
	bool TryProject(const DataChunk &input, const vector<idx_t> &slots, Vector &result) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined projection version");
		}
		return owner->Record(owner->projection->TryProject(input, slots, result), input.size());
	}
	std::optional<idx_t> TryResidual(const DataChunk &input, const vector<idx_t> &slots, const vector<Value> &constants,
	                                 SelectionVector &out) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined projection version");
		}
		return owner->Record(owner->projection->TryResidual(input, slots, constants, out), input.size());
	}
	bool MapPayload(const Vector &mask, const Vector &values, Vector &out) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined projection version");
		}
		return owner->projection->MapPayload(mask, values, out);
	}
	bool TryProjectBatch(const DataChunk &input, const vector<idx_t> &slots, const vector<Value> &constants,
	                     const vector<reference<Vector>> &outputs) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined projection version");
		}
		return owner->Record(owner->projection->TryProjectBatch(input, slots, constants, outputs), input.size());
	}

private:
	shared_ptr<KernelVersion> owner;
};

shared_ptr<const ProjectionKernel> KernelCatalog::AcquireProjection(const Program &graph) {
	auto snapshot = Capture();
	auto &version = snapshot.version;
	if (!version || !version->projection || version->unsafe.load() || !version->projection->Graph().Matches(graph)) {
		return nullptr;
	}
	return make_shared_ptr<ProjectionLease>(version);
}

class LeasedFilterKernel final : public FilterKernel {
	shared_ptr<KernelVersion> owner;
	unique_ptr<CompiledFilter> bound;

public:
	LeasedFilterKernel(shared_ptr<KernelVersion> version, unique_ptr<CompiledFilter> code)
	    : owner(std::move(version)), bound(std::move(code)) {
	}

	idx_t Id() const override;
	const char *Implementation() const override {
		return "LLVM";
	}
	bool ExpandDirectDomain() const override;
	bool ProbeIntegerHeads() const override;
	std::optional<idx_t> TryHeads(const Vector &, const Vector &, const JoinDirectory &, Vector &,
	                              SelectionVector &) const override;
	std::optional<idx_t> TryDirect(const Vector &, array_ptr<const uint64_t>, int32_t, Vector &, SelectionVector &,
	                               optional_ptr<SelectionVector>, std::optional<array_ptr<bool>> flags = std::nullopt,
	                               idx_t domain = 0) const override;
	std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output) const override;
	std::optional<idx_t> TryCount(const DataChunk &input, std::optional<idx_t> selected = {}) const override;
};

idx_t LeasedFilterKernel::Id() const {
	return owner->descriptor->version;
}

shared_ptr<const KernelCandidate> KernelSnapshot::Lookup(const Program &graph) const {
	if (!version || version->unsafe.load() || !version->descriptor->SupportsFilter(graph)) {
		return nullptr;
	}
	return version->descriptor;
}

shared_ptr<const KernelCandidate> KernelSnapshot::LookupBinding(FilterBinding &binding) const {
	auto exact = Lookup(binding.Graph());
	if (exact || !version || !binding.IsSmallIntSet()) {
		return exact;
	}
	auto candidate = Lookup(version->descriptor->graph);
	if (!candidate || !binding.PadSmallSet(candidate->graph)) {
		return nullptr;
	}
	return candidate;
}

namespace {
// The cache owns the instance lifetime even when callers retain the catalog.
class CatalogOwner final : public ObjectCacheEntry {
public:
	CatalogOwner() {
		for (idx_t j = 0; j < catalogs.size(); j++) {
			catalogs[j] = make_shared_ptr<KernelCatalog>(static_cast<MaintenanceFamily>(j));
		}
	}
	~CatalogOwner() override {
		for (auto &catalog : catalogs) {
			catalog->Retire(true);
		}
	}
	string GetObjectType() override {
		return "selfevol.catalog.v2";
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}
	std::array<shared_ptr<KernelCatalog>, static_cast<idx_t>(MaintenanceFamily::COUNT)> catalogs;
};
} // namespace

shared_ptr<KernelCatalog> KernelCatalog::Get(ClientContext &context, MaintenanceFamily family) {
	if (family >= MaintenanceFamily::COUNT) {
		throw InvalidInputException("Invalid maintenance family");
	}
	auto entry = ObjectCache::GetObjectCache(context).GetOrCreateObject("selfevol.catalog.v2",
	                                                                    [] { return make_shared_ptr<CatalogOwner>(); });
	if (entry->GetObjectType() != "selfevol.catalog.v2") {
		throw InternalException("Unexpected self evolution catalog entry");
	}
	return shared_ptr_cast<ObjectCacheEntry, CatalogOwner>(entry)->catalogs[static_cast<idx_t>(family)];
}

static void EnableFilterExperiment(ClientContext &context, bool boundary, bool scan,
                                   MaintenanceFamily family = MaintenanceFamily::FILTER) {
	auto catalog = KernelCatalog::Get(context, family);
	FilterExperiment::Capture capture = [catalog, boundary, scan]() {
		auto snapshot = catalog->Capture();
		return [catalog, snapshot, boundary, scan](const Expression &expr) -> unique_ptr<FilterKernel> {
			if (scan && expr.GetExpressionType() != ExpressionType::CONJUNCTION_AND &&
			    expr.GetExpressionType() != ExpressionType::BOUND_FUNCTION &&
			    expr.GetExpressionType() != ExpressionType::COMPARE_EQUAL &&
			    expr.GetExpressionType() != ExpressionType::COMPARE_LESSTHANOREQUALTO &&
			    expr.GetExpressionType() != ExpressionType::COMPARE_LESSTHAN &&
			    expr.GetExpressionType() != ExpressionType::COMPARE_NOTEQUAL &&
			    expr.GetExpressionType() != ExpressionType::COMPARE_GREATERTHANOREQUALTO &&
			    expr.GetExpressionType() != ExpressionType::OPERATOR_NOT &&
			    expr.GetExpressionType() != ExpressionType::OPERATOR_IS_NOT_NULL &&
			    expr.GetExpressionType() != ExpressionType::COMPARE_GREATERTHAN) {
				return nullptr;
			}
			auto binding = scan ? FilterBinding::LowerScan(expr) : FilterBinding::Lower(expr);
			if (!binding || (boundary && !binding->Graph().IsOrderedPair()) ||
			    (scan && !binding->Graph().IsDictionaryPredicate() && !binding->Graph().IsDoubleThreshold() &&
			     !binding->Graph().IsBigIntThreshold() && !binding->Graph().IsIndexedComparison())) {
				return nullptr;
			}
			auto candidate = snapshot.LookupBinding(*binding);
			if (!candidate || (binding->Graph().IsIndexedComparison() && candidate->dictionary_scan != scan)) {
				return nullptr;
			}
			auto lease = catalog->Bind(snapshot, *candidate, std::move(*binding));
			if (!lease) {
				throw InvalidInputException("Selected filter version is unavailable");
			}
			return std::move(lease);
		};
	};
	if (boundary) {
		FilterExperiment::EnableBoundary(context, std::move(capture));
	} else {
		FilterExperiment::Enable(context, std::move(capture), scan);
	}
}

void KernelCatalog::EnableExperiment(ClientContext &context, bool boundary) {
	EnableFilterExperiment(context, boundary, false);
}
void KernelCatalog::EnableCosting(ClientContext &context, double setup_work) {
	auto catalog = Get(context);
	FilterExperiment::EnableCosting(context, [catalog, setup_work] {
		auto snapshot = catalog->Capture();
		FilterExperiment::Offer offer = [snapshot, setup_work](const Expression &expr) -> std::optional<FilterChoice> {
			auto binding = FilterBinding::Lower(expr);
			if (!binding || !binding->IsSmallIntSet()) {
				return std::nullopt;
			}
			auto candidate = snapshot.LookupBinding(*binding);
			if (!candidate) {
				return std::nullopt;
			}
			auto &evidence = candidate->evidence;
			if (!evidence.validation_rows || !(evidence.validation_native_ns > 0) ||
			    !(evidence.validation_fixed_ns > 0)) {
				return std::nullopt;
			}
			return FilterChoice {candidate->version, candidate->abi.version,
			                     evidence.validation_fixed_ns / evidence.validation_native_ns, setup_work};
		};
		FilterExperiment::Binder bind = [snapshot, catalog](const Expression &expr) -> unique_ptr<FilterKernel> {
			auto binding = FilterBinding::Lower(expr);
			if (!binding || !binding->IsSmallIntSet()) {
				return nullptr;
			}
			auto candidate = snapshot.LookupBinding(*binding);
			return candidate ? catalog->Bind(snapshot, *candidate, std::move(*binding)) : nullptr;
		};
		return std::make_pair(std::move(offer), std::move(bind));
	});
}
void KernelCatalog::EnableScanExperiment(ClientContext &context) {
	EnableFilterExperiment(context, false, true);
}

void KernelCatalog::Commit(const Program &graph, idx_t version, const FilterWork &work) {
	lock_guard<mutex> lock(guard);
	profile.Merge(graph, version, work);
}

KernelSnapshot KernelCatalog::Capture() {
	shared_ptr<KernelVersion> expired;
	lock_guard<mutex> lock(guard);
	expired = ExpireLocked();
	return KernelSnapshot(ready, generation);
}

unique_ptr<FilterKernel> KernelCatalog::Bind(const KernelSnapshot &snapshot, const KernelCandidate &candidate,
                                            FilterBinding binding) const {
	auto &version = snapshot.version;
	if (!version || version->slot->count != live || version->descriptor.get() != &candidate || version->unsafe.load() ||
	    !candidate.SupportsFilter(binding.Graph())) {
		return nullptr;
	}
	// Rebind compares the entire graph after column resolution.
	auto bound = version->code->Rebind(std::move(binding));
	if (!bound) {
		return nullptr;
	}
	return make_uniq<LeasedFilterKernel>(version, std::move(bound));
}

unique_ptr<FilterKernel> KernelCatalog::Acquire(FilterBinding binding) {
	auto snapshot = Capture();
	auto candidate = snapshot.Lookup(binding.Graph());
	if (!candidate) {
		return nullptr;
	}
	return Bind(snapshot, *candidate, std::move(binding));
}

bool LeasedFilterKernel::ExpandDirectDomain() const {
	return !owner->descriptor->small_direct && !ProbeIntegerHeads();
}
bool LeasedFilterKernel::ProbeIntegerHeads() const {
	return owner->descriptor->integer_heads;
}
std::optional<idx_t> LeasedFilterKernel::TryHeads(const Vector &keys, const Vector &hashes, const JoinDirectory &table,
                                           Vector &pointers, SelectionVector &out) const {
	if (!ProbeIntegerHeads() || keys.GetType() != LogicalType::INTEGER) {
		return std::nullopt;
	}
	if (owner->unsafe.load()) {
		throw InvalidInputException("Quarantined hash probe");
	}
	return owner->Record(bound->TryHeads(keys, hashes, table, pointers, out), keys.size());
}

std::optional<idx_t> LeasedFilterKernel::TryDirect(const Vector &keys, array_ptr<const uint64_t> directory, int32_t lower,
                                            Vector &pointers, SelectionVector &out,
                                            optional_ptr<SelectionVector> mapping, std::optional<array_ptr<bool>> flags,
                                            idx_t domain) const {
	if (owner->unsafe.load()) {
		throw InvalidInputException("Quarantined direct probe");
	}
	auto small = (!flags ? directory.size() : domain) <= PerfectHashJoinTable::DefaultRowCapacity();
	if (ProbeIntegerHeads() || small != owner->descriptor->small_direct || (small && flags)) {
		return std::nullopt;
	}
	return owner->Record(bound->TryDirect(keys, directory, lower, pointers, out, mapping, flags, domain), keys.size());
}
std::optional<idx_t> LeasedFilterKernel::TrySelect(const DataChunk &input, SelectionVector &output) const {
	if (owner->unsafe.load()) {
		throw InvalidInputException("Quarantined filter version");
	}
	if ((bound->Graph().IsDoubleThreshold() ||
	     (bound->Graph().IsBigIntThreshold() && owner->descriptor->abi.layout == KernelLayout::FLAT_ALL_VALID)) &&
	    (input.ColumnCount() != 1 || !input.data[0].GetBufferRef() || input.size() < 256 || input.size() % 16 ||
	     input.data[0].GetVectorType() != VectorType::FLAT_VECTOR ||
	     !FlatVector::Validity(input.data[0]).CannotHaveNull())) {
		return std::nullopt;
	}
	return owner->Record(bound->TrySelect(input, output, true), input.size());
}

std::optional<idx_t> LeasedFilterKernel::TryCount(const DataChunk &input, std::optional<idx_t> selected) const {
	if (owner->unsafe.load()) {
		throw InvalidInputException("Quarantined filter version");
	}
	bool generic = false;
	auto result = bound->TryCount(input, owner->cardinality_cost.get(), selected, &generic);
	if (generic) {
		return result;
	}
	return owner->Record(result, input.size());
}

shared_ptr<KernelVersion> KernelCatalog::RetireLocked(bool unsafe) {
	++generation;
	auto old = ready ? std::move(ready) : retired.lock();
	retired = old;
	if (unsafe) {
		quarantined = true;
		if (old) {
			old->unsafe = true;
		}
	}
	return old;
}

shared_ptr<KernelVersion> KernelCatalog::ExpireLocked() {
	if (ready && ready->lifetime_ns && ready->slot->retention->ElapsedNs() >= *ready->lifetime_ns) {
		return RetireLocked(false);
	}
	return nullptr;
}

void KernelCatalog::Retire(bool unsafe) {
	shared_ptr<KernelVersion> old;
	lock_guard<mutex> lock(guard);
	old = RetireLocked(unsafe);
}

FilterChoice KernelCatalog::OperatorPrice(const MaintenanceReport &publication, double setup) {
	lock_guard<mutex> lock(guard);
	if (!ready || ready->unsafe.load() || !publication.retention || ready->slot->retention != publication.retention ||
	    ready->descriptor->version != publication.version) {
		throw InvalidInputException("Stale operator price");
	}
	auto &candidate = *ready->descriptor;
	auto &evidence = candidate.evidence;
	auto relative =
	    evidence.validation_native_ns > 0 ? evidence.validation_fixed_ns / evidence.validation_native_ns : 0;
	return {candidate.version, candidate.abi.version, relative, setup};
}
idx_t KernelCatalog::ExecutedRows(const MaintenanceReport &publication) {
	lock_guard<mutex> lock(guard);
	if (!ready || !publication.retention || ready->slot->retention != publication.retention) {
		return 0;
	}
	return ready->executed_rows.load(std::memory_order_relaxed);
}
ReviewStatus KernelCatalog::Review(const MaintenanceReport &publication, const KernelReview &window) {
	shared_ptr<KernelVersion> old, current;
	lock_guard<mutex> lock(guard);
	current = ready ? ready : retired.lock();
	if (!current || !publication.retention || publication.retention != current->slot->retention ||
	    publication.version != current->descriptor->version) {
		return ReviewStatus::STALE;
	}
	// A mismatch also invalidates outstanding leases after a normal retirement.
	if (!window.results_equal) {
		old = RetireLocked(true);
		return ReviewStatus::QUARANTINED;
	}
	if (!ready || window.sequence <= ready->last_review) {
		return ReviewStatus::STALE;
	}
	old = ExpireLocked();
	if (old) {
		return ReviewStatus::RETIRED;
	}
	const bool idle = window.pairs == 0;
	if ((idle && (window.native_ns || window.specialized_ns || window.noise_ns)) ||
	    (!idle && (window.pairs < 2 || !window.native_ns || !window.specialized_ns))) {
		return ReviewStatus::INVALID;
	}
	ready->last_review = window.sequence;
	const bool loss =
	    window.specialized_ns > window.native_ns && window.specialized_ns - window.native_ns > window.noise_ns;
	if (!idle && !loss) {
		ready->watching = false;
		return ReviewStatus::KEPT;
	}
	if (!ready->watching) {
		ready->watching = true;
		return ReviewStatus::WATCH;
	}
	old = RetireLocked(false);
	return ReviewStatus::RETIRED;
}

MaintenanceReport KernelCatalog::RunMaintenance(ClientContext &context, MaintenanceSource source,
                                                std::optional<idx_t> reuse_limit, MaintenanceLimits limits,
                                                const DirectReplay &probe) {
	if (Get(context, family).get() != this) {
		throw InvalidInputException("Foreign maintenance context");
	}
	MaintenanceReport report;
	report.limits = limits;
	if ((limits.max_wall_ns && !*limits.max_wall_ns) ||
	    (limits.max_worker_cpu_ns && (!pages || !*limits.max_worker_cpu_ns)) ||
	    (limits.max_worker_rss && (!pages || !*limits.max_worker_rss)) ||
	    (limits.max_resident_bytes && (!pages || !*limits.max_resident_bytes)) ||
	    (limits.lifetime_ns && !*limits.lifetime_ns) ||
	    (limits.max_byte_seconds && (!pages || !limits.lifetime_ns || !*limits.max_byte_seconds))) {
		report.status = MaintenanceStatus::RESOURCE_LIMIT;
		return report;
	}
	unique_lock<mutex> task(maintenance_guard, std::try_to_lock);
	if (!task.owns_lock()) {
		report.status = MaintenanceStatus::BUSY;
		return report;
	}
	WorkloadProfile frozen;
	shared_ptr<KernelVersion> expired;
	idx_t epoch;
	{
		lock_guard<mutex> lock(guard);
		if (quarantined) {
			report.status = MaintenanceStatus::INVALID;
			return report;
		}
		expired = ExpireLocked();
		epoch = generation;
		report.flat_scan = source == MaintenanceSource::FLAT_SCAN;
		report.small_direct = source == MaintenanceSource::SMALL_DIRECT;
		report.dictionary_scan = source == MaintenanceSource::DICTIONARY_SCAN;
		if (source == MaintenanceSource::REPLAY || source == MaintenanceSource::SMALL_DIRECT ||
		    source == MaintenanceSource::INTEGER_HEADS || report.flat_scan || report.dictionary_scan) {
			frozen = std::move(profile);
			profile = WorkloadProfile();
		}
	}
	expired.reset();
	auto start = std::chrono::steady_clock::now();
	if (source == MaintenanceSource::OBSERVED) {
		// Transfer the entire window. Replaying each entry through Commit would
		// collapse the number of completed queries to one.
		auto window = FilterObservation::Take(context);
		report.unsupported_blocks = window.unsupported_blocks;
		report.dropped = window.dropped_local;
		frozen = std::move(window.profile);
	}
	report.dropped += frozen.Dropped();
	std::optional<HotFilter> projection;
	if (source == MaintenanceSource::PROJECTION) {
		auto window = ProjectionObservation::Take(context);
		report.observed_graphs = window.entries.size();
		if (auto entry = SelectHotProjection(window)) {
			if (family == MaintenanceFamily::DOUBLE_BANDS &&
			    ProjectionPrograms::Classify(*entry->pattern.graph) != ProjectionKind::DOUBLE_BANDS) {
				report.status = MaintenanceStatus::UNSUPPORTED;
				return report;
			}
			projection = HotFilter {*entry->pattern.graph, 0, entry->work};
			report.forecast.SetWindow(entry->work.executions, entry->work.eligible_ns, reuse_limit);
			for (idx_t i = 0; i < report.forecast.layouts.size(); i++) {
				auto &layout = entry->layouts[i];
				report.forecast.layouts[i] = {layout.eligible_native_rows, layout.eligible_native_ns};
			}
		}
	}
	auto hot = projection ? &*projection : SelectHotFilter(frozen, report);
	if (!hot) {
		if (report.rejected_graphs) {
			report.status = MaintenanceStatus::UNSUPPORTED;
		}
		return report;
	}
	if (((source == MaintenanceSource::SMALL_DIRECT || source == MaintenanceSource::INTEGER_HEADS) &&
	     !hot->graph.IsDirectProbe()) ||
	    (report.flat_scan && !hot->graph.IsBigIntThreshold()) ||
	    (report.dictionary_scan && !hot->graph.IsIndexedComparison())) {
		report.status = MaintenanceStatus::UNSUPPORTED;
		return report;
	}
	report.selected = *hot;
	if (!projection) {
		report.forecast.SetWindow(hot->work.executions, hot->work.eligible_ns, reuse_limit);
	}
	shared_ptr<KernelVersion> candidate;
	{
		lock_guard<mutex> lock(guard);
		if (epoch != generation) {
			report.status = MaintenanceStatus::CANCELLED;
			return report;
		}
		expired = ExpireLocked();
		if (expired) {
			report.status = MaintenanceStatus::CANCELLED;
			return report;
		}
		if (ready && ready->descriptor->integer_heads == (source == MaintenanceSource::INTEGER_HEADS) &&
		    ready->descriptor->small_direct == (source == MaintenanceSource::SMALL_DIRECT) &&
		    ready->descriptor->dictionary_scan == report.dictionary_scan &&
		    ready->descriptor->graph.Matches(hot->graph) &&
		    (!hot->graph.IsBigIntThreshold() ||
		     report.flat_scan == (ready->descriptor->abi.layout == KernelLayout::FLAT_ALL_VALID))) {
			report.status = MaintenanceStatus::REUSED;
			report.version = ready->descriptor->version;
			return report;
		}
		if (LiveSlots()) {
			report.status = MaintenanceStatus::FULL;
			return report;
		}
		if (report.forecast.MaximumSavings() <= limits.observation_ns) {
			report.status = MaintenanceStatus::UNPROFITABLE;
			return report;
		}
		candidate = make_shared_ptr<KernelVersion>();
		candidate->lifetime_ns = limits.lifetime_ns;
		candidate->slot = make_uniq<KernelSlot>(live);
	}
	if (pages) {
		pages->last_worker_rss = 0;
		pages->worker_cpu_ns = 0;
	}
	// The task mutex is never acquired by lookup, binding or query execution.
	if (hot->graph.IsGroupedReduction()) {
		auto started = std::chrono::steady_clock::now();
		bool counting = hot->graph.IsGroupedCount();
		candidate->summary = CompileBigIntAggregate(counting ? BigIntReduction::COUNT : BigIntReduction::SUM, pages);
		auto calibration = std::chrono::steady_clock::now();
		report.compilation_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(calibration - started).count();
		auto gain = CalibrateGroups(*candidate->summary, report);
		report.calibration_ns =
		    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - calibration)
		        .count();
		report.savings_ns = report.forecast.Estimate(gain);
		KernelEvidence evidence {hot->work, report.validation_rows, report.native_ns, report.fixed_ns};
		KernelABI abi {counting ? 33U : 29U,
		               counting ? KernelLayout::BIGINT_GROUPED_COUNT : KernelLayout::BIGINT_GROUPED_SUM};
		candidate->descriptor =
		    make_shared_ptr<KernelCandidate>(KernelCandidate {hot->graph, epoch + 1, evidence, abi});
	} else if (hot->graph.IsRankedKeys()) {
		auto started = std::chrono::steady_clock::now();
		candidate->summary = CompileBigIntAggregate(BigIntReduction::TOP_KEYS, pages);
		auto calibration = std::chrono::steady_clock::now();
		report.compilation_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(calibration - started).count();
		auto gain = AggregateExperiment::CalibrateRank(context, *candidate->summary, report.validation_rows,
		                                               report.native_ns, report.fixed_ns);
		report.calibration_ns =
		    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - calibration)
		        .count();
		report.savings_ns = report.forecast.Estimate(gain);
		KernelEvidence evidence {hot->work, report.validation_rows, report.native_ns, report.fixed_ns};
		KernelABI abi {36U, KernelLayout::BIGINT_RANKED_KEYS};
		candidate->descriptor =
		    make_shared_ptr<KernelCandidate>(KernelCandidate {hot->graph, epoch + 1, evidence, abi});
	} else if (hot->graph.IsDictionarySummary()) {
		auto text = hot->graph.Values().front().type == LogicalType::VARCHAR;
		candidate->summary = EvaluateSummary(text, report, pages);
		if (candidate->summary) {
			KernelEvidence evidence {hot->work, report.validation_rows, report.native_ns, report.fixed_ns};
			auto abi = text ? KernelABI {24U, KernelLayout::VARCHAR_SMALL_DICTIONARY}
			                : KernelABI {21U, KernelLayout::BIGINT_SMALL_DICTIONARY};
			candidate->descriptor =
			    make_shared_ptr<KernelCandidate>(KernelCandidate {hot->graph, epoch + 1, evidence, abi});
		}
	} else if (projection) {
		candidate->projection = EvaluateProjection(context, *hot, report, pages);
		if (candidate->projection) {
			KernelABI abi;
			switch (ProjectionPrograms::Classify(hot->graph)) {
			case ProjectionKind::PAIRED_BANDS:
				abi = {32U, KernelLayout::MIXED_PACKED_LABELS};
				break;
			case ProjectionKind::TEXT_EQUAL:
				abi = {30U, KernelLayout::VARCHAR_EQUAL};
				break;
			case ProjectionKind::WIDE_PRODUCT:
				abi = {25U, KernelLayout::WIDE_PRODUCT_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::DATE_BANDS:
				abi = {27U, KernelLayout::DATE_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::DOUBLE_BANDS:
				abi = {26U, KernelLayout::DOUBLE_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::PACKED_BANDS:
				abi = {23U, KernelLayout::BIGINT_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::MONTH:
				abi = {11U, KernelLayout::DATE_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::PRODUCT:
				abi = {12U, KernelLayout::PRODUCT_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::WIDEN:
				abi = {13U, KernelLayout::INTEGER_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::DATE_DIFFERENCE:
				abi = {14U, KernelLayout::DATE_PAIR_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::DAY_OF_WEEK:
				abi = {16U, KernelLayout::DATE_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::QUARTER:
				abi = {15U, KernelLayout::DATE_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			default:
				throw InternalException("Missing calibrated projection ABI");
			}
			KernelEvidence evidence {hot->work, report.validation_rows, report.native_ns, report.fixed_ns};
			candidate->descriptor =
			    make_shared_ptr<KernelCandidate>(KernelCandidate {hot->graph, epoch + 1, evidence, abi});
		}
	} else {
		candidate->code = EvaluateFilter(context, *hot, report, pages, candidate->cardinality_cost);
	}
	if (candidate->code && hot->graph.IsDirectProbe()) {
		if (!probe) {
			report.status = MaintenanceStatus::UNSUPPORTED;
			return report;
		}
		auto calibration = std::chrono::steady_clock::now();
		// Larger domains replace native hashing, so price the complete join including directory construction.
		double worst = 1;
		for (idx_t rep = 0; rep < 2; rep++) {
			unique_ptr<QueryResult> results[2];
			double ns[2];
			for (idx_t j = 0; j < 2; j++) {
				auto arm = j ^ rep;
				auto begin = std::chrono::steady_clock::now();
				results[arm] = probe(arm ? candidate->code.get() : nullptr);
				ns[arm] = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - begin).count();
			}
			if (!results[0] || !results[1] || results[0]->HasError() || results[1]->HasError() ||
			    !results[0]->Equals(*results[1])) {
				report.status = MaintenanceStatus::INVALID;
				return report;
			}
			report.native_ns += ns[0];
			report.fixed_ns += ns[1];
			worst = std::min(worst, ns[0] > 0 ? 1 - ns[1] / ns[0] : 0.);
		}
		report.calibration_ns =
		    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - calibration)
		        .count();
		report.savings_ns = report.forecast.Estimate(worst);
	}
	if (candidate->code) {
		auto abi = KernelABI::PublishedFilter(candidate->code->Graph(), report.flat_scan);
		if (!abi || candidate->code->Variant() != SetVariant::LINEAR || !candidate->code->Graph().Matches(hot->graph)) {
			report.status = MaintenanceStatus::UNSUPPORTED;
			return report;
		}
		KernelEvidence evidence {hot->work, report.validation_rows, report.native_ns, report.fixed_ns};
		auto descriptor = make_shared_ptr<KernelCandidate>(KernelCandidate {hot->graph, epoch + 1, evidence, *abi});
		descriptor->dictionary_scan = report.dictionary_scan;
		descriptor->small_direct = source == MaintenanceSource::SMALL_DIRECT;
		descriptor->integer_heads = source == MaintenanceSource::INTEGER_HEADS;
		candidate->descriptor = std::move(descriptor);
	}
	report.reserved_jit_bytes = ReservedJitBytes();
	if (limits.lifetime_ns && report.reserved_jit_bytes) {
		report.projected_byte_seconds = double(report.reserved_jit_bytes) * double(*limits.lifetime_ns) / 1e9;
	}
	if (pages) {
		report.worker_peak_rss = pages->last_worker_rss.load();
		report.worker_cpu_ns = pages->worker_cpu_ns.load();
	}
	report.elapsed_ns =
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
	{
		lock_guard<mutex> lock(guard);
		if (epoch != generation) {
			report.status = MaintenanceStatus::CANCELLED;
		} else if (candidate->descriptor) {
			if (limits.peer_ns_per_row) {
				report.savings_ns =
				    report.forecast.GuardSavings(report.savings_ns, *limits.peer_ns_per_row, hot->work.eligible_rows,
				                                 double(report.elapsed_ns) + double(limits.observation_ns));
			}
			if ((limits.max_worker_cpu_ns && report.worker_cpu_ns > *limits.max_worker_cpu_ns) ||
			    (limits.max_wall_ns && report.elapsed_ns > *limits.max_wall_ns) ||
			    (limits.max_worker_rss && report.worker_peak_rss > *limits.max_worker_rss) ||
			    (limits.max_resident_bytes && report.reserved_jit_bytes > *limits.max_resident_bytes) ||
			    (limits.max_byte_seconds &&
			     (!report.projected_byte_seconds || *report.projected_byte_seconds > *limits.max_byte_seconds))) {
				report.status = MaintenanceStatus::RESOURCE_LIMIT;
			} else if (!(report.savings_ns > double(report.elapsed_ns) + double(limits.observation_ns))) {
				report.status = MaintenanceStatus::UNPROFITABLE;
			} else {
				candidate->slot->retention = make_shared_ptr<KernelRetention>(report.reserved_jit_bytes);
				report.retention = candidate->slot->retention;
				report.version = ++generation;
				ready = candidate;
				report.status = MaintenanceStatus::PUBLISHED;
			}
		}
	}
	return report;
}
AutomaticMaintenance::AutomaticMaintenance(ClientContext &ctx, Family kind, idx_t count, MaintenanceLimits budget,
                                           bool reverse_p)
    : origin(ctx), catalog(KernelCatalog::Get(ctx, kind)), family(kind), train_pairs(count), reverse(reverse_p),
      limits(budget) {
	if (count < 2 || count > 64 || catalog->LiveSlots()) {
		throw InvalidInputException("Automatic maintenance needs a fresh catalog and 2 to 64 training pairs");
	}
}
void KernelCatalog::RetireIfCurrent(const MaintenanceReport &publication) {
	shared_ptr<KernelVersion> old;
	lock_guard<mutex> lock(guard);
	if (ready && publication.retention && publication.retention == ready->slot->retention) {
		old = RetireLocked(false);
	}
}
AutomaticMaintenance::~AutomaticMaintenance() {
	if (phase == Phase::VERIFY) {
		catalog->RetireIfCurrent(report);
	}
}
namespace {
// The same probe contract observes native work and calibrates without publishing a lease.
class DirectTrial final : public FilterKernel {
public:
	DirectTrial(FilterWork &sample, mutex &lock, unique_ptr<CompiledFilter> code_p, bool small_p)
	    : work(sample), guard(lock), small(small_p), code(std::move(code_p)) {
	}
	bool ExpandDirectDomain() const override {
		return !small;
	}
	idx_t Id() const override {
		return code ? 1 : 0;
	}
	const char *Implementation() const override {
		return "direct_trial";
	}
	std::optional<idx_t> TrySelect(const DataChunk &, SelectionVector &) const override {
		return std::nullopt;
	}
	std::optional<idx_t> TryDirect(const Vector &keys, array_ptr<const uint64_t> table, int32_t lower, Vector &pointers,
	                               SelectionVector &out, optional_ptr<SelectionVector> mapping,
	                               std::optional<array_ptr<bool>> flags, idx_t domain) const override {
		const bool compact = (!flags ? table.size() : domain) <= PerfectHashJoinTable::DefaultRowCapacity();
		if (!code || compact != small || (small && flags)) {
			return std::nullopt;
		}
		auto result = code->TryDirect(keys, table, lower, pointers, out, mapping, flags, domain);
		if (result) {
			lock_guard<mutex> lock(guard);
			work.Add(keys.size(), *result, true, 0);
		}
		return result;
	}
	void RecordBoundary(idx_t rows, idx_t hits, uint64_t ns) const override {
		if (!code) {
			lock_guard<mutex> lock(guard);
			work.Add(rows, hits, true, ns);
		}
	}

private:
	FilterWork &work;
	mutex &guard;
	const bool small;
	unique_ptr<CompiledFilter> code;
};

void InstallDirect(ClientContext &context, FilterWork &work, mutex &guard, optional_ptr<const CompiledFilter> code,
                   shared_ptr<KernelCatalog> catalog, bool small) {
	FilterExperiment::EnableBoundary(
	    context,
	    [&, code, catalog, small] {
		    std::optional<KernelSnapshot> snapshot;
		    if (catalog) {
			    snapshot = catalog->Capture();
		    }
		    return [&, code, catalog, snapshot, small](const Expression &expr) -> unique_ptr<FilterKernel> {
			    auto binding = FilterBinding::LowerRow(expr);
			    if (!binding || !binding->Graph().IsDirectProbe()) {
				    return nullptr;
			    }
			    if (catalog) {
				    auto match = snapshot->LookupBinding(*binding);
				    return match ? catalog->Bind(*snapshot, *match, std::move(*binding)) : nullptr;
			    }
			    return make_uniq<DirectTrial>(work, guard, code ? code->Rebind(std::move(*binding)) : nullptr, small);
		    };
	    },
	    true);
}
} // namespace
static std::optional<AggregateExperiment::RankMode> RankModeFor(MaintenanceFamily family) {
	using Mode = AggregateExperiment::RankMode;
	switch (family) {
	case MaintenanceFamily::RANK:
		return Mode::ANY;
	case MaintenanceFamily::INLINE_KEYS:
		return Mode::INLINE_KEYS;
	case MaintenanceFamily::BUFFERED_KEYS:
		return Mode::BUFFERED_KEYS;
	case MaintenanceFamily::ENCODED_TOP:
		return Mode::ENCODED_TOP;
	case MaintenanceFamily::SCALAR_ORDER:
		return Mode::SCALAR_ORDER;
	case MaintenanceFamily::PAIR_ORDER:
		return Mode::PAIR_ORDER;
	case MaintenanceFamily::DATE_ORDER:
		return Mode::DATE_ORDER;
	case MaintenanceFamily::WIDE_PAIR:
		return Mode::WIDE_PAIR;
	case MaintenanceFamily::NARROW_SUFFIX:
		return Mode::NARROW_SUFFIX;
	case MaintenanceFamily::BYTE_BUCKET:
		return Mode::BYTE_BUCKET;
	case MaintenanceFamily::TAIL_HEAP:
		return Mode::TAIL_HEAP;
	case MaintenanceFamily::MIXED_RADIX:
		return Mode::MIXED_RADIX;
	case MaintenanceFamily::ORDERED_BIN:
		return Mode::ORDERED_BIN;
	case MaintenanceFamily::NULL_SLICE:
		return Mode::NULL_SLICE;
	case MaintenanceFamily::MONOTONE_SLICE:
		return Mode::MONOTONE_SLICE;
	case MaintenanceFamily::DATE_EDGE:
		return Mode::DATE_EDGE;
	case MaintenanceFamily::REVERSE_BIN:
		return Mode::REVERSE_BIN;
	case MaintenanceFamily::COMPACT_PREFIX:
		return Mode::COMPACT_PREFIX;
	case MaintenanceFamily::TEXT_ORDER:
		return Mode::TEXT_ORDER;
	case MaintenanceFamily::MERGE_OFFSET:
		return Mode::MERGE_OFFSET;
	default:
		return std::nullopt;
	}
}
void AutomaticMaintenance::Install(ClientContext &context) {
	if (IsDirect()) {
		work = {};
		InstallDirect(context, work, work_lock, nullptr, phase == Phase::TRAIN ? nullptr : catalog,
		              family == Family::SMALL_DIRECT_JOIN);
		return;
	}
	if (phase == Phase::TRAIN) {
		if (family == Family::FILTER) {
			FilterObservation::Enable(context);
		} else if (IsScan()) {
			scans.clear();
			// Keep one accumulator per graph. Merge each executor once, including late Parquet row groups.
			struct ScanSample {
				shared_ptr<HotFilter> target;
				shared_ptr<mutex> guard;
				FilterWork work;
				~ScanSample() {
					lock_guard<mutex> lock(*guard);
					target->work.Accumulate(work);
				}
			};
			auto guard = make_shared_ptr<mutex>();
			FilterExperiment::ObserveScans(
			    context,
			    [this, guard](const Expression &expr) -> shared_ptr<FilterWork> {
				    auto binding = FilterBinding::LowerScan(expr);
				    if (!binding) {
					    return nullptr;
				    }
				    auto &graph = binding->Graph();
				    if (family == Family::TEXT_SCAN || family == Family::CONTAINS_SCAN) {
					    if (family == Family::TEXT_SCAN ? !graph.IsVarcharEquality() : !graph.IsContains()) {
						    return nullptr;
					    }
				    } else if (family == Family::DOUBLE_SCAN) {
					    if (!graph.IsDoubleThreshold()) {
						    return nullptr;
					    }
				    } else if (!graph.IsBigIntThreshold() ||
				               graph.GetRegion().nodes[2].operation == ExpressionType::COMPARE_LESSTHAN) {
					    return nullptr;
				    }
				    lock_guard<mutex> lock(*guard);
				    auto found = std::find_if(scans.begin(), scans.end(), [&](const shared_ptr<HotFilter> &entry) {
					    return entry->graph.Matches(binding->Graph());
				    });
				    if (found == scans.end()) {
					    if (scans.size() >= 64) {
						    return nullptr;
					    }
					    scans.push_back(make_shared_ptr<HotFilter>(HotFilter {binding->Graph(), 0, {}}));
					    found = scans.end() - 1;
				    }
				    auto sample = make_shared_ptr<ScanSample>();
				    sample->guard = guard;
				    sample->target = *found;
				    return shared_ptr<FilterWork>(sample, &sample->work);
			    },
			    family == Family::TEXT_SCAN || family == Family::CONTAINS_SCAN);
		} else if (IsProjection()) {
			ProjectionObservation::Enable(context, limits.projection_timed_blocks);
		} else {
			work = {};
			if (RankModeFor(family).has_value()) {
				AggregateExperiment::ObserveRank(
				    context,
				    [this](const FilterWork &local) {
					    lock_guard<mutex> guard(work_lock);
					    work.Accumulate(local);
				    },
				    *RankModeFor(family));
			} else {
				auto observe = [this](idx_t rows, uint64_t ns) {
					lock_guard<mutex> guard(work_lock);
					work.Add(rows, rows, true, ns);
				};
				if (family == Family::GROUP_SUM || family == Family::GROUP_COUNT) {
					AggregateExperiment::ObserveGroups(
					    context, observe, family == Family::GROUP_SUM ? BigIntReduction::SUM : BigIntReduction::COUNT);
				} else {
					AggregateExperiment::ObserveShared(context, observe, family == Family::TEXT_EXTREMA);
				}
			}
		}
	} else if (family == Family::FILTER && limits.filter_setup_work) {
		KernelCatalog::EnableCosting(context, *limits.filter_setup_work);
	} else if (family == Family::FILTER) {
		KernelCatalog::EnableExperiment(context);
	} else if (IsScan()) {
		EnableFilterExperiment(context, false, true, family);
	} else if (IsProjection()) {
		auto code = catalog->AcquireProjection(report.selected->graph);
		if (!code) {
			throw InvalidInputException("Projection version expired");
		}
		ProjectionExperiment::Enable(context, std::move(code));
	} else {
		aggregate = catalog->AcquireSummary(report.version);
		if (!aggregate) {
			throw InvalidInputException("Aggregate or rank version expired");
		}
		if (family == Family::GROUP_SUM || family == Family::GROUP_COUNT) {
			AggregateExperiment::EnableMany(context,
			                                {CompileBigIntAggregate(BigIntReduction::HOST_COUNT_STAR), aggregate});
		} else if (RankModeFor(family).has_value()) {
			AggregateExperiment::EnableRank(context, aggregate, *RankModeFor(family));
		} else {
			AggregateExperiment::EnableShared(context, aggregate);
		}
	}
}
void AutomaticMaintenance::Uninstall(ClientContext &context) {
	if (IsScan() || IsDirect()) {
		FilterExperiment::Disable(context);
	} else if (family != Family::FILTER && !IsProjection()) {
		AggregateExperiment::Disable(context);
	} else if (phase == Phase::TRAIN) {
		if (family == Family::FILTER) {
			FilterObservation::Disable(context);
		} else {
			ProjectionObservation::Disable(context);
		}
	} else if (family == Family::FILTER) {
		FilterExperiment::Disable(context);
	} else {
		ProjectionExperiment::Disable(context);
	}
}
void AutomaticMaintenance::Cool() {
	phase = Phase::COOLDOWN;
	cooldown = train_pairs;
	window = {};
	window_hits = 0;
	aggregate.reset();
}
void AutomaticMaintenance::Submit(const Replay &execute, uint64_t noise_ns) {
	SubmitOn(origin, execute, noise_ns);
}
void AutomaticMaintenance::SubmitOn(ClientContext &context, const Replay &execute, uint64_t noise_ns,
                                    const Replay &calibrate) {
	if (calibrate && family != Family::SMALL_DIRECT_JOIN) {
		throw InvalidInputException("Independent replay requires small directory");
	}
	if (KernelCatalog::Get(context, family) != catalog) {
		throw InvalidInputException("Foreign automatic maintenance context");
	}
	using Clock = std::chrono::steady_clock;
	if (phase == Phase::STOPPED) {
		throw InvalidInputException("Stopped maintenance cycle");
	}
	if (phase == Phase::COOLDOWN) {
		auto native = execute();
		if (!native || native->HasError()) {
			throw InvalidInputException("Failed native cooldown query");
		}
		if (!--cooldown) {
			phase = Phase::TRAIN;
		}
		return;
	}
	if (phase == Phase::VERIFY && (!report.retention || report.retention->Released())) {
		Cool();
		SubmitOn(context, execute, noise_ns);
		return;
	}
	unique_ptr<QueryResult> results[2];
	uint64_t elapsed[2];
	auto before = catalog->ExecutedRows(report);
	for (idx_t j = 0; j < 2; j++) {
		auto arm = j ^ (window.pairs % 2) ^ reverse;
		auto begin = Clock::now();
		if (arm) {
			Install(context);
		}
		bool priced = false;
		try {
			if (arm && phase == Phase::VERIFY && limits.operator_setup_work) {
				using Target = FilterExperiment::Target;
				if (!IsDirect() && !IsProjection() && family != Family::SUMMARY) {
					throw InvalidInputException("Unsupported operator pricing");
				}
				auto target = IsDirect() ? Target::JOIN : IsProjection() ? Target::PROJECTION : Target::SUMMARY;
				FilterExperiment::EnableOperatorPricing(context, target,
				                                        catalog->OperatorPrice(report, *limits.operator_setup_work));
				priced = true;
			}
			results[arm] = execute();
		} catch (...) {
			if (priced) {
				FilterExperiment::DisableOperatorPricing(context);
			}
			if (arm) {
				Uninstall(context);
			}
			throw;
		}
		if (priced) {
			FilterExperiment::DisableOperatorPricing(context);
		}
		if (arm) {
			Uninstall(context);
		}
		elapsed[arm] = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count();
	}
	if (!results[0] || !results[1] || results[0]->HasError() || results[1]->HasError() ||
	    !results[0]->Equals(*results[1])) {
		if (phase == Phase::VERIFY) {
			review = catalog->Review(report, {window.sequence + 1, 0, 0, 0, 0, false});
		}
		aggregate.reset();
		phase = Phase::STOPPED;
		throw InvalidInputException("Maintenance differential failed");
	}
	window.pairs++;
	window.native_ns += elapsed[0];
	window.specialized_ns += elapsed[1];
	window.noise_ns = MaxValue<uint64_t>(window.noise_ns, noise_ns);
	if (phase == Phase::TRAIN) {
		auto merge_start = Clock::now();
		if (IsScan()) {
			WorkloadProfile local;
			for (auto &entry : scans) {
				local.Merge(entry->graph, 0, entry->work);
			}
			for (auto &entry : local.Entries()) {
				catalog->Commit(entry.graph, 0, entry.work);
			}
			scans.clear();
		}
		if (work.rows && IsDirect()) {
			auto binding = FilterBinding::LowerRow(*FilterExperiment::DirectPredicate());
			if (!binding) {
				throw InternalException("Missing direct probe contract");
			}
			catalog->Commit(binding->Graph(), 0, work);
		} else if (work.rows) {
			auto graph = RankModeFor(family).has_value() ? ProgramBuilder::RankedKeys()
			             : family == Family::GROUP_COUNT ? ProgramBuilder::GroupedCount()
			             : family == Family::GROUP_SUM
			                 ? ProgramBuilder::GroupedSum()
			                 : ProgramBuilder::DictionarySummary(
			                       family == Family::TEXT_EXTREMA ? LogicalTypeId::VARCHAR : LogicalTypeId::BIGINT);
			catalog->Commit(graph, 0, work);
		}
		window.specialized_ns +=
		    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - merge_start).count();
		if (window.pairs < train_pairs) {
			return;
		}
		auto source = family == Family::SMALL_DIRECT_JOIN ? MaintenanceSource::SMALL_DIRECT
		              : family == Family::SCAN            ? MaintenanceSource::FLAT_SCAN
		              : family == Family::FILTER          ? MaintenanceSource::OBSERVED
		              : IsProjection()                    ? MaintenanceSource::PROJECTION
		                                                  : MaintenanceSource::REPLAY;
		auto budget = limits;
		if (window.specialized_ns > window.native_ns) {
			auto cost = window.specialized_ns - window.native_ns;
			budget.observation_ns += MinValue<uint64_t>(cost, UINT64_MAX - budget.observation_ns);
		}
		training = window;
		auto prepare_start = Clock::now();
		KernelCatalog::DirectReplay validate;
		if (IsDirect()) {
			validate = [&](optional_ptr<const CompiledFilter> code) -> unique_ptr<QueryResult> {
				auto &replay = calibrate ? calibrate : execute;
				if (!code) {
					return replay();
				}
				FilterWork sample;
				InstallDirect(context, sample, work_lock, code, nullptr, family == Family::SMALL_DIRECT_JOIN);
				unique_ptr<QueryResult> result;
				try {
					result = replay();
				} catch (...) {
					FilterExperiment::Disable(context);
					throw;
				}
				FilterExperiment::Disable(context);
				if (!sample.rows) {
					return nullptr;
				}
				return result;
			};
		}
		report = catalog->RunMaintenance(context, source, train_pairs, budget, validate);
		preparation_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - prepare_start).count();
		window = {};
		if (report.status == MaintenanceStatus::PUBLISHED) {
			phase = Phase::VERIFY;
		} else {
			Cool();
		}
		return;
	}
	auto after = catalog->ExecutedRows(report);
	auto rows = aggregate ? aggregate->accepted.load() : after >= before ? after - before : 0;
	aggregate.reset();
	hits += rows;
	window_hits += rows;
	if (window.pairs < 2) {
		return;
	}
	window.sequence++;
	last = window;
	if (!window_hits) {
		window = {window.sequence, 0, 0, 0, 0};
	}
	review = catalog->Review(report, window);
	window = {window.sequence, 0, 0, 0, 0};
	window_hits = 0;
	if (review != ReviewStatus::KEPT && review != ReviewStatus::WATCH) {
		Cool();
	}
}
} // namespace selfevol
} // namespace duckdb
