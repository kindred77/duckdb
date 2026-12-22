#pragma once
#include <array>
#include "duckdb/selfevol/catalog/kernel_candidate.hpp"
#include "duckdb/selfevol/kernel/filter_executable.hpp"
#include "duckdb/selfevol/kernel/jit_page_budget.hpp"
#include <functional>
#include "duckdb/selfevol/kernel/projection.hpp"
#include <atomic>
#include <chrono>

namespace duckdb {
class QueryResult;
namespace selfevol {

class BigIntAggregateKernel;
//! Detached result. Evaluation cannot modify a slot, generation or active lease.
struct KernelArtifact {
	unique_ptr<FilterExecutable> code;
	unique_ptr<CountPolicy> cardinality_cost;
	shared_ptr<const ProjectionKernel> projection;
	shared_ptr<BigIntAggregateKernel> summary;
	shared_ptr<const KernelCandidate> descriptor;
};

using DirectProbeReplay = std::function<unique_ptr<QueryResult>(optional_ptr<const FilterExecutable>)>;

//! Native queries and explicit replay fixtures own separate windows.
enum class MaintenanceSource : uint8_t {
	OBSERVED,
	REPLAY,
	PROJECTION,
	FLAT_SCAN,
	DICTIONARY_SCAN,
	SMALL_DIRECT,
	INTEGER_HEADS
};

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
	idx_t projection_timed_blocks = 1024;
	//! Optional source-window median for independent queries of the same family, in ns per eligible row.
	std::optional<double> peer_ns_per_row;
	//! In native expression work units. Absent outside the explicit CBO experiment.
	std::optional<double> filter_setup_work;
	std::optional<double> operator_setup_work;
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
	double GuardSavings(double gross_ns, double peer_ns_per_row, idx_t eligible_rows, double cost_ns);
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
	bool dictionary_scan = false;
	bool small_direct = false;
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

enum class MaintenanceFamily : uint8_t {
	FILTER,
	PROJECTION,
	RANK,
	GROUP_SUM,
	GROUP_COUNT,
	SUMMARY,
	TEXT_EXTREMA,
	SCAN,
	TEXT_SCAN,
	CONTAINS_SCAN,
	DOUBLE_SCAN,
	DOUBLE_BANDS,
	DIRECT_JOIN,
	SMALL_DIRECT_JOIN,
	INLINE_KEYS,
	BUFFERED_KEYS,
	MERGE_OFFSET,
	ENCODED_TOP,
	SCALAR_ORDER,
	PAIR_ORDER,
	DATE_ORDER,
	WIDE_PAIR,
	NARROW_SUFFIX,
	BYTE_BUCKET,
	TAIL_HEAP,
	MIXED_RADIX,
	ORDERED_BIN,
	NULL_SLICE,
	COMPACT_PREFIX,
	MONOTONE_SLICE,
	DATE_EDGE,
	REVERSE_BIN,
	TEXT_ORDER,
	COUNT
};
} // namespace selfevol
} // namespace duckdb
