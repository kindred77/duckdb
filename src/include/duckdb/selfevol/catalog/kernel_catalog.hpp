#pragma once
#include "duckdb/selfevol/catalog/kernel_candidate.hpp"
#include "duckdb/selfevol/compiler/compiled_filter.hpp"
#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "duckdb/selfevol/compiler/compiled_projection.hpp"
#include <atomic>
#include <chrono>

namespace duckdb {
class QueryResult;
namespace selfevol {

class BigIntAggregateKernel;
//! Native queries and explicit replay fixtures own separate windows.
enum class MaintenanceSource : uint8_t { OBSERVED, REPLAY, PROJECTION, FLAT_SCAN };

enum class MaintenanceStatus : uint8_t {
	BUSY,
	COLD,
	REUSED,
	FULL,
	UNSUPPORTED,
	INVALID,
	UNPROFITABLE,
	PUBLISHED,
	CANCELLED,
	RESOURCE_LIMIT
};

struct MaintenanceLimits {
	uint64_t observation_ns = 0;
	std::optional<uint64_t> lifetime_ns;
	std::optional<uint64_t> max_byte_seconds;
	std::optional<uint64_t> max_worker_cpu_ns;
	std::optional<uint64_t> max_wall_ns;
	std::optional<idx_t> max_worker_rss;
	std::optional<idx_t> max_resident_bytes;
};

enum class ReviewStatus : uint8_t { STALE, INVALID, KEPT, WATCH, RETIRED, QUARANTINED };

//! Completed paired executions for one publication, or an empty idle window.
struct KernelReview {
	idx_t sequence;
	idx_t pairs;
	uint64_t native_ns;
	uint64_t specialized_ns;
	uint64_t noise_ns;
	bool results_equal = true;
};

struct ReuseForecast {
	void SetWindow(idx_t executions, uint64_t eligible_ns, std::optional<idx_t> limit);
	double MaximumSavings() const;
	double Estimate(double fraction);
	std::optional<idx_t> RequiredReuses(uint64_t cost_ns) const;

	struct Sample {
		idx_t rows = 0;
		uint64_t native_ns = 0;
	};
	//! Flat, Dictionary. No estimates for unsupported layouts.
	std::array<Sample, 2> layouts {};
	idx_t observed_executions = 0;
	idx_t reuses = 0;
	double native_per_query_ns = 0;
	double saved_per_query_ns = 0;
};

//! Shared receipt only. Keeping a report must never keep code or a slot alive.
class KernelRetention {
	friend struct KernelSlot;
	using Clock = std::chrono::steady_clock;

public:
	explicit KernelRetention(idx_t bytes) : bytes(bytes), start(Clock::now()) {
	}
	bool Released() const {
		return final_ns.load() >= 0;
	}
	uint64_t ElapsedNs() const;
	std::optional<double> ByteSeconds() const;

private:
	const idx_t bytes;
	const Clock::time_point start;
	std::atomic<int64_t> final_ns {-1};
};

struct MaintenanceReport {
	bool flat_scan = false;
	MaintenanceLimits limits;
	std::optional<double> projected_byte_seconds;
	//! Requested volumes must fit each layout's capped sample.
	std::optional<double> LayoutSavings(idx_t flat_rows, idx_t dictionary_rows) const;

	//! Weight only a complete observed mix. Missing or partial evidence uses the worst calibrated layout.
	double EstimateProjection(double worst_fraction);
	double conservative_ns = 0;
	ReuseForecast forecast;
	ProjectionDiagnostic diagnostic;
	shared_ptr<const KernelRetention> retention;
	MaintenanceStatus status = MaintenanceStatus::COLD;
	idx_t dropped = 0;
	idx_t unsupported_blocks = 0;
	idx_t observed_graphs = 0;
	idx_t rejected_graphs = 0;
	std::optional<HotFilter> selected;
	idx_t version = 0;
	uint64_t elapsed_ns = 0;
	idx_t worker_peak_rss = 0;
	uint64_t worker_cpu_ns = 0;
	idx_t reserved_jit_bytes = 0;
	uint64_t compilation_ns = 0;
	uint64_t evaluation_ns = 0;
	//! Projection breakdown within evaluation_ns. Diagnostic timings are part of validation.
	uint64_t validation_ns = 0;
	uint64_t calibration_ns = 0;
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
	std::optional<idx_t> TryCount(const DataChunk &input, std::optional<idx_t> selected = {}) const override;
};

//! Experimental single-ready-version catalog, one per database instance.
class KernelCatalog final {
public:
	static shared_ptr<KernelCatalog> Get(ClientContext &context);
	static void EnableExperiment(ClientContext &context, bool boundary = false);
	static void EnableScanExperiment(ClientContext &context);
	void Commit(const Program &graph, idx_t version, const FilterWork &work);
	KernelSnapshot Capture();
	//! Accept only the descriptor returned by this snapshot, never a numeric ID
	//! alone.
	unique_ptr<KernelLease> Bind(const KernelSnapshot &snapshot, const KernelCandidate &candidate,
	                             FilterBinding binding) const;
	//! Convenience for isolated calls outside optimizer search.
	unique_ptr<KernelLease> Acquire(FilterBinding binding);
	shared_ptr<BigIntAggregateKernel> AcquireSummary(idx_t version);
	shared_ptr<const ProjectionKernel> AcquireProjection(const Program &graph);
	MaintenanceReport RunMaintenance(ClientContext &context, MaintenanceSource source = MaintenanceSource::OBSERVED,
	                                 std::optional<idx_t> reuse_limit = std::nullopt, MaintenanceLimits limits = {});
	ReviewStatus Review(const MaintenanceReport &publication, const KernelReview &window);
	void Retire(bool unsafe);
	void RetireIfCurrent(const MaintenanceReport &publication);
	idx_t ExecutedRows(const MaintenanceReport &publication);
	idx_t ReservedJitBytes() const {
		return pages ? pages->reserved.load() : 0;
	}
	idx_t LiveSlots() const {
		return live->load();
	}

private:
	shared_ptr<KernelVersion> RetireLocked(bool unsafe);
	shared_ptr<KernelVersion> ExpireLocked();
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
//! Query-boundary controller for dedicated, deterministic read-only replays.
//! A caller supplies a fresh materialized result per arm, never a live production statement.
class AutomaticMaintenance {
public:
	enum class Family : uint8_t { FILTER, PROJECTION, RANK };
	enum class Phase : uint8_t { TRAIN, VERIFY, COOLDOWN, STOPPED };
	using Replay = std::function<unique_ptr<QueryResult>()>;
	AutomaticMaintenance(ClientContext &context, Family family, idx_t train_pairs, MaintenanceLimits limits);
	~AutomaticMaintenance();
	AutomaticMaintenance(const AutomaticMaintenance &) = delete;
	AutomaticMaintenance &operator=(const AutomaticMaintenance &) = delete;
	void Submit(const Replay &execute, uint64_t noise_ns = 0);
	Phase State() const {
		return phase;
	}
	const MaintenanceReport &Publication() const {
		return report;
	}
	ReviewStatus LastReview() const {
		return review;
	}
	idx_t Hits() const {
		return hits;
	}
	const KernelReview &LastWindow() const {
		return last;
	}

private:
	void Install();
	void Uninstall();
	void Cool();
	ClientContext &context;
	shared_ptr<KernelCatalog> catalog;
	Family family;
	idx_t train_pairs;
	MaintenanceLimits limits;
	Phase phase = Phase::TRAIN;
	MaintenanceReport report;
	ReviewStatus review = ReviewStatus::STALE;
	KernelReview window {}, last {};
	shared_ptr<BigIntAggregateKernel> rank;
	FilterWork work;
	mutex work_lock;
	idx_t hits = 0, window_hits = 0, cooldown = 0;
};
} // namespace selfevol
} // namespace duckdb
