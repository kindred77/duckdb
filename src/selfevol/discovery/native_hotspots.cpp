#include "duckdb/selfevol/discovery/native_hotspots.hpp"

namespace duckdb {
namespace selfevol {
namespace {

HotspotReason Evidence(const FilterWork &work, bool specialized) {
	if (specialized) {
		return HotspotReason::SPECIALIZED;
	}
	if (work.executions < 2) {
		return HotspotReason::INSUFFICIENT_EXECUTIONS;
	}
	return work.eligible_ns ? HotspotReason::ELIGIBLE : HotspotReason::UNTIMED;
}

//! Rank measured work only. A tie preserves the first entry in the frozen window.
template <class ENTRY, class CLASSIFY>
NativeRanking<ENTRY> SelectNative(const vector<ENTRY> &entries, CLASSIFY classify) {
	NativeRanking<ENTRY> result;
	for (auto &entry : entries) {
		auto reason = classify(entry);
		result.counts[static_cast<idx_t>(reason)]++;
		if (reason == HotspotReason::ELIGIBLE &&
		    (!result.best || entry.work.eligible_ns > result.best->work.eligible_ns)) {
			result.best = &entry;
		}
	}
	return result;
}
} // namespace

NativeRanking<HotFilter> NativeHotspots::Rank(const WorkloadProfile &window, const Eligibility &eligible) {
	return SelectNative(window.Entries(), [&](const HotFilter &entry) {
		auto reason = Evidence(entry.work, entry.version != 0);
		if (reason == HotspotReason::ELIGIBLE && eligible && !eligible(entry)) {
			return HotspotReason::REJECTED_BY_POLICY;
		}
		return reason;
	});
}

NativeRanking<ObservedProjection> NativeHotspots::Rank(const ProjectionWindow &window) {
	return SelectNative(window.entries, [](const ObservedProjection &entry) {
		if (!entry.pattern.graph) {
			return HotspotReason::NO_GRAPH;
		}
		if (entry.pattern.truncated) {
			return HotspotReason::TRUNCATED;
		}
		if (ProjectionPrograms::Classify(*entry.pattern.graph) == ProjectionKind::REGION) {
			return HotspotReason::UNCALIBRATED;
		}
		return Evidence(entry.work, entry.specialized_rows != 0);
	});
}
} // namespace selfevol
} // namespace duckdb
