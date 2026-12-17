#pragma once
#include "duckdb/selfevol/catalog/kernel_candidate.hpp"
#include "duckdb/selfevol/compiler/compiled_filter.hpp"
#include "duckdb/storage/object_cache.hpp"
#include <atomic>

namespace duckdb {
namespace selfevol {

enum class MaintenanceStatus : uint8_t {
	BUSY,
	COLD,
	REUSED,
	FULL,
	UNSUPPORTED,
	INVALID,
	UNPROFITABLE,
	PUBLISHED,
	CANCELLED
};
struct MaintenanceReport {
	MaintenanceStatus status = MaintenanceStatus::COLD;
	idx_t dropped = 0;
	idx_t version = 0;
	uint64_t elapsed_ns = 0;
	idx_t validation_rows = 0;
	double native_ns = 0;
	double fixed_ns = 0;
	double savings_ns = 0;
};

class KernelLease {
	friend class KernelCatalog;
	shared_ptr<KernelVersion> owner;
	unique_ptr<CompiledFilter> bound;
	KernelLease(shared_ptr<KernelVersion> version, unique_ptr<CompiledFilter> code)
	    : owner(std::move(version)), bound(std::move(code)) {
	}

public:
	idx_t Id() const;
	std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output) const;
};

//! Experimental single-ready-version catalog, one per database instance.
class KernelCatalog final : public ObjectCacheEntry {
public:
	static shared_ptr<KernelCatalog> Get(ClientContext &context);
	string GetObjectType() override {
		return "selfevol.filter.v1";
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}
	void Commit(const Program &graph, idx_t version, const FilterWork &work);
	KernelSnapshot Capture();
	//! Accept only the descriptor returned by this snapshot, never a numeric ID
	//! alone.
	unique_ptr<KernelLease> Bind(const KernelSnapshot &snapshot, const KernelCandidate &candidate,
	                             FilterBinding binding) const;
	//! Convenience for isolated calls outside optimizer search.
	unique_ptr<KernelLease> Acquire(FilterBinding binding);
	MaintenanceReport RunMaintenance(ClientContext &context);
	void Retire(bool unsafe);
	idx_t LiveSlots() const {
		return live->load();
	}

private:
	mutex guard;
	WorkloadProfile profile;
	shared_ptr<std::atomic<idx_t>> live = make_shared_ptr<std::atomic<idx_t>>(0);
	shared_ptr<KernelVersion> ready;
	idx_t generation = 0;
	bool busy = false;
	weak_ptr<KernelVersion> retired;
	bool quarantined = false;
};
} // namespace selfevol
} // namespace duckdb
