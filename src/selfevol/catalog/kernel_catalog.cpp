#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/selfevol/feedback/filter_observation.hpp"
#include "duckdb/selfevol/maintenance/kernel_evaluation.hpp"
#include "duckdb/selfevol/maintenance/set_cost.hpp"
#include "duckdb/selfevol/feedback/projection_observation.hpp"
#include <chrono>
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
			writer.WriteValue(int64_t(j % 103) - 51);
		}
	}
	ClusteredAggrState state;
	state.Initialize();
	GroupScratch scratch;
	scratch.slots.resize(groups);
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
			for (idx_t j = 0; j < run.count; j++) {
				sum += values[run.sel ? run.sel[j] : j].GetValue();
			}
			expected[run.gid] += (uint64_t(sum) << 24) + (run.count << 12) + run.count;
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
	bool Pack(const Vector &left, const Vector &right, uint64_t mask, array_ptr<uint64_t> out) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined ranked keys");
		}
		return owner->summary->Pack(left, right, mask, out);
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
		return owner->projection->TryProject(input, slots, result);
	}
	std::optional<idx_t> TryResidual(const DataChunk &input, const vector<idx_t> &slots, const vector<Value> &constants,
	                                 SelectionVector &out) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined projection version");
		}
		return owner->projection->TryResidual(input, slots, constants, out);
	}
	bool TryProjectBatch(const DataChunk &input, const vector<idx_t> &slots, const vector<Value> &constants,
	                     const vector<reference<Vector>> &outputs) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined projection version");
		}
		return owner->projection->TryProjectBatch(input, slots, constants, outputs);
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

idx_t KernelLease::Id() const {
	return owner->descriptor->version;
}

shared_ptr<const KernelCandidate> KernelSnapshot::Lookup(const Program &graph) const {
	if (!version || version->unsafe.load() || !version->descriptor->SupportsFilter(graph)) {
		return nullptr;
	}
	return version->descriptor;
}

namespace {
// The cache owns the instance lifetime even when callers retain the catalog.
class CatalogOwner final : public ObjectCacheEntry {
public:
	~CatalogOwner() override {
		catalog->Retire(true);
	}
	string GetObjectType() override {
		return "selfevol.catalog.v2";
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}
	shared_ptr<KernelCatalog> catalog = make_shared_ptr<KernelCatalog>();
};
} // namespace

shared_ptr<KernelCatalog> KernelCatalog::Get(ClientContext &context) {
	auto entry = ObjectCache::GetObjectCache(context).GetOrCreateObject("selfevol.catalog.v2",
	                                                                    [] { return make_shared_ptr<CatalogOwner>(); });
	if (entry->GetObjectType() != "selfevol.catalog.v2") {
		throw InternalException("Unexpected self evolution catalog entry");
	}
	return shared_ptr_cast<ObjectCacheEntry, CatalogOwner>(entry)->catalog;
}

static void EnableFilterExperiment(ClientContext &context, bool boundary, bool scan) {
	auto catalog = KernelCatalog::Get(context);
	FilterExperiment::Capture capture = [catalog, boundary, scan]() {
		auto snapshot = catalog->Capture();
		return [catalog, snapshot, boundary, scan](const Expression &expr) -> unique_ptr<FilterKernel> {
			if (scan && expr.GetExpressionType() != ExpressionType::CONJUNCTION_AND &&
			    expr.GetExpressionType() != ExpressionType::BOUND_FUNCTION &&
			    expr.GetExpressionType() != ExpressionType::COMPARE_GREATERTHAN) {
				return nullptr;
			}
			auto binding = scan ? FilterBinding::LowerScan(expr) : FilterBinding::Lower(expr);
			if (!binding || (boundary && !binding->Graph().IsOrderedPair()) ||
			    (scan && !binding->Graph().IsDictionaryPredicate() && !binding->Graph().IsDoubleThreshold())) {
				return nullptr;
			}
			auto candidate = snapshot.Lookup(binding->Graph());
			if (!candidate) {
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

unique_ptr<KernelLease> KernelCatalog::Bind(const KernelSnapshot &snapshot, const KernelCandidate &candidate,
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
	return unique_ptr<KernelLease>(new KernelLease(version, std::move(bound)));
}

unique_ptr<KernelLease> KernelCatalog::Acquire(FilterBinding binding) {
	auto snapshot = Capture();
	auto candidate = snapshot.Lookup(binding.Graph());
	if (!candidate) {
		return nullptr;
	}
	return Bind(snapshot, *candidate, std::move(binding));
}

std::optional<idx_t> KernelLease::TrySelect(const DataChunk &input, SelectionVector &output) const {
	if (owner->unsafe.load()) {
		throw InvalidInputException("Quarantined filter version");
	}
	if (bound->Graph().IsDoubleThreshold() &&
	    (input.ColumnCount() != 1 || !input.data[0].GetBufferRef() || input.size() < 256 || input.size() % 16 ||
	     input.data[0].GetVectorType() != VectorType::FLAT_VECTOR ||
	     !FlatVector::Validity(input.data[0]).CannotHaveNull())) {
		return std::nullopt;
	}
	return bound->TrySelect(input, output, true);
}

std::optional<idx_t> KernelLease::TryCount(const DataChunk &input, std::optional<idx_t> selected) const {
	if (owner->unsafe.load()) {
		throw InvalidInputException("Quarantined filter version");
	}
	return bound->TryCount(input, owner->cardinality_cost.get(), selected);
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
                                                std::optional<idx_t> reuse_limit, MaintenanceLimits limits) {
	if (Get(context).get() != this) {
		throw InvalidInputException("Foreign maintenance context");
	}
	MaintenanceReport report;
	report.limits = limits;
	if ((limits.lifetime_ns && !*limits.lifetime_ns) ||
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
		if (source == MaintenanceSource::REPLAY) {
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
		if (auto entry = window.HottestNative()) {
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
		if (ready && ready->descriptor->graph.Matches(hot->graph)) {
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
	}
	// The task mutex is never acquired by lookup, binding or query execution.
	if (hot->graph.IsGroupedSum()) {
		auto started = std::chrono::steady_clock::now();
		candidate->summary = CompileBigIntAggregate(BigIntReduction::SUM, pages);
		auto calibration = std::chrono::steady_clock::now();
		report.compilation_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(calibration - started).count();
		auto gain = CalibrateGroups(*candidate->summary, report);
		report.calibration_ns =
		    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - calibration)
		        .count();
		report.savings_ns = report.forecast.Estimate(gain);
		KernelEvidence evidence {hot->work, report.validation_rows, report.native_ns, report.fixed_ns};
		KernelABI abi {29U, KernelLayout::BIGINT_GROUPED_SUM};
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
		KernelABI abi {28U, KernelLayout::BIGINT_RANKED_KEYS};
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
			switch (ProjectionExperiment::Classify(hot->graph)) {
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
	if (candidate->code) {
		auto abi = KernelABI::PublishedFilter(candidate->code->Graph());
		if (!abi || candidate->code->Variant() != SetVariant::LINEAR || !candidate->code->Graph().Matches(hot->graph)) {
			report.status = MaintenanceStatus::UNSUPPORTED;
			return report;
		}
		KernelEvidence evidence {hot->work, report.validation_rows, report.native_ns, report.fixed_ns};
		candidate->descriptor =
		    make_shared_ptr<KernelCandidate>(KernelCandidate {hot->graph, epoch + 1, evidence, *abi});
	}
	report.reserved_jit_bytes = ReservedJitBytes();
	if (limits.lifetime_ns && report.reserved_jit_bytes) {
		report.projected_byte_seconds = double(report.reserved_jit_bytes) * double(*limits.lifetime_ns) / 1e9;
	}
	if (pages) {
		report.worker_peak_rss = pages->last_worker_rss.load();
	}
	report.elapsed_ns =
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
	{
		lock_guard<mutex> lock(guard);
		if (epoch != generation) {
			report.status = MaintenanceStatus::CANCELLED;
		} else if (candidate->descriptor) {
			if (limits.max_byte_seconds &&
			    (!report.projected_byte_seconds || *report.projected_byte_seconds > *limits.max_byte_seconds)) {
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
} // namespace selfevol
} // namespace duckdb
