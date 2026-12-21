#include "duckdb/selfevol/discovery/opportunity.hpp"
#include "duckdb/common/exception.hpp"
#include <algorithm>
#include <cmath>

namespace duckdb {
namespace selfevol {
namespace {
NetSavings EstimateSavings(const ObservedPattern &entry, const FilterForecast &model) {
	for (double value : {model.replaceable_fraction, model.best_ns_per_row, model.worst_ns_per_row, model.compile_ns,
	                     model.verify_ns, model.runtime_ns, model.maintenance_ns}) {
		if (!std::isfinite(value) || value < 0) {
			throw InvalidInputException("Expected finite, non-negative filter forecast inputs");
		}
	}
	if (model.replaceable_fraction > 1 || model.best_ns_per_row > model.worst_ns_per_row) {
		throw InvalidInputException("Invalid filter forecast fraction or cost interval");
	}
	auto &stats = entry.stats;
	if (model.replaceable_fraction > double(stats.work.eligible_rows) / stats.work.rows) {
		throw InvalidInputException("Filter forecast exceeds observed layout coverage");
	}
	double baseline = double(stats.work.eligible_ns) / stats.work.eligible_rows;
	double rows = double(stats.work.rows) / stats.work.executions * model.executions * model.replaceable_fraction;
	double cost = model.compile_ns + model.verify_ns + model.runtime_ns + model.maintenance_ns;
	NetSavings result {rows * (baseline - model.worst_ns_per_row) - cost,
	                   rows * (baseline - model.best_ns_per_row) - cost};
	if (!std::isfinite(result.low_ns) || !std::isfinite(result.high_ns)) {
		throw InvalidInputException("Filter savings estimate out of range");
	}
	return result;
}

FilterOpportunity Assess(const ObservedPattern &entry, idx_t index, const OpportunityDiscovery::Forecast &forecast) {
	FilterOpportunity result;
	result.entry = index;
	auto &stats = entry.stats;
	auto &work = stats.work;
	result.executions = work.executions;
	result.sampled_ns = stats.sampled_ns;
	if (!work.rows || !work.executions || !stats.timed_rows || stats.timed_rows > work.rows || !stats.timed_blocks ||
	    stats.timed_blocks > work.blocks) {
		return result;
	}
	result.timed_fraction = double(stats.timed_rows) / work.rows;
	if (!stats.sampled_ns) {
		return result;
	}
	result.evidence = stats.timed_rows == work.rows && stats.timed_blocks == work.blocks ? TimingEvidence::COMPLETE
	                                                                                     : TimingEvidence::SAMPLED;
	result.window_ns = double(stats.sampled_ns) / result.timed_fraction;
	result.ns_per_execution = *result.window_ns / double(work.executions);
	if (entry.version) {
		result.action = FilterAction::REVIEW_VERSION;
	} else if (entry.pattern.opaque || entry.pattern.truncated || !entry.pattern.count) {
		result.action = FilterAction::REFINE_PATTERN;
	} else if (entry.pattern.rejection != FilterRejection::NONE) {
		result.action = FilterAction::EXTEND_LOWERING;
	} else if (!work.eligible_rows) {
		result.action = FilterAction::CHECK_LAYOUT;
	} else {
		result.action = FilterAction::BENCHMARK;
		// Prefix samples can prioritize investigation but cannot establish a conservative gain.
		if (forecast && work.eligible_ns && result.evidence == TimingEvidence::COMPLETE) {
			auto model = forecast(entry);
			if (model) {
				result.savings = EstimateSavings(entry, *model);
				if (result.savings->high_ns <= 0) {
					result.action = FilterAction::RETAIN_NATIVE;
				} else if (result.savings->low_ns > 0) {
					result.action = FilterAction::VALIDATE;
				}
			}
		}
	}
	return result;
}
} // namespace

OpportunityReport OpportunityDiscovery::Rank(const PatternProfile &window, const Forecast &forecast) {
	OpportunityReport result;
	result.overflow = window.Overflow();
	auto &entries = window.Entries();
	for (idx_t i = 0; i < entries.size(); i++) {
		result.hotspots.push_back(Assess(entries[i], i, forecast));
	}
	auto &hot = result.hotspots;
	std::stable_sort(hot.begin(), hot.end(),
	                 [](const FilterOpportunity &a, const FilterOpportunity &b) { return a.window_ns > b.window_ns; });
	for (idx_t i = 0; i < hot.size(); i++) {
		if (hot[i].savings) {
			result.by_savings.push_back(i);
		}
	}
	std::stable_sort(result.by_savings.begin(), result.by_savings.end(),
	                 [&](idx_t a, idx_t b) { return hot[a].savings->low_ns > hot[b].savings->low_ns; });
	return result;
}
} // namespace selfevol
} // namespace duckdb
