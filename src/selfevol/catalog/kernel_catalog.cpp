#include "duckdb/common/exception.hpp"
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

MaintenanceReport KernelCatalog::RunMaintenance(ClientContext &context) {
	if (Get(context).get() != this) {
		throw InvalidInputException("Foreign maintenance context");
	}
	MaintenanceReport report;
	WorkloadProfile frozen;
	idx_t epoch;
	shared_ptr<KernelVersion> candidate;
	{
		lock_guard<mutex> lock(guard);
		if (quarantined) {
			report.status = MaintenanceStatus::INVALID;
			return report;
		}
		if (busy) {
			report.status = MaintenanceStatus::BUSY;
			return report;
		}
		frozen = std::move(profile);
		profile = WorkloadProfile();
		report.dropped = frozen.Dropped();
		auto hot = frozen.HottestNative();
		if (!hot) {
			return report;
		}
		// The reviewed binary-domain fixture has expected selectivity 3/32.
		// Decline observations outside its evidence range.
		auto selectivity = double(hot->work.hits) / hot->work.rows;
		if (selectivity < 0.08 || selectivity > 0.11) {
			report.status = MaintenanceStatus::UNSUPPORTED;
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
		epoch = generation;
		busy = true;
	}
	// No catalog lock during compilation, validation, or destruction.
	auto start = std::chrono::steady_clock::now();
	auto hot = frozen.HottestNative();
	try {
		candidate->code = EvaluateFilter(context, *hot, report);
		if (candidate->code) {
			KernelEvidence evidence {hot->work, report.validation_rows, report.native_ns, report.fixed_ns};
			candidate->descriptor = make_shared_ptr<KernelCandidate>(KernelCandidate {hot->graph, epoch + 1, evidence});
		}
	} catch (...) {
		lock_guard<mutex> lock(guard);
		busy = false;
		throw;
	}
	report.elapsed_ns =
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
	{
		lock_guard<mutex> lock(guard);
		busy = false;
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
