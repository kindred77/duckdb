#include "duckdb/selfevol/runtime/kernel_trial.hpp"
#include "duckdb/common/exception.hpp"
#include <algorithm>
#include <cmath>

namespace duckdb {
namespace selfevol {

KernelTrial::KernelTrial(TrialPolicy policy_p, idx_t estimated_blocks) : policy(policy_p) {
	if (policy.max_rechecks > TrialHistory::MAX_RECHECKS ||
	    (policy.max_probes && (!policy.max_rechecks || !policy.residence_blocks)) || !policy.rows_per_block ||
	    !policy.pairs || policy.pairs > MAX_PAIRS || !std::isfinite(policy.noise_ns_per_row) ||
	    policy.noise_ns_per_row < 0) {
		throw InvalidInputException("Invalid filter trial policy");
	}
	Reset(estimated_blocks);
}

void KernelTrial::Reset(idx_t estimated_blocks) {
	estimated = estimated_blocks;
	history = {};
	history.initial_eager = policy.initial_eager;
	resident = probe_step = 0;
	finished = false;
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
	finished = true;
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
	if (policy.max_probes && !finished && decision != TrialDecision::SAMPLING) {
		++observed;
		// Do not compare blocks separated by a fallback or a tail.
		if (probe_step) {
			probe_step = 0;
			resident = 0;
		}
		return;
	}
	if (decision == TrialDecision::SAMPLING) {
		++observed;
		CheckWindow();
	}
}

void KernelTrial::Record(bool arm, uint64_t nanos) {
	deltas[samples / 2] += (arm ? -double(nanos) : double(nanos)) / policy.rows_per_block;
	++samples;
	if (!Charge(nanos)) {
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
	history.initial_eager = eager;
	decision = TrialDecision::WINNER;
}
bool KernelTrial::Charge(uint64_t nanos) {
	++history.timed_blocks;
	const bool exhausted = nanos >= policy.budget_ns - elapsed;
	elapsed += nanos;
	if (exhausted) {
		decision = TrialDecision::TIME_LIMIT;
	}
	return !exhausted;
}

bool KernelTrial::ShouldProbe() {
	if (decision != TrialDecision::WINNER && decision != TrialDecision::NOISE) {
		return false;
	}
	if (probe_step) {
		return true;
	}
	if (history.probes >= policy.max_probes || history.rechecks >= policy.max_rechecks || observed >= estimated ||
	    estimated - observed < 6) {
		return false;
	}
	if (resident < policy.residence_blocks) {
		++resident;
		return false;
	}
	++history.probes;
	advantages.fill(0);
	return true;
}

void KernelTrial::Observe(uint64_t nanos) {
	if (!Charge(nanos)) {
		return;
	}
	// Incumbent/challenger, challenger/incumbent, incumbent/challenger.
	const bool challenger = IsChallenger();
	advantages[probe_step / 2] += (challenger ? -double(nanos) : double(nanos)) / policy.rows_per_block;
	++probe_step;
	if (probe_step == 2) {
		if (advantages[0] > policy.noise_ns_per_row) {
			++history.rechecks;
			return;
		}
	} else if (probe_step == 6) {
		std::sort(advantages.begin(), advantages.end());
		if (advantages[1] > policy.noise_ns_per_row) {
			eager = !eager;
			history.switch_blocks[history.switches++] = observed;
		}
	} else {
		return;
	}
	probe_step = 0;
	resident = 0;
}

} // namespace selfevol
} // namespace duckdb
