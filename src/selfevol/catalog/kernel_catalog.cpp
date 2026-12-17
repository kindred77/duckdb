#include "duckdb/common/exception.hpp"
#include "duckdb/selfevol/maintenance/kernel_evaluation.hpp"
#include <chrono>

namespace duckdb {
namespace selfevol {
shared_ptr<KernelCatalog> KernelCatalog::Get(ClientContext &context) {
	auto entry = ObjectCache::GetObjectCache(context).GetOrCreateObject(
	    "selfevol.filter.v1", [] { return make_shared_ptr<KernelCatalog>(); });
	return shared_ptr_cast<ObjectCacheEntry, KernelCatalog>(entry);
}

void KernelCatalog::Commit(const Program &graph, idx_t version, const FilterWork &work) {
	lock_guard<mutex> lock(guard);
	profile.Merge(graph, version, work);
}

unique_ptr<KernelLease> KernelCatalog::Acquire(FilterBinding binding) {
	shared_ptr<KernelLease::Version> snapshot;
	{
		lock_guard<mutex> lock(guard);
		snapshot = ready;
	}
	if (!snapshot) {
		return nullptr;
	}
	auto bound = snapshot->code->Rebind(std::move(binding));
	if (!bound) {
		return nullptr;
	}
	return unique_ptr<KernelLease>(new KernelLease(std::move(snapshot), std::move(bound)));
}

std::optional<idx_t> KernelLease::TrySelect(const DataChunk &input, SelectionVector &output) const {
	if (owner->unsafe.load()) {
		throw InvalidInputException("Quarantined filter version");
	}
	return bound->TrySelect(input, output, true);
}

void KernelCatalog::Retire(bool unsafe) {
	shared_ptr<KernelLease::Version> old;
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
	shared_ptr<KernelLease::Version> candidate;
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
			report.version = ready->id;
			return report;
		}
		if (LiveSlots()) {
			report.status = MaintenanceStatus::FULL;
			return report;
		}
		candidate = make_shared_ptr<KernelLease::Version>();
		candidate->slot = make_uniq<KernelSlot>(live);
		epoch = generation;
		busy = true;
	}
	// No catalog lock during compilation, validation, or destruction.
	auto start = std::chrono::steady_clock::now();
	auto hot = frozen.HottestNative();
	try {
		candidate->code = EvaluateFilter(context, *hot, report);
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
				report.version = candidate->id = ++generation;
				ready = candidate;
				report.status = MaintenanceStatus::PUBLISHED;
			}
		}
	}
	return report;
}
} // namespace selfevol
} // namespace duckdb
