#include "duckdb/selfevol/runtime/kernel_trial.hpp"
#include "duckdb/common/exception.hpp"
#include <algorithm>
#include <cmath>

namespace duckdb {
namespace selfevol {

KernelTrial::KernelTrial(TrialPolicy policy_p, idx_t estimated_blocks) : policy(policy_p) {
	if (!policy.rows_per_block || !policy.pairs || policy.pairs > MAX_PAIRS ||
	    !std::isfinite(policy.noise_ns_per_row) || policy.noise_ns_per_row < 0) {
		throw InvalidInputException("Invalid filter trial policy");
	}
	Reset(estimated_blocks);
}

void KernelTrial::Reset(idx_t estimated_blocks) {
	observed = warmups = samples = elapsed = 0;
	difference = 0;
	deltas.fill(0);
	eager = policy.initial_eager;
	const auto needed = 2 + 2 * policy.pairs;
	if (!policy.budget_ns) {
		decision = TrialDecision::TIME_LIMIT;
	} else if (policy.window < needed) {
		decision = TrialDecision::WINDOW;
	} else if (estimated_blocks <= needed) {
		decision = TrialDecision::SHORT_INPUT;
	} else {
		decision = TrialDecision::SAMPLING;
	}
}

void KernelTrial::Finish() {
	if (decision == TrialDecision::SAMPLING) {
		decision = TrialDecision::SHORT_INPUT;
	}
}

void KernelTrial::CheckWindow() {
	if (observed >= policy.window) {
		decision = TrialDecision::WINDOW;
	}
}

void KernelTrial::Skip() {
	if (decision == TrialDecision::SAMPLING) {
		++observed;
		CheckWindow();
	}
}

void KernelTrial::Record(bool arm, uint64_t nanos) {
	deltas[samples / 2] += (arm ? -double(nanos) : double(nanos)) / policy.rows_per_block;
	++samples;
	const bool exhausted = nanos >= policy.budget_ns - elapsed;
	elapsed += nanos;
	if (exhausted) {
		decision = TrialDecision::TIME_LIMIT;
		return;
	}
	if (samples < 2 * policy.pairs) {
		CheckWindow();
		return;
	}
	std::sort(deltas.begin(), deltas.begin() + policy.pairs);
	difference = (deltas[(policy.pairs - 1) / 2] + deltas[policy.pairs / 2]) / 2;
	if (std::abs(difference) <= policy.noise_ns_per_row) {
		decision = TrialDecision::NOISE;
		return;
	}
	eager = difference > 0;
	decision = TrialDecision::WINNER;
}
} // namespace selfevol
} // namespace duckdb
