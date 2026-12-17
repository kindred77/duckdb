#pragma once

#include "duckdb/common/typedefs.hpp"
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
};

//! Owned by one local execution state. The caller supplies its share of the
//! query budget.
class KernelTrial {
public:
	static constexpr idx_t MAX_PAIRS = 8;
	explicit KernelTrial(TrialPolicy policy, idx_t estimated_blocks);
	void Reset(idx_t estimated_blocks);
	void Skip();
	void Finish();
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
			return kernel(eager);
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
	void CheckWindow();
	void Record(bool arm, uint64_t nanos);
	TrialPolicy policy;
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
