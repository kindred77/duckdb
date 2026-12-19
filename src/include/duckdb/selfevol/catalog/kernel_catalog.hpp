#pragma once
#include "duckdb/selfevol/catalog/kernel_candidate.hpp"
#include "duckdb/selfevol/compiler/compiled_filter.hpp"
#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "duckdb/selfevol/compiler/compiled_projection.hpp"
#include <atomic>

namespace duckdb {
namespace selfevol {

//! Native queries and explicit replay fixtures own separate windows.
enum class MaintenanceSource : uint8_t { OBSERVED, REPLAY, PROJECTION };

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
	idx_t unsupported_blocks = 0;
	idx_t observed_graphs = 0;
	idx_t rejected_graphs = 0;
	std::optional<HotFilter> selected;
	idx_t version = 0;
	uint64_t elapsed_ns = 0;
	idx_t worker_peak_rss = 0;
	idx_t reserved_jit_bytes = 0;
	uint64_t compilation_ns = 0;
	uint64_t evaluation_ns = 0;
	idx_t validation_rows = 0;
	double native_ns = 0;
	double fixed_ns = 0;
	double savings_ns = 0;
};

class KernelLease final : public FilterKernel {
	friend class KernelCatalog;
	shared_ptr<KernelVersion> owner;
	unique_ptr<CompiledFilter> bound;
	KernelLease(shared_ptr<KernelVersion> version, unique_ptr<CompiledFilter> code)
	    : owner(std::move(version)), bound(std::move(code)) {
	}

public:
	idx_t Id() const override;
	const char *Implementation() const override {
		return "LLVM";
	}
	std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output) const override;
};

//! Experimental single-ready-version catalog, one per database instance.
class KernelCatalog final {
public:
	static shared_ptr<KernelCatalog> Get(ClientContext &context);
	static void EnableExperiment(ClientContext &context);
	void Commit(const Program &graph, idx_t version, const FilterWork &work);
	KernelSnapshot Capture();
	//! Accept only the descriptor returned by this snapshot, never a numeric ID
	//! alone.
	unique_ptr<KernelLease> Bind(const KernelSnapshot &snapshot, const KernelCandidate &candidate,
	                             FilterBinding binding) const;
	//! Convenience for isolated calls outside optimizer search.
	unique_ptr<KernelLease> Acquire(FilterBinding binding);
	shared_ptr<const ProjectionKernel> AcquireProjection(const Program &graph);
	MaintenanceReport RunMaintenance(ClientContext &context, MaintenanceSource source = MaintenanceSource::OBSERVED);
	void Retire(bool unsafe);
	idx_t ReservedJitBytes() const {
		return pages ? pages->reserved.load() : 0;
	}
	idx_t LiveSlots() const {
		return live->load();
	}

private:
	mutex guard;
	WorkloadProfile profile;
	shared_ptr<std::atomic<idx_t>> live = make_shared_ptr<std::atomic<idx_t>>(0);
	shared_ptr<KernelVersion> ready;
	idx_t generation = 0;
	mutex maintenance_guard;
#ifdef SELFEVOL_JITLINK_BUDGET
	shared_ptr<JitPageBudget> pages = make_shared_ptr<JitPageBudget>(1024 * 1024);
#else
	shared_ptr<JitPageBudget> pages;
#endif
	weak_ptr<KernelVersion> retired;
	bool quarantined = false;
};
} // namespace selfevol
} // namespace duckdb
