#pragma once

#include "duckdb/selfevol/feedback/computation_pattern.hpp"
#include <functional>
#include <optional>

namespace duckdb {
namespace selfevol {

//! A forecast supplied for this specific pattern, distribution and future horizon.
//! Costs exclude sunk work. All times are cumulative worker nanoseconds.
struct FilterForecast {
	idx_t executions;
	//! Fraction of all input rows, capped by observed layout coverage.
	double replaceable_fraction;
	double best_ns_per_row;
	double worst_ns_per_row;
	double compile_ns;
	double verify_ns;
	double runtime_ns;
	double maintenance_ns;
};

struct NetSavings {
	double low_ns;
	double high_ns;
};

enum class FilterAction : uint8_t {
	MEASURE,
	REFINE_PATTERN,
	REVIEW_VERSION,
	EXTEND_LOWERING,
	CHECK_LAYOUT,
	BENCHMARK,
	RETAIN_NATIVE,
	VALIDATE
};

enum class TimingEvidence : uint8_t { UNKNOWN, SAMPLED, COMPLETE };
enum class OpportunityOwner : uint8_t { FEEDBACK, LOWERING, RUNTIME, MAINTENANCE, CATALOG };

struct FilterOpportunity {
	//! Index into the immutable input window. Never a program or cache key.
	idx_t entry;
	FilterAction action = FilterAction::MEASURE;
	TimingEvidence evidence = TimingEvidence::UNKNOWN;
	idx_t executions = 0;
	uint64_t sampled_ns = 0;
	std::optional<double> ns_per_execution;
	double timed_fraction = 0;
	std::optional<double> window_ns;
	std::optional<NetSavings> savings;

	OpportunityOwner Owner() const {
		switch (action) {
		case FilterAction::MEASURE:
		case FilterAction::REFINE_PATTERN:
			return OpportunityOwner::FEEDBACK;
		case FilterAction::EXTEND_LOWERING:
			return OpportunityOwner::LOWERING;
		case FilterAction::REVIEW_VERSION:
			return OpportunityOwner::CATALOG;
		case FilterAction::CHECK_LAYOUT:
		case FilterAction::RETAIN_NATIVE:
			return OpportunityOwner::RUNTIME;
		default:
			return OpportunityOwner::MAINTENANCE;
		}
	}
};

struct OpportunityReport {
	//! Descending estimated work, including diagnostic-only entries. Untimed entries come last.
	vector<FilterOpportunity> hotspots;
	//! Indices into hotspots, ordered by conservative net savings. Unknown forecasts are excluded.
	vector<idx_t> by_savings;
	PatternWork overflow;
};

class OpportunityDiscovery {
public:
	using Forecast = std::function<std::optional<FilterForecast>(const ObservedPattern &)>;
	//! Run after Take(), outside the query and instance lock. Never installs a candidate.
	DUCKDB_API static OpportunityReport Rank(const PatternProfile &window, const Forecast &forecast = {});
};
} // namespace selfevol
} // namespace duckdb
