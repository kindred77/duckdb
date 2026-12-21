#pragma once

#include "duckdb/selfevol/feedback/projection_observation.hpp"
#include "duckdb/selfevol/feedback/workload_profile.hpp"
#include <array>
#include <functional>

namespace duckdb {
namespace selfevol {

enum class HotspotReason : uint8_t {
	ELIGIBLE,
	SPECIALIZED,
	INSUFFICIENT_EXECUTIONS,
	UNTIMED,
	NO_GRAPH,
	TRUNCATED,
	UNCALIBRATED,
	REJECTED_BY_POLICY,
	COUNT
};

//! The selected entry is borrowed from the immutable input window.
template <class ENTRY>
struct NativeRanking {
	const ENTRY *best = nullptr;
	std::array<idx_t, static_cast<idx_t>(HotspotReason::COUNT)> counts {};

	idx_t Count(HotspotReason reason) const {
		return counts.at(static_cast<idx_t>(reason));
	}
};

class NativeHotspots {
public:
	using Eligibility = std::function<bool(const HotFilter &)>;
	DUCKDB_API static NativeRanking<HotFilter> Rank(const WorkloadProfile &window, const Eligibility &eligible = {});
	DUCKDB_API static NativeRanking<ObservedProjection> Rank(const ProjectionWindow &window);

	//! A borrowed winner cannot outlive a temporary window.
	static NativeRanking<HotFilter> Rank(const WorkloadProfile &&, const Eligibility & = {}) = delete;
	static NativeRanking<ObservedProjection> Rank(const ProjectionWindow &&) = delete;
};

} // namespace selfevol
} // namespace duckdb
