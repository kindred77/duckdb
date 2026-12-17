#pragma once
#include "duckdb/selfevol/compiler/compiled_filter.hpp"
#include "duckdb/selfevol/feedback/workload_profile.hpp"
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
	double native_ns = 0;
	double fixed_ns = 0;
	double savings_ns = 0;
};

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

class KernelCatalog;
class KernelLease {
	friend class KernelCatalog;
	struct Version {
		// Slot must outlive the LLJIT module.
		unique_ptr<KernelSlot> slot;
		unique_ptr<CompiledFilter> code;
		idx_t id = 0;
		std::atomic<bool> unsafe {false};
	};
	shared_ptr<Version> owner;
	unique_ptr<CompiledFilter> bound;
	KernelLease(shared_ptr<Version> version, unique_ptr<CompiledFilter> code)
	    : owner(std::move(version)), bound(std::move(code)) {
	}

public:
	idx_t Id() const {
		return owner->id;
	}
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
	shared_ptr<KernelLease::Version> ready;
	idx_t generation = 0;
	bool busy = false;
	weak_ptr<KernelLease::Version> retired;
	bool quarantined = false;
};
} // namespace selfevol
} // namespace duckdb
