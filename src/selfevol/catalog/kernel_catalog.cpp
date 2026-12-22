#include "duckdb/selfevol/catalog/kernel_catalog.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/exception.hpp"
#include <chrono>
#include "duckdb/execution/perfect_hash_join_table.hpp"
#include "duckdb/common/clustered_aggregate.hpp"
#include "duckdb/selfevol/kernel/aggregate.hpp"

namespace duckdb {
namespace selfevol {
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
	KernelArtifact artifact;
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

class SummaryLease final : public BigIntAggregateKernel {
public:
	explicit SummaryLease(shared_ptr<KernelVersion> owner_p)
	    : BigIntAggregateKernel(owner_p->artifact.summary->operation), owner(std::move(owner_p)) {
	}
	std::optional<int64_t> Partial(const Vector &, optional_ptr<idx_t>) const override {
		return std::nullopt;
	}
	idx_t ProbeGroups(array_ptr<const uint64_t> keys, array_ptr<sel_t> reps, array_ptr<sel_t> ids) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined group probe");
		}
		return owner->artifact.summary->ProbeGroups(keys, reps, ids);
	}
	bool Group(const Vector &input, const sel_t *dict, const uint64_t *ht, GroupScratch &scratch) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined grouped sum");
		}
		return owner->artifact.summary->Group(input, dict, ht, scratch);
	}
	std::optional<idx_t> Compact(const Vector &input, array_ptr<int64_t> out, bool descending,
	                             int64_t cutoff) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined ranked keys");
		}
		return owner->artifact.summary->Compact(input, out, descending, cutoff);
	}
	bool Window(ExpressionType type, idx_t first, array_ptr<const idx_t> starts, array_ptr<const idx_t> ends,
	            idx_t argument, array_ptr<int64_t> out) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined window kernel");
		}
		return owner->artifact.summary->Window(type, first, starts, ends, argument, out);
	}
	bool Pack(const Vector &left, const Vector &right, uint64_t mask, array_ptr<uint64_t> out) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined ranked keys");
		}
		return owner->artifact.summary->Pack(left, right, mask, out);
	}
	std::optional<idx_t> BeforePair(const Vector &a, const Vector &b, int64_t x, int64_t y, bool desc_x, bool desc_y,
	                                bool null_first, bool cutoff_null, SelectionVector &out) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined ranked keys");
		}
		return owner->artifact.summary->BeforePair(a, b, x, y, desc_x, desc_y, null_first, cutoff_null, out);
	}
	idx_t RankEncoded(array_ptr<const string_t> input, array_ptr<const string_t> prior,
	                  array_ptr<sel_t> order) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined ranked keys");
		}
		return owner->artifact.summary->RankEncoded(input, prior, order);
	}
	bool Rank(const Vector &input, array_ptr<int64_t> keys, bool descending) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined ranked keys");
		}
		return owner->artifact.summary->Rank(input, keys, descending);
	}
	std::optional<uint64_t> Present(array_ptr<const sel_t> indices) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined dictionary extrema");
		}
		return owner->artifact.summary->Present(indices);
	}
	std::optional<DictionarySummary> Summarize(const Vector &input) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined dictionary summary");
		}
		return owner->artifact.summary->Summarize(input);
	}

private:
	shared_ptr<KernelVersion> owner;
};
shared_ptr<BigIntAggregateKernel> KernelCatalog::AcquireSummary(idx_t version) {
	auto snapshot = Capture();
	auto &current = snapshot.version;
	if (!current || !current->artifact.summary || current->unsafe.load() ||
	    current->artifact.descriptor->version != version) {
		return nullptr;
	}
	return make_shared_ptr<SummaryLease>(current);
}

class ProjectionLease final : public ProjectionKernel {
public:
	explicit ProjectionLease(shared_ptr<KernelVersion> owner_p) : owner(std::move(owner_p)) {
	}
	const Program &Graph() const override {
		return owner->artifact.projection->Graph();
	}
	bool TryProject(const DataChunk &input, const vector<idx_t> &slots, Vector &result) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined projection version");
		}
		return owner->Record(owner->artifact.projection->TryProject(input, slots, result), input.size());
	}
	std::optional<idx_t> TryResidual(const DataChunk &input, const vector<idx_t> &slots, const vector<Value> &constants,
	                                 SelectionVector &out) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined projection version");
		}
		return owner->Record(owner->artifact.projection->TryResidual(input, slots, constants, out), input.size());
	}
	bool MapPayload(const Vector &mask, const Vector &values, Vector &out) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined projection version");
		}
		return owner->artifact.projection->MapPayload(mask, values, out);
	}
	bool TryProjectBatch(const DataChunk &input, const vector<idx_t> &slots, const vector<Value> &constants,
	                     const vector<reference<Vector>> &outputs) const override {
		if (owner->unsafe.load()) {
			throw InvalidInputException("Quarantined projection version");
		}
		return owner->Record(owner->artifact.projection->TryProjectBatch(input, slots, constants, outputs),
		                     input.size());
	}

private:
	shared_ptr<KernelVersion> owner;
};

shared_ptr<const ProjectionKernel> KernelCatalog::AcquireProjection(const Program &graph) {
	auto snapshot = Capture();
	auto &version = snapshot.version;
	if (!version || !version->artifact.projection || version->unsafe.load() ||
	    !version->artifact.projection->Graph().Matches(graph)) {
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
	return owner->artifact.descriptor->version;
}

shared_ptr<const KernelCandidate> KernelSnapshot::Lookup(const Program &graph) const {
	if (!version || version->unsafe.load() || !version->artifact.descriptor->SupportsFilter(graph)) {
		return nullptr;
	}
	return version->artifact.descriptor;
}

shared_ptr<const KernelCandidate> KernelSnapshot::LookupBinding(FilterBinding &binding) const {
	auto exact = Lookup(binding.Graph());
	if (exact || !version || !binding.IsSmallIntSet()) {
		return exact;
	}
	auto candidate = Lookup(version->artifact.descriptor->graph);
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
	if (!version || version->slot->count != live || version->artifact.descriptor.get() != &candidate ||
	    version->unsafe.load() || !candidate.SupportsFilter(binding.Graph())) {
		return nullptr;
	}
	// Rebind compares the entire graph after column resolution.
	auto bound = version->artifact.code->Rebind(std::move(binding));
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
	return !owner->artifact.descriptor->small_direct && !ProbeIntegerHeads();
}
bool LeasedFilterKernel::ProbeIntegerHeads() const {
	return owner->artifact.descriptor->integer_heads;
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

std::optional<idx_t> LeasedFilterKernel::TryDirect(const Vector &keys, array_ptr<const uint64_t> directory,
                                                   int32_t lower, Vector &pointers, SelectionVector &out,
                                                   optional_ptr<SelectionVector> mapping,
                                                   std::optional<array_ptr<bool>> flags, idx_t domain) const {
	if (owner->unsafe.load()) {
		throw InvalidInputException("Quarantined direct probe");
	}
	auto small = (!flags ? directory.size() : domain) <= PerfectHashJoinTable::DefaultRowCapacity();
	if (ProbeIntegerHeads() || small != owner->artifact.descriptor->small_direct || (small && flags)) {
		return std::nullopt;
	}
	return owner->Record(bound->TryDirect(keys, directory, lower, pointers, out, mapping, flags, domain), keys.size());
}
std::optional<idx_t> LeasedFilterKernel::TrySelect(const DataChunk &input, SelectionVector &output) const {
	if (owner->unsafe.load()) {
		throw InvalidInputException("Quarantined filter version");
	}
	if ((bound->Graph().IsDoubleThreshold() ||
	     (bound->Graph().IsBigIntThreshold() &&
	      owner->artifact.descriptor->abi.layout == KernelLayout::FLAT_ALL_VALID)) &&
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
	auto result = bound->TryCount(input, owner->artifact.cardinality_cost.get(), selected, &generic);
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
	    ready->artifact.descriptor->version != publication.version) {
		throw InvalidInputException("Stale operator price");
	}
	auto &candidate = *ready->artifact.descriptor;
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
	    publication.version != current->artifact.descriptor->version) {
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

shared_ptr<KernelVersion> KernelCatalog::Reserve(idx_t epoch, MaintenanceSource source, bool can_amortize,
                                                 MaintenanceReport &report) {
	const auto &limits = report.limits;
	const auto &graph = report.selected->graph;
	// Destruction of expired code must run outside the catalog lock.
	shared_ptr<KernelVersion> expired;
	lock_guard<mutex> lock(guard);
	if (epoch != generation) {
		report.status = MaintenanceStatus::CANCELLED;
		return nullptr;
	}
	expired = ExpireLocked();
	if (expired) {
		report.status = MaintenanceStatus::CANCELLED;
		return nullptr;
	}
	if (ready && ready->artifact.descriptor->integer_heads == (source == MaintenanceSource::INTEGER_HEADS) &&
	    ready->artifact.descriptor->small_direct == (source == MaintenanceSource::SMALL_DIRECT) &&
	    ready->artifact.descriptor->dictionary_scan == report.dictionary_scan &&
	    ready->artifact.descriptor->graph.Matches(graph) &&
	    (!graph.IsBigIntThreshold() ||
	     report.flat_scan == (ready->artifact.descriptor->abi.layout == KernelLayout::FLAT_ALL_VALID))) {
		report.status = MaintenanceStatus::REUSED;
		report.version = ready->artifact.descriptor->version;
		return nullptr;
	}
	if (LiveSlots()) {
		report.status = MaintenanceStatus::FULL;
		return nullptr;
	}
	if (!can_amortize) {
		report.status = MaintenanceStatus::UNPROFITABLE;
		return nullptr;
	}
	auto candidate = make_shared_ptr<KernelVersion>();
	candidate->lifetime_ns = limits.lifetime_ns;
	candidate->slot = make_uniq<KernelSlot>(live);
	return candidate;
}

void KernelCatalog::Publish(idx_t epoch, const shared_ptr<KernelVersion> &candidate, KernelArtifact artifact,
                            MaintenanceReport &report) {
	lock_guard<mutex> lock(guard);
	if (epoch != generation) {
		report.status = MaintenanceStatus::CANCELLED;
		return;
	}
	if (!artifact.descriptor) {
		return;
	}
	if (candidate->slot->count != live || ready || artifact.descriptor->version != epoch + 1) {
		throw InternalException("Invalid kernel publication");
	}
	candidate->artifact = std::move(artifact);
	candidate->slot->retention = make_shared_ptr<KernelRetention>(report.reserved_jit_bytes);
	report.retention = candidate->slot->retention;
	report.version = ++generation;
	ready = candidate;
	report.status = MaintenanceStatus::PUBLISHED;
}

void KernelCatalog::RetireIfCurrent(const MaintenanceReport &publication) {
	shared_ptr<KernelVersion> old;
	lock_guard<mutex> lock(guard);
	if (ready && publication.retention && publication.retention == ready->slot->retention) {
		old = RetireLocked(false);
	}
}
} // namespace selfevol
} // namespace duckdb
