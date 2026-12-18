#include "duckdb/common/exception.hpp"
#include "duckdb/selfevol/feedback/filter_observation.hpp"
#include "duckdb/selfevol/maintenance/kernel_evaluation.hpp"
#include <chrono>

namespace duckdb {
namespace selfevol {
struct KernelSlot {
	explicit KernelSlot(shared_ptr<std::atomic<idx_t>> count_p) : count(std::move(count_p)) {
		++*count;
	}
	~KernelSlot() {
		--*count;
	}
	KernelSlot(const KernelSlot &) = delete;
	shared_ptr<std::atomic<idx_t>> count;
};

struct KernelVersion {
	// Destroy executable code before returning the reservation.
	unique_ptr<KernelSlot> slot;
	unique_ptr<CompiledFilter> code;
	shared_ptr<const KernelCandidate> descriptor;
	std::atomic<bool> unsafe {false};
};

idx_t KernelLease::Id() const {
	return owner->descriptor->version;
}

shared_ptr<const KernelCandidate> KernelSnapshot::Lookup(const Program &graph) const {
	if (!version || version->unsafe.load() || !version->descriptor->graph.Matches(graph)) {
		return nullptr;
	}
	return version->descriptor;
}

shared_ptr<KernelCatalog> KernelCatalog::Get(ClientContext &context) {
	auto entry = ObjectCache::GetObjectCache(context).GetOrCreateObject(
	    "selfevol.filter.v1", [] { return make_shared_ptr<KernelCatalog>(); });
	return shared_ptr_cast<ObjectCacheEntry, KernelCatalog>(entry);
}

void KernelCatalog::EnableExperiment(ClientContext &context) {
	auto catalog = Get(context);
	FilterExperiment::Enable(context, [catalog]() {
		auto snapshot = catalog->Capture();
		return [catalog, snapshot](const Expression &expr) -> unique_ptr<FilterKernel> {
			auto binding = FilterBinding::Lower(expr);
			if (!binding) {
				return nullptr;
			}
			auto candidate = snapshot.Lookup(binding->Graph());
			if (!candidate || candidate->abi_version != (binding->IsSmallIntSet() ? 2 : 1) ||
			    candidate->policy != FilterPolicy::FIXED_EAGER ||
			    candidate->layout != (binding->IsSmallIntSet() ? FilterLayout::SMALLINT_FLAT_OR_DICTIONARY
			                                                   : FilterLayout::FLAT_INT32_ALL_VALID) ||
			    candidate->fallback != FilterFallback::NATIVE_BATCH ||
			    candidate->max_batch_rows != STANDARD_VECTOR_SIZE) {
				return nullptr;
			}
			auto lease = catalog->Bind(snapshot, *candidate, std::move(*binding));
			if (!lease) {
				throw InvalidInputException("Selected filter version is unavailable");
			}
			return std::move(lease);
		};
	});
}

void KernelCatalog::Commit(const Program &graph, idx_t version, const FilterWork &work) {
	lock_guard<mutex> lock(guard);
	profile.Merge(graph, version, work);
}

KernelSnapshot KernelCatalog::Capture() {
	lock_guard<mutex> lock(guard);
	return KernelSnapshot(ready, generation);
}

unique_ptr<KernelLease> KernelCatalog::Bind(const KernelSnapshot &snapshot, const KernelCandidate &candidate,
                                            FilterBinding binding) const {
	auto &version = snapshot.version;
	if (!version || version->slot->count != live || version->descriptor.get() != &candidate || version->unsafe.load()) {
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
	return bound->TrySelect(input, output, true);
}

void KernelCatalog::Retire(bool unsafe) {
	shared_ptr<KernelVersion> old;
	{
		lock_guard<mutex> lock(guard);
		++generation;
		if (ready) {
			old = std::move(ready);
			retired = old;
		} else {
			old = retired.lock();
		}
		quarantined = quarantined || unsafe;
		if (old && unsafe) {
			old->unsafe = true;
		}
	}
}

MaintenanceReport KernelCatalog::RunMaintenance(ClientContext &context, MaintenanceSource source) {
	if (Get(context).get() != this) {
		throw InvalidInputException("Foreign maintenance context");
	}
	MaintenanceReport report;
	unique_lock<mutex> task(maintenance_guard, std::try_to_lock);
	if (!task.owns_lock()) {
		report.status = MaintenanceStatus::BUSY;
		return report;
	}
	WorkloadProfile frozen;
	idx_t epoch;
	{
		lock_guard<mutex> lock(guard);
		if (quarantined) {
			report.status = MaintenanceStatus::INVALID;
			return report;
		}
		epoch = generation;
		if (source == MaintenanceSource::REPLAY) {
			frozen = std::move(profile);
			profile = WorkloadProfile();
		}
	}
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
	auto hot = SelectHotFilter(frozen, report);
	if (!hot) {
		if (report.rejected_graphs) {
			report.status = MaintenanceStatus::UNSUPPORTED;
		}
		return report;
	}
	report.selected = *hot;
	shared_ptr<KernelVersion> candidate;
	{
		lock_guard<mutex> lock(guard);
		if (epoch != generation) {
			report.status = MaintenanceStatus::CANCELLED;
			return report;
		}
		if (ready && ready->code->Graph().Matches(hot->graph)) {
			report.status = MaintenanceStatus::REUSED;
			report.version = ready->descriptor->version;
			return report;
		}
		if (LiveSlots()) {
			report.status = MaintenanceStatus::FULL;
			return report;
		}
		candidate = make_shared_ptr<KernelVersion>();
		candidate->slot = make_uniq<KernelSlot>(live);
	}
	// The task mutex is never acquired by lookup, binding or query execution.
	candidate->code = EvaluateFilter(context, *hot, report);
	if (candidate->code) {
		KernelEvidence evidence {hot->work, report.validation_rows, report.native_ns, report.fixed_ns};
		candidate->descriptor = make_shared_ptr<KernelCandidate>(KernelCandidate {hot->graph, epoch + 1, evidence});
	}
	report.elapsed_ns =
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
	{
		lock_guard<mutex> lock(guard);
		if (epoch != generation) {
			report.status = MaintenanceStatus::CANCELLED;
		} else if (candidate->code) {
			if (report.savings_ns <= report.elapsed_ns) {
				report.status = MaintenanceStatus::UNPROFITABLE;
			} else {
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
