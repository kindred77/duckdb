#include "catch.hpp"
#include "duckdb/selfevol/feedback/opportunity.hpp"
#include <limits>

using namespace duckdb;
using namespace duckdb::selfevol;

TEST_CASE("Self evolution opportunity ranking", "[.][selfevol]") {
	PatternProfile window;
	auto add = [&](idx_t id, uint64_t ns, idx_t timed, bool eligible, idx_t version = 0) {
		ComputationPattern pattern;
		pattern.count = 1;
		pattern.nodes[0].slot = static_cast<uint8_t>(id);
		pattern.opaque = id == 3;
		pattern.truncated = id == 4;
		if (id == 5) {
			pattern.rejection = FilterRejection::TYPE;
		}
		PatternWork stats;
		stats.work.Add(100, 10, eligible, ns);
		stats.work.Add(100, 20, false, 0);
		stats.timed_rows = timed;
		stats.timed_blocks = timed / 100;
		stats.sampled_ns = ns;
		window.Merge(pattern, version, stats, true);
	};
	add(0, 1000, 200, true);
	add(0, 1000, 200, true);
	add(1, 1500, 200, true);
	add(2, 0, 0, false);
	add(3, 500, 200, false);
	add(4, 300, 200, false);
	add(5, 1400, 100, false);
	add(6, 500, 200, false);
	add(7, 100, 200, true, 9);
	auto unknown = OpportunityDiscovery::Rank(window);
	REQUIRE(unknown.by_savings.empty());
	auto &hot = unknown.hotspots;
	REQUIRE(hot.size() == 8);
	REQUIRE(hot[0].entry == 5);
	REQUIRE(hot[0].Owner() == OpportunityOwner::LOWERING);
	REQUIRE(hot[0].evidence == TimingEvidence::SAMPLED);
	REQUIRE(hot[1].evidence == TimingEvidence::COMPLETE);
	REQUIRE(hot.back().evidence == TimingEvidence::UNKNOWN);
	REQUIRE(hot[0].timed_fraction == 0.5);
	REQUIRE(hot[0].window_ns.value() == 2800);
	REQUIRE(hot[0].action == FilterAction::EXTEND_LOWERING);
	REQUIRE(hot[1].window_ns.value() == 2000);
	REQUIRE(hot[1].executions == 2);
	REQUIRE(hot[1].ns_per_execution.value() == 1000);
	REQUIRE(hot[0].sampled_ns == 1400);
	REQUIRE(hot[0].executions == 1);
	REQUIRE(hot[0].ns_per_execution.value() == 2800);
	REQUIRE_FALSE(hot.back().ns_per_execution);
	REQUIRE(hot[1].action == FilterAction::BENCHMARK);
	REQUIRE(hot[3].action == FilterAction::REFINE_PATTERN);
	REQUIRE(hot[4].action == FilterAction::CHECK_LAYOUT);
	REQUIRE(hot[5].action == FilterAction::REFINE_PATTERN);
	REQUIRE(hot[6].action == FilterAction::REVIEW_VERSION);
	REQUIRE_FALSE(hot.back().window_ns.has_value());
	REQUIRE(hot.back().action == FilterAction::MEASURE);
	FilterForecast model {1, 0.5, 4, 6, 300, 100, 150, 50};
	auto forecast = [&](const ObservedPattern &entry) {
		REQUIRE(entry.pattern.nodes[0].slot < 2);
		return model;
	};
	auto report = OpportunityDiscovery::Rank(window, forecast);
	REQUIRE(report.by_savings.size() == 2);
	REQUIRE(report.by_savings[0] == 2);
	REQUIRE(report.hotspots[2].action == FilterAction::VALIDATE);
	REQUIRE(report.hotspots[1].savings->low_ns == -200);
	REQUIRE(report.hotspots[1].savings->high_ns == 0);
	REQUIRE(report.hotspots[1].action == FilterAction::RETAIN_NATIVE);
	model.executions = 2;
	auto repeat = OpportunityDiscovery::Rank(window, forecast);
	REQUIRE(repeat.hotspots[1].savings->low_ns == 200);
	REQUIRE(repeat.hotspots[1].savings->high_ns == 600);
	REQUIRE(repeat.hotspots[1].action == FilterAction::VALIDATE);
	model.maintenance_ns = 300;
	REQUIRE(OpportunityDiscovery::Rank(window, forecast).hotspots[1].action == FilterAction::BENCHMARK);
	add(8, 4000, 100, true);
	auto partial = OpportunityDiscovery::Rank(window, forecast);
	REQUIRE(partial.hotspots.front().entry == 8);
	REQUIRE_FALSE(partial.hotspots.front().savings.has_value());
	REQUIRE(partial.by_savings.size() == 2);
	model.replaceable_fraction = 0.6;
	REQUIRE_THROWS(OpportunityDiscovery::Rank(window, forecast));
	model.replaceable_fraction = 0.5;
	model.compile_ns = std::numeric_limits<double>::quiet_NaN();
	REQUIRE_THROWS(OpportunityDiscovery::Rank(window, forecast));
}
