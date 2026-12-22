#pragma once
#include "duckdb/selfevol/catalog/publication.hpp"
#include "duckdb/selfevol/kernel/filter.hpp"
#include "duckdb/storage/object_cache.hpp"

namespace duckdb {
namespace selfevol {
//! A database owns one independently budgeted resident version per family.
class KernelCatalog final {
public:
	explicit KernelCatalog(MaintenanceFamily family_p = MaintenanceFamily::FILTER) : family(family_p) {
	}
	static shared_ptr<KernelCatalog> Get(ClientContext &context, MaintenanceFamily family = MaintenanceFamily::FILTER);
	static void EnableExperiment(ClientContext &context, bool boundary = false);
	static void EnableCosting(ClientContext &context, double setup_work);
	static void EnableScanExperiment(ClientContext &context);
	void Commit(const Program &graph, idx_t version, const FilterWork &work);
	KernelSnapshot Capture();
	//! Accept only the descriptor returned by this snapshot, never a numeric ID
	//! alone.
	unique_ptr<FilterKernel> Bind(const KernelSnapshot &snapshot, const KernelCandidate &candidate,
	                              FilterBinding binding) const;
	//! Convenience for isolated calls outside optimizer search.
	unique_ptr<FilterKernel> Acquire(FilterBinding binding);
	shared_ptr<BigIntAggregateKernel> AcquireSummary(idx_t version);
	shared_ptr<const ProjectionKernel> AcquireProjection(const Program &graph);
	using DirectReplay = DirectProbeReplay;
	MaintenanceReport RunMaintenance(ClientContext &context, MaintenanceSource source = MaintenanceSource::OBSERVED,
	                                 std::optional<idx_t> reuse_limit = std::nullopt, MaintenanceLimits limits = {},
	                                 const DirectReplay &probe = {});
	ReviewStatus Review(const MaintenanceReport &publication, const KernelReview &window);
	void Retire(bool unsafe);
	void RetireIfCurrent(const MaintenanceReport &publication);
	idx_t ExecutedRows(const MaintenanceReport &publication);
	FilterChoice OperatorPrice(const MaintenanceReport &publication, double setup);
#ifdef SELFEVOL_JITLINK_BUDGET
	shared_ptr<llvm_backend::ImageCache> BeginCompilationBatch(bool incremental = false) {
		lock_guard<mutex> lock(maintenance_guard);
		return JitPageBudget::BeginBatch(pages, incremental);
	}
#endif
	idx_t ReservedJitBytes() const {
		return pages ? pages->reserved.load() : 0;
	}
	idx_t LiveSlots() const {
		return live->load();
	}

private:
	shared_ptr<KernelVersion> Reserve(idx_t epoch, MaintenanceSource source, bool can_amortize,
	                                  MaintenanceReport &report);
	void Publish(idx_t epoch, const shared_ptr<KernelVersion> &candidate, KernelArtifact artifact,
	             MaintenanceReport &report);
	const MaintenanceFamily family;
	shared_ptr<KernelVersion> RetireLocked(bool unsafe);
	shared_ptr<KernelVersion> ExpireLocked();
	mutex guard;
	struct ReplayWindow;
	shared_ptr<ReplayWindow> replay;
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
