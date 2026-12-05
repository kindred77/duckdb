#include "catch.hpp"
#include "duckdb/optimizer/cbo/cost_model.hpp"
#include "duckdb/optimizer/cbo/statistics_provider.hpp"

#include <cmath>
#include <limits>

using namespace duckdb;

namespace {
CostRelation CostRows(double rows, double width = 8) {
	CostRelation result;
	result.global_rows = rows;
	result.local_rows = rows;
	result.width_bytes = width;
	return result;
}

CostInput CostScan(double rows, double width = 8) {
	CostInput result;
	result.operation = CostOperation::SCAN;
	result.output = CostRows(rows, width);
	return result;
}
} // namespace

TEST_CASE("CBO TopN cost accounts for offset heap state and blocking startup", "[cbo][cbo_topn]") {
	NativeCostModel model;
	CostResources resources;
	CostInput topn;
	topn.operation = CostOperation::TOP_N;
	topn.inputs = {CostRows(1000)};
	topn.output = CostRows(5);
	topn.retained_rows = 10;
	auto small = model.Estimate(topn, resources, {CostEstimate()});
	REQUIRE(small.feasible);
	REQUIRE(small.peak_memory_bytes == 80);
	REQUIRE(small.startup == small.total);
	REQUIRE(model.GetLowerBound(topn, resources).total <= small.total);
	topn.retained_rows = 100;
	auto offset = model.Estimate(topn, resources, {CostEstimate()});
	REQUIRE(offset.peak_memory_bytes == 800);
	REQUIRE(offset.total > small.total);
	resources.memory_limit_bytes = 100;
	REQUIRE_FALSE(model.Estimate(topn, resources, {CostEstimate()}).feasible);
	topn.retained_rows = 10;
	REQUIRE(model.Estimate(topn, resources, {CostEstimate()}).feasible);
	topn.retained_rows = std::numeric_limits<double>::infinity();
	REQUIRE_THROWS(model.GetLowerBound(topn, resources));
}

TEST_CASE("CBO native cost records work bytes and additive child costs", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostResources resources;
	auto scan = model.Estimate(CostScan(100), resources, {});
	REQUIRE(scan.feasible);
	REQUIRE(scan.cpu_work == 100);
	REQUIRE(scan.read_bytes == 800);
	REQUIRE(scan.total > 100);
	CostInput filter;
	filter.operation = CostOperation::FILTER;
	filter.output = CostRows(10);
	filter.inputs = {CostRows(100)};
	auto result = model.Estimate(filter, resources, {scan});
	REQUIRE(result.feasible);
	REQUIRE(result.child_cost == scan.total);
	REQUIRE(result.total > scan.total);
	REQUIRE(result.cpu_work == 200);
	REQUIRE(result.global_rows == 10);
	REQUIRE(result.local_rows == 10);
	REQUIRE(model.GetLowerBound(filter, resources).total <= result.total);
}

TEST_CASE("CBO hash cost retains fixed build direction and group state", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostResources resources;
	CostInput join;
	join.operation = CostOperation::HASH_JOIN;
	join.output = CostRows(100);
	join.inputs = {CostRows(100, 8), CostRows(4, 16)};
	join.build_child = 1;
	auto small_build = model.Estimate(join, resources, {CostEstimate(), CostEstimate()});
	REQUIRE(small_build.feasible);
	REQUIRE(small_build.build_rows == 4);
	REQUIRE(small_build.probe_rows == 100);
	REQUIRE(small_build.peak_memory_bytes == 64);
	join.build_child = 0;
	auto large_build = model.Estimate(join, resources, {CostEstimate(), CostEstimate()});
	REQUIRE(large_build.build_rows == 100);
	REQUIRE(large_build.peak_memory_bytes == 800);
	CostInput aggregate;
	aggregate.operation = CostOperation::HASH_AGGREGATE;
	aggregate.inputs = {CostRows(100)};
	aggregate.output = CostRows(3);
	aggregate.groups = 3;
	aggregate.group_state_bytes = 24;
	auto grouped = model.Estimate(aggregate, resources, {CostEstimate()});
	REQUIRE(grouped.groups == 3);
	REQUIRE(grouped.group_state_bytes == 24);
	REQUIRE(grouped.peak_memory_bytes == 72);
}

TEST_CASE("CBO cost never silently divides rows by hosts or workers", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostResources resources;
	resources.max_threads = 8;
	auto scan = CostScan(100);
	scan.topology = {1, 8};
	auto one_thread = model.Estimate(scan, resources, {});
	scan.parallel = true;
	scan.threads = 4;
	auto four_threads = model.Estimate(scan, resources, {});
	REQUIRE(four_threads.local_rows == 100);
	REQUIRE(four_threads.cpu_work == one_thread.cpu_work);
	REQUIRE(four_threads.total < one_thread.total);
	scan.topology = {4, 2};
	scan.threads = 1;
	auto hosts = model.Estimate(scan, resources, {});
	REQUIRE(hosts.total == one_thread.total);
	scan.output.local_rows = 25;
	auto local = model.Estimate(scan, resources, {});
	REQUIRE(local.global_rows == 100);
	REQUIRE(local.local_rows == 25);
	REQUIRE(local.total < hosts.total);
	scan.threads = 4;
	REQUIRE_FALSE(model.Estimate(scan, resources, {}).feasible);
}

TEST_CASE("CBO sort distinguishes key sorting from payload movement", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostResources resources;
	CostInput sort;
	sort.operation = CostOperation::SORT;
	sort.inputs = {CostRows(1000, 32)};
	sort.output = sort.inputs[0];
	sort.sort_key_bytes = 8;
	sort.sort_payload_bytes = 24;
	auto payload = model.Estimate(sort, resources, {CostEstimate()});
	REQUIRE(payload.feasible);
	REQUIRE(payload.startup == payload.total);
	REQUIRE(model.GetLowerBound(sort, resources).total <= payload.total);
	sort.sort_key_bytes = 32;
	sort.sort_payload_bytes = 0;
	auto keys = model.Estimate(sort, resources, {CostEstimate()});
	REQUIRE(keys.cpu_work > payload.cpu_work);
	REQUIRE(keys.peak_memory_bytes == payload.peak_memory_bytes);
	REQUIRE(keys.read_bytes == payload.read_bytes);
	REQUIRE(keys.write_bytes == payload.write_bytes);
	resources.memory_limit_bytes = 16000;
	REQUIRE(model.Estimate(sort, resources, {CostEstimate()}).rejection == CostRejection::MEMORY);
	sort.can_spill = true;
	REQUIRE(model.Estimate(sort, resources, {CostEstimate()}).spill_bytes > 0);
	for (auto invalid : {-1.0, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
		sort.sort_key_bytes = invalid;
		REQUIRE_THROWS(model.Estimate(sort, resources, {CostEstimate()}));
		sort.sort_key_bytes = 8;
		sort.sort_payload_bytes = invalid;
		REQUIRE_THROWS(model.GetLowerBound(sort, resources));
		sort.sort_payload_bytes = 0;
	}
}

TEST_CASE("CBO cost resource rejection and spill remain explicit", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostResources resources;
	resources.memory_limit_bytes = 100;
	CostInput sort;
	sort.operation = CostOperation::SORT;
	sort.output = CostRows(100);
	sort.inputs = {CostRows(100)};
	auto rejected = model.Estimate(sort, resources, {CostEstimate()});
	REQUIRE_FALSE(rejected.feasible);
	REQUIRE(rejected.rejection == CostRejection::MEMORY);
	sort.can_spill = true;
	auto spilled = model.Estimate(sort, resources, {CostEstimate()});
	REQUIRE(spilled.feasible);
	REQUIRE(spilled.spill_bytes > 0);
	REQUIRE(spilled.write_bytes > 0);
	REQUIRE(spilled.peak_memory_bytes <= resources.memory_limit_bytes);
	resources.memory_limit_bytes = 0;
	REQUIRE_FALSE(model.Estimate(sort, resources, {CostEstimate()}).feasible);
	resources.memory_limit_bytes = 100;
	resources.require_known_memory = true;
	sort.inputs[0].has_variable_width = true;
	REQUIRE(model.Estimate(sort, resources, {CostEstimate()}).rejection == CostRejection::UNKNOWN_MEMORY);
}

TEST_CASE("CBO cost marks unknown statistics without inventing zero NDV", "[cbo][cbo_cost_search]") {
	NativeStatisticsView view;
	view.relation.cardinality = 1;
	view.width_bytes = 8;
	auto relation = CostRelation::FromStatistics(view, 1);
	REQUIRE(relation.has_unknown_rows);
	REQUIRE(relation.global_rows == 1);
	NativeCostModel model;
	CostInput input;
	input.output = relation;
	auto estimate = model.Estimate(input, CostResources(), {});
	REQUIRE(estimate.feasible);
	REQUIRE(estimate.statistics_unknown);
	REQUIRE(estimate.total > 0);
}

TEST_CASE("CBO cost lower bounds are monotone for fixed resources", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostResources resources;
	double previous = 0;
	for (auto rows : {0.0, 1.0, 10.0, 100.0}) {
		CostInput input;
		input.operation = CostOperation::NESTED_LOOP_JOIN;
		input.output = CostRows(rows);
		input.inputs = {CostRows(rows), CostRows(10)};
		auto lower = model.GetLowerBound(input, resources);
		auto child = model.Estimate(CostScan(20), resources, {});
		auto full = model.Estimate(input, resources, {child, child});
		REQUIRE(lower.feasible);
		REQUIRE(lower.total >= previous);
		REQUIRE(full.total >= lower.total);
		REQUIRE(full.child_cost == 2 * child.total);
		previous = lower.total;
	}
}

TEST_CASE("CBO cost rejects invalid numbers and malformed implementation inputs", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostResources resources;
	auto input = CostScan(1);
	input.output.local_rows = -1;
	REQUIRE_THROWS_WITH(model.Estimate(input, resources, {}), Catch::Contains("non-negative finite"));
	input.output.local_rows = std::numeric_limits<double>::quiet_NaN();
	REQUIRE_THROWS_WITH(model.Estimate(input, resources, {}), Catch::Contains("non-negative finite"));
	input = CostScan(1);
	input.operation = CostOperation::HASH_JOIN;
	REQUIRE_THROWS_WITH(model.Estimate(input, resources, {}), Catch::Contains("arity"));
	input.inputs = {CostRows(1), CostRows(1)};
	input.build_child = 2;
	REQUIRE_THROWS_WITH(model.Estimate(input, resources, {CostEstimate(), CostEstimate()}),
	                    Catch::Contains("build child"));
}

TEST_CASE("CBO cost cannot spill mandatory resident state", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostResources resources;
	resources.memory_limit_bytes = 100;
	CostInput sort;
	sort.operation = CostOperation::SORT;
	sort.output = CostRows(10);
	sort.inputs = {CostRows(10)};
	sort.can_spill = true;
	sort.fixed_memory_bytes = 120;
	REQUIRE_FALSE(model.Estimate(sort, resources, {CostEstimate()}).feasible);
	sort.fixed_memory_bytes = 20;
	CostEstimate child;
	child.peak_memory_bytes = 90;
	REQUIRE_FALSE(model.Estimate(sort, resources, {child}).feasible);
}

TEST_CASE("CBO nested-loop cost includes materialized build rows", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostResources resources;
	CostInput input;
	input.operation = CostOperation::NESTED_LOOP_JOIN;
	input.inputs = {CostRows(10), CostRows(5, 16)};
	input.output = CostRows(10);
	auto result = model.Estimate(input, resources, {CostEstimate(), CostEstimate()});
	REQUIRE(result.build_rows == 5);
	REQUIRE(result.probe_rows == 10);
	REQUIRE(result.peak_memory_bytes == 80);
}

TEST_CASE("CBO cost arithmetic saturates without infinite estimates", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostResources resources;
	REQUIRE(std::isfinite(resources.memory_limit_bytes));
	auto input = CostScan(std::numeric_limits<double>::max(), std::numeric_limits<double>::max());
	auto result = model.Estimate(input, resources, {});
	REQUIRE(result.feasible);
	REQUIRE(std::isfinite(result.total));
	REQUIRE(std::isfinite(result.read_bytes));
	REQUIRE(result.total > 0);
}

TEST_CASE("CBO aggregate cost requires explicit nonempty group state", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostInput input;
	input.operation = CostOperation::HASH_AGGREGATE;
	input.inputs = {CostRows(100)};
	input.output = CostRows(3);
	REQUIRE_THROWS_WITH(model.Estimate(input, CostResources(), {CostEstimate()}), Catch::Contains("aggregate state"));
	input.groups = 3;
	REQUIRE_THROWS_WITH(model.Estimate(input, CostResources(), {CostEstimate()}), Catch::Contains("aggregate state"));
}

TEST_CASE("CBO blocking startup includes completed child work and data movement", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostResources resources;
	auto child = model.Estimate(CostScan(100), resources, {});
	for (auto operation : {CostOperation::SORT, CostOperation::MATERIALIZE}) {
		CostInput input;
		input.operation = operation;
		input.output = CostRows(100);
		input.inputs = {CostRows(100)};
		auto result = model.Estimate(input, resources, {child});
		REQUIRE(result.feasible);
		REQUIRE(result.startup == result.total);
	}
	CostInput aggregate;
	aggregate.operation = CostOperation::HASH_AGGREGATE;
	aggregate.output = CostRows(3);
	aggregate.inputs = {CostRows(100)};
	aggregate.groups = 3;
	aggregate.group_state_bytes = 24;
	auto result = model.Estimate(aggregate, resources, {child});
	REQUIRE(result.startup >= child.total);
	REQUIRE(result.startup <= result.total);
}

TEST_CASE("CBO unary cost profiles preserve lower bounds and child feasibility", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostResources resources;
	auto child = model.Estimate(CostScan(100), resources, {});
	for (auto operation : {CostOperation::FILTER, CostOperation::PROJECTION, CostOperation::SORT, CostOperation::LIMIT,
	                       CostOperation::MATERIALIZE}) {
		CostInput input;
		input.operation = operation;
		input.output = CostRows(operation == CostOperation::LIMIT ? 10 : 100);
		input.inputs = {CostRows(100)};
		auto lower = model.GetLowerBound(input, resources);
		auto full = model.Estimate(input, resources, {child});
		REQUIRE(full.feasible);
		REQUIRE(lower.total <= full.total);
		REQUIRE(full.total >= child.total);
		child.feasible = false;
		REQUIRE(model.Estimate(input, resources, {child}).rejection == CostRejection::CHILD);
		child.feasible = true;
	}
}

TEST_CASE("CBO repeated work scales local work once and preserves peak state", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostResources resources;
	auto input = CostScan(10);
	input.fixed_memory_bytes = 8;
	auto once = model.Estimate(input, resources, {});
	input.executions = 3;
	auto repeated = model.Estimate(input, resources, {});
	REQUIRE(repeated.total == Approx(3 * once.total));
	REQUIRE(repeated.cpu_work == 3 * once.cpu_work);
	REQUIRE(repeated.peak_memory_bytes == once.peak_memory_bytes);
	REQUIRE(repeated.global_rows == 10);
	REQUIRE(repeated.executions == 3);
	CostInput parent;
	parent.operation = CostOperation::PROJECTION;
	parent.inputs = {CostRows(10)};
	parent.output = CostRows(10);
	auto own = model.GetLowerBound(parent, resources);
	parent.executions = 2;
	auto combined = model.Estimate(parent, resources, {repeated});
	REQUIRE(combined.child_cost == repeated.total);
	REQUIRE(combined.total == Approx(repeated.total + 2 * own.total));
	REQUIRE(combined.cpu_work == repeated.cpu_work + 20);
}

TEST_CASE("CBO zero estimated rows do not prove unknown retained state is empty", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostResources resources;
	resources.require_known_memory = true;
	for (auto operation : {CostOperation::HASH_JOIN, CostOperation::NESTED_LOOP_JOIN, CostOperation::SORT,
	                       CostOperation::MATERIALIZE, CostOperation::HASH_AGGREGATE}) {
		CAPTURE(operation);
		CostInput input;
		input.operation = operation;
		input.output = CostRows(0);
		input.output.has_unknown_rows = true;
		input.inputs = {CostRows(0)};
		if (operation == CostOperation::HASH_JOIN || operation == CostOperation::NESTED_LOOP_JOIN) {
			input.inputs.push_back(CostRows(0));
		}
		for (auto &relation : input.inputs) {
			relation.has_unknown_rows = true;
		}
		vector<CostEstimate> children(input.inputs.size());
		auto unknown = model.Estimate(input, resources, children);
		REQUIRE_FALSE(unknown.feasible);
		REQUIRE(unknown.rejection == CostRejection::UNKNOWN_MEMORY);
		REQUIRE(unknown.memory_is_estimate);
		input.output.has_unknown_rows = false;
		for (auto &relation : input.inputs) {
			relation.has_unknown_rows = false;
		}
		auto empty = model.Estimate(input, resources, children);
		REQUIRE(empty.feasible);
		REQUIRE_FALSE(empty.memory_is_estimate);
	}
}

TEST_CASE("CBO perfect hash cost accounts for unoccupied dense slots and initialization",
          "[cbo][cbo_cost_search][cbo_perfect_aggregate]") {
	NativeCostModel model;
	CostInput input;
	input.operation = CostOperation::PERFECT_HASH_AGGREGATE;
	input.inputs = {CostRows(10000)};
	input.output = CostRows(4);
	input.groups = 4;
	input.group_state_bytes = 25;
	input.allocated_groups = 8;
	auto dense = model.Estimate(input, CostResources(), {CostEstimate()});
	REQUIRE(dense.feasible);
	REQUIRE(dense.peak_memory_bytes == 200);
	input.allocated_groups = 65536;
	auto sparse = model.Estimate(input, CostResources(), {CostEstimate()});
	REQUIRE(sparse.cpu_work - dense.cpu_work == 65528);
	REQUIRE(sparse.peak_memory_bytes == 65536 * 25);
	REQUIRE(sparse.total > dense.total);
	REQUIRE(model.GetLowerBound(input, CostResources()).total <= sparse.total);
	CostResources resources;
	resources.memory_limit_bytes = 1000;
	REQUIRE(model.Estimate(input, resources, {CostEstimate()}).rejection == CostRejection::MEMORY);
	input.allocated_groups = 0;
	REQUIRE_THROWS_WITH(model.Estimate(input, CostResources(), {CostEstimate()}), Catch::Contains("dense slots"));
}

TEST_CASE("CBO set operation costs retain compound state and nary routing", "[cbo][cbo_setops]") {
	NativeCostModel model;
	CostResources resources;
	CostInput input;
	input.operation = CostOperation::UNION_ALL;
	input.inputs = {CostRows(100), CostRows(200), CostRows(300)};
	input.output = CostRows(600);
	auto routing = model.Estimate(input, resources, {CostEstimate(), CostEstimate(), CostEstimate()});
	REQUIRE(routing.feasible);
	REQUIRE(routing.peak_memory_bytes == 0);
	input.operation = CostOperation::UNION_DISTINCT;
	input.groups = 600;
	input.group_state_bytes = 72;
	auto distinct = model.Estimate(input, resources, {CostEstimate(), CostEstimate(), CostEstimate()});
	REQUIRE(distinct.total > routing.total);
	REQUIRE(distinct.peak_memory_bytes == 43200);
	input.operation = CostOperation::EXCEPT_ALL;
	REQUIRE_THROWS(model.GetLowerBound(input, resources));
	input.inputs.pop_back();
	input.output = CostRows(50);
	auto bag = model.Estimate(input, resources, {CostEstimate(), CostEstimate()});
	REQUIRE(bag.feasible);
	REQUIRE(bag.build_rows == 200);
	REQUIRE(bag.probe_rows == 100);
	REQUIRE(bag.write_bytes == 4800);
	REQUIRE(bag.peak_memory_bytes == 8000);
	REQUIRE(model.GetLowerBound(input, resources).total <= bag.total);
	resources.memory_limit_bytes = 100;
	REQUIRE_FALSE(model.Estimate(input, resources, {CostEstimate(), CostEstimate()}).feasible);
	input.operation = CostOperation::UNION_ALL;
	REQUIRE(model.Estimate(input, resources, {CostEstimate(), CostEstimate()}).feasible);
}
