#pragma once
#include "duckdb/selfevol/catalog/kernel_catalog.hpp"

namespace duckdb {
namespace selfevol {
//! Query-boundary controller for dedicated, deterministic read-only replays.
//! A caller supplies a fresh materialized result per arm, never a live production statement.
class AutomaticMaintenance {
public:
	using Family = MaintenanceFamily;
	enum class Phase : uint8_t { TRAIN, VERIFY, COOLDOWN, STOPPED };
	using Replay = std::function<unique_ptr<QueryResult>()>;
	AutomaticMaintenance(ClientContext &context, Family family, idx_t train_pairs, MaintenanceLimits limits,
	                     bool reverse = false);
	~AutomaticMaintenance();
	//! Dedicated replay only. Leave room for the compiler process and non-buffer allocations.
	static idx_t TrainingMemoryLimit(Family family, idx_t available, const MaintenanceLimits &limits) {
		if (!limits.max_worker_rss) {
			return available;
		}
		switch (family) {
		case Family::TEXT_ORDER:
		case Family::TAIL_HEAP:
		case Family::MIXED_RADIX:
		case Family::ORDERED_BIN:
		case Family::NULL_SLICE:
		case Family::COMPACT_PREFIX:
		case Family::WIDE_PAIR:
		case Family::REVERSE_BIN:
		case Family::BYTE_BUCKET:
			return MinValue(available, *limits.max_worker_rss / 2);
		default:
			return available;
		}
	}
	AutomaticMaintenance(const AutomaticMaintenance &) = delete;
	AutomaticMaintenance &operator=(const AutomaticMaintenance &) = delete;
	void Submit(const Replay &execute, uint64_t noise_ns = 0);
	//! A bounded independent calibration replay may be supplied for small directories.
	void SubmitOn(ClientContext &context, const Replay &execute, uint64_t noise_ns = 0, const Replay &calibrate = {});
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
	const KernelReview &TrainingWindow() const {
		return training;
	}
	uint64_t PreparationNs() const {
		return preparation_ns;
	}
	const KernelReview &LastWindow() const {
		return last;
	}

private:
	bool IsDirect() const {
		return family == Family::DIRECT_JOIN || family == Family::SMALL_DIRECT_JOIN;
	}
	bool IsScan() const {
		return family == Family::CONTAINS_SCAN || family == Family::SCAN || family == Family::TEXT_SCAN ||
		       family == Family::DOUBLE_SCAN;
	}
	bool IsProjection() const {
		return family == Family::PROJECTION || family == Family::DOUBLE_BANDS;
	}
	bool IsRank() const;
	void InstallPricing(ClientContext &context);
	void RemovePricing(ClientContext &context);
	void RemoveDirectTrial(ClientContext &context);
	void InstallDirectTrial(ClientContext &context, FilterWork &sample, optional_ptr<const FilterExecutable> code);
	void Install(ClientContext &context);
	void Uninstall(ClientContext &context);
	void Cool();
	ClientContext &origin;
	shared_ptr<KernelCatalog> catalog;
	Family family;
	idx_t train_pairs;
	bool reverse;
	MaintenanceLimits limits;
	Phase phase = Phase::TRAIN;
	MaintenanceReport report;
	ReviewStatus review = ReviewStatus::STALE;
	KernelReview window {}, last {}, training {};
	uint64_t preparation_ns = 0;
	shared_ptr<BigIntAggregateKernel> aggregate;
	FilterWork work;
	vector<shared_ptr<HotFilter>> scans;
	mutex work_lock;
	idx_t hits = 0, window_hits = 0, cooldown = 0;
};
} // namespace selfevol
} // namespace duckdb
