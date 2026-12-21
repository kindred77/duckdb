#pragma once

#include "duckdb/selfevol/kernel/filter_trial.hpp"
#include <array>
#include <chrono>

namespace duckdb {
namespace selfevol {

enum class TrialDecision : uint8_t { SAMPLING, SHORT_INPUT, WINDOW, TIME_LIMIT, NOISE, WINNER };

struct TrialPolicy {
	idx_t rows_per_block;
	idx_t pairs;
	idx_t window;
	uint64_t budget_ns;
	double noise_ns_per_row;
	bool initial_eager;
	// Zero probes keeps the one-shot policy.
	idx_t max_probes = 0;
	idx_t max_rechecks = 0;
	idx_t residence_blocks = 0;
};

struct TrialHistory {
	static constexpr idx_t MAX_RECHECKS = 8;
	bool initial_eager = false;
	idx_t probes = 0;
	idx_t rechecks = 0;
	idx_t switches = 0;
	idx_t timed_blocks = 0;
	std::array<idx_t, MAX_RECHECKS> switch_blocks {};
};

//! Owned by one local execution state. The caller supplies its share of the
//! query budget.
class KernelTrial : public FilterTrial {
public:
	static constexpr idx_t MAX_PAIRS = 8;
	explicit KernelTrial(TrialPolicy policy, idx_t estimated_blocks);
	void Reset(idx_t estimated_blocks);
	void Skip() override;
	idx_t RunBatch(idx_t rows, const Invoke &invoke) override {
		return Run(rows, invoke, [] { return std::chrono::steady_clock::now(); });
	}
	void Finish();
	const TrialHistory &History() const {
		return history;
	}
	TrialDecision Decision() const {
		return decision;
	}
	bool Eager() const {
		return eager;
	}
	idx_t Samples() const {
		return samples;
	}
	uint64_t TimedNanos() const {
		return elapsed;
	}
	double MedianDifference() const {
		return difference;
	}

	//! Only full, adapted blocks enter the trial. The callback consumes each
	//! block once.
	template <class Kernel, class Now>
	idx_t Run(idx_t rows, Kernel &&kernel, Now &&now) {
		if (decision != TrialDecision::SAMPLING) {
			if (!policy.max_probes || finished) {
				return kernel(eager);
			}
			if (rows != policy.rows_per_block) {
				Skip();
				return kernel(eager);
			}
			++observed;
			if (!ShouldProbe()) {
				return kernel(eager);
			}
			const bool challenger = IsChallenger();
			auto start = now();
			auto result = kernel(challenger ? !eager : eager);
			auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now() - start).count();
			Observe(ns > 0 ? static_cast<uint64_t>(ns) : 0);
			return result;
		}
		if (rows != policy.rows_per_block) {
			Skip();
			return kernel(eager);
		}
		++observed;
		if (warmups < 2) {
			auto result = kernel(warmups == 0 ? policy.initial_eager : !policy.initial_eager);
			++warmups;
			CheckWindow();
			return result;
		}
		// Short/eager, eager/short. Store each pair as short minus eager.
		bool arm = ((samples / 2) ^ samples) & 1;
		auto start = now();
		auto result = kernel(arm);
		auto duration = std::chrono::duration_cast<std::chrono::nanoseconds>(now() - start).count();
		Record(arm, duration > 0 ? static_cast<uint64_t>(duration) : 0);
		return result;
	}

private:
	bool IsChallenger() const {
		return probe_step == 1 || probe_step == 2 || probe_step == 5;
	}
	bool ShouldProbe();
	void Observe(uint64_t nanos);
	bool Charge(uint64_t nanos);
	void CheckWindow();
	void Record(bool arm, uint64_t nanos);
	TrialPolicy policy;
	TrialHistory history;
	idx_t estimated = 0;
	idx_t resident = 0;
	idx_t probe_step = 0;
	bool finished = false;
	std::array<double, 3> advantages {};
	TrialDecision decision;
	bool eager;
	idx_t observed = 0;
	idx_t warmups = 0;
	idx_t samples = 0;
	uint64_t elapsed = 0;
	double difference = 0;
	std::array<double, MAX_PAIRS> deltas {};
};
} // namespace selfevol
} // namespace duckdb
