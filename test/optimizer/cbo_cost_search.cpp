#include "catch.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/optimizer/cbo/cost/aggregate_cost.hpp"
#include "duckdb/common/clustered_aggregate.hpp"
#include "duckdb/common/sorting/topn_heap.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"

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

TEST_CASE("CBO local quotes charge child work once and enforce resource limits", "[cbo][cbo_local_cost]") {
	class Quote final : public cbo::LocalCostModel {
	public:
		cbo::LocalCost Estimate(const cbo::LocalCostInput &input) const override {
			return {input.inputs.at(0).local_rows, 4096, 0, startup, 0, 30};
		}
		double startup = 2;
	};
	NativeCostModel model;
	Quote quote;
	CostResources resources;
	CostInput input;
	input.operation = CostOperation::PROVIDER;
	input.inputs = {CostRows(10)};
	input.output = CostRows(2);
	input.executions = 3;
	input.fixed_memory_bytes = 5;
	CostEstimate child;
	child.total = 9;
	child.startup = 1;
	child.peak_memory_bytes = 7;
	REQUIRE_THROWS(model.Estimate(input, resources, {child}));
	auto lower = model.GetLowerBound(input, resources, {child}, quote);
	REQUIRE(lower.total == 9);
	auto cost = model.Estimate(input, resources, {child}, quote);
	REQUIRE(cost.feasible);
	REQUIRE(cost.child_cost == 9);
	REQUIRE(cost.total == 42);
	REQUIRE(cost.startup == 7);
	REQUIRE(cost.peak_memory_bytes == 42);
	resources.memory_limit_bytes = 41;
	REQUIRE(model.Estimate(input, resources, {child}, quote).rejection == CostRejection::MEMORY);
	for (auto invalid : {-1.0, 11.0, std::numeric_limits<double>::quiet_NaN()}) {
		quote.startup = invalid;
		REQUIRE_THROWS(model.Estimate(input, resources, {child}, quote));
	}
}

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
	const auto bytes_per_row = 2 * (sizeof(TopNEntry) + 8);
	REQUIRE(small.peak_memory_bytes == 10 * bytes_per_row);
	REQUIRE(small.startup == small.total);
	REQUIRE(model.GetLowerBound(topn, resources).total <= small.total);
	topn.retained_rows = 100;
	auto offset = model.Estimate(topn, resources, {CostEstimate()});
	REQUIRE(offset.peak_memory_bytes == 100 * bytes_per_row);
	REQUIRE(offset.total > small.total);
	resources.memory_limit_bytes = 10 * bytes_per_row;
	REQUIRE_FALSE(model.Estimate(topn, resources, {CostEstimate()}).feasible);
	topn.retained_rows = 10;
	REQUIRE(model.Estimate(topn, resources, {CostEstimate()}).feasible);
	topn.retained_rows = std::numeric_limits<double>::infinity();
	REQUIRE_THROWS(model.GetLowerBound(topn, resources));
}

TEST_CASE("CBO TopN charges retained payload and external key copies during combine",
          "[cbo][cbo_topn][cbo_heap_copy]") {
	NativeCostModel model;
	CostInput input;
	input.operation = CostOperation::TOP_N;
	input.output = CostRows(5);
	input.retained_rows = 100;
	auto price = [&](idx_t width, idx_t key) {
		input.inputs = {CostRows(10000, width)};
		input.sort_key_bytes = key;
		auto cost = model.Estimate(input, CostResources(), {CostEstimate()});
		CHECK(model.GetLowerBound(input, CostResources()).total <= cost.total);
		return cost;
	};
	auto narrow = price(8, 8);
	auto wide = price(24, 8);
	CHECK(wide.cpu_work > narrow.cpu_work);
	CHECK(wide.write_bytes - narrow.write_bytes == 100 * 16);
	auto external = price(24, 32);
	CHECK(external.write_bytes == 100 * (24 + 32));
	CHECK(external.startup == external.total);
}

TEST_CASE("CBO TopN charges fewer heap updates after the first boundary", "[cbo][cbo_topn][cbo_heap_boundary]") {
	NativeCostModel model;
	CostInput input;
	input.operation = CostOperation::TOP_N;
	input.output = CostRows(5);
	input.retained_rows = STANDARD_VECTOR_SIZE;
	auto work = [&](idx_t batches) {
		input.inputs = {CostRows(batches * STANDARD_VECTOR_SIZE)};
		auto cost = model.Estimate(input, CostResources(), {CostEstimate()});
		CHECK(model.GetLowerBound(input, CostResources()).total <= cost.total);
		return cost.cpu_work;
	};
	const auto first = work(1);
	const auto second = work(2);
	const auto third = work(3);
	CHECK(third > second);
	CHECK(third - second < second - first);
}

TEST_CASE("CBO TopN compares a prefix and one inline suffix", "[cbo][cbo_topn][cbo_inline_key]") {
	if (!string_t::INLINE_LENGTH) {
		return;
	}
	NativeCostModel model;
	CostInput input;
	input.operation = CostOperation::TOP_N;
	input.inputs = {CostRows(1000, 16)};
	input.output = CostRows(5, 16);
	input.retained_rows = 5;
	auto work = [&](idx_t bytes) {
		input.sort_key_bytes = double(bytes);
		return model.Estimate(input, CostResources(), {CostEstimate()}).cpu_work;
	};
	const auto suffix = work(string_t::PREFIX_LENGTH + 1);
	CHECK(work(string_t::PREFIX_LENGTH) < suffix);
	CHECK(work(string_t::INLINE_LENGTH) == suffix);
	CHECK(work(string_t::INLINE_LENGTH + 1) > suffix);
}

TEST_CASE("CBO TopN prices out-of-line keys in both heaps", "[cbo][cbo_topn]") {
	NativeCostModel model;
	CostResources resources;
	CostInput input;
	input.operation = CostOperation::TOP_N;
	input.inputs = {CostRows(1000, 16)};
	input.output = CostRows(5, 16);
	input.retained_rows = 100;
	input.sort_key_bytes = 8;
	auto narrow = model.Estimate(input, resources, {CostEstimate()});
	input.sort_key_bytes = 32;
	auto wide = model.Estimate(input, resources, {CostEstimate()});
	REQUIRE(narrow.feasible);
	REQUIRE(wide.feasible);
	CHECK(wide.cpu_work > narrow.cpu_work);
	CHECK(wide.peak_memory_bytes - narrow.peak_memory_bytes == 200 * (32 - (string_t::INLINE_LENGTH >= 8 ? 0 : 8)));
	CHECK(model.GetLowerBound(input, resources).total <= wide.total);
}

TEST_CASE("CBO compares local and global TopN heap work against one packed sort", "[cbo][cbo_topn]") {
	NativeCostModel model;
	CostResources resources;
	CostInput topn;
	topn.operation = CostOperation::TOP_N;
	topn.inputs = {CostRows(1000000, 16)};
	topn.output = CostRows(5, 16);
	CostInput sort;
	sort.operation = CostOperation::SORT;
	sort.inputs = topn.inputs;
	sort.output = sort.inputs[0];
	sort.sort_key_bytes = 24;
	sort.sort_payload_bytes = 8;
	auto full = model.Estimate(sort, resources, {CostEstimate()});
	REQUIRE(full.feasible);
	topn.retained_rows = 5;
	auto shallow = model.Estimate(topn, resources, {CostEstimate()});
	REQUIRE(shallow.feasible);
	CHECK(shallow.total < full.total);
	topn.retained_rows = 1000000;
	auto deep = model.Estimate(topn, resources, {CostEstimate()});
	REQUIRE(deep.feasible);
	CHECK(deep.total > full.total);
	CHECK(model.GetLowerBound(topn, resources).total <= deep.total);
}

TEST_CASE("CBO prices eviction from a full TopN heap against a packed sort", "[cbo][cbo_topn][cbo_heap_eviction]") {
	NativeCostModel model;
	CostInput input;
	input.inputs = {CostRows(8000000, 8)};
	input.output = input.inputs.front();
	input.operation = CostOperation::SORT;
	input.sort_key_bytes = 16;
	const auto sort = model.Estimate(input, CostResources(), {CostEstimate()});
	REQUIRE(sort.feasible);
	input.operation = CostOperation::TOP_N;
	input.output = CostRows(5, 8);
	input.sort_key_bytes = 10;
	input.retained_rows = 1000;
	const auto shallow = model.Estimate(input, CostResources(), {CostEstimate()});
	input.retained_rows = 1000000;
	const auto deep = model.Estimate(input, CostResources(), {CostEstimate()});
	REQUIRE(shallow.feasible);
	REQUIRE(deep.feasible);
	CHECK(shallow.total < sort.total);
	CHECK(deep.total > sort.total);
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
	auto fixed = model.GetLowerBound(filter, resources, {scan});
	CHECK(fixed.child_cost == scan.total);
	CHECK(fixed.total == result.total);
	CHECK_THROWS(model.GetLowerBound(filter, resources, {scan, scan}));
	filter.operation = CostOperation::FILTER_SCAN;
	filter.scan_work = TableScanWork();
	filter.scan_work->base_bytes = scan.read_bytes;
	auto fused = model.Estimate(filter, resources, {scan});
	auto bound = model.GetLowerBound(filter, resources, {scan});
	REQUIRE(fused.feasible);
	CHECK(bound.child_cost == 0);
	CHECK(bound.total == fused.total);
	CHECK(bound.total < fixed.total);
}

TEST_CASE("CBO folded VALUES costs the materialized rows and their scan",
          "[cbo][cbo_cost_search][cbo_literal_values]") {
	NativeCostModel model;
	CostResources resources;
	CostInput values;
	values.operation = CostOperation::FOLDED_VALUES;
	values.inputs = {CostRows(1)};
	values.output = CostRows(300, 16);
	values.extra_cpu_work = 600;
	values.fixed_memory_bytes = 1024;
	values.can_spill = true;
	values.memory_check_deferred = true;
	auto cost = model.Estimate(values, resources, {CostEstimate()});
	REQUIRE(cost.feasible);
	CHECK(cost.cpu_work == 900);
	CHECK(cost.read_bytes == 4800);
	CHECK(cost.write_bytes == 4800);
	CHECK(cost.peak_memory_bytes == 5824);
	CHECK(cost.startup > 0);
	CHECK(model.GetLowerBound(values, resources).total <= cost.total);
	resources.require_known_memory = true;
	CHECK(model.Estimate(values, resources, {CostEstimate()}).rejection == CostRejection::UNKNOWN_MEMORY);
}

TEST_CASE("CBO folded VALUES reserves whole column blocks without padding scan work",
          "[cbo][cbo_cost_search][cbo_literal_values]") {
	NativeCostModel model;
	CostResources resources;
	CostInput values;
	values.operation = CostOperation::FOLDED_VALUES;
	values.inputs = {CostRows(1)};
	values.memory_check_deferred = true;
	values.can_spill = true;
	values.fixed_memory_bytes = 2 * STANDARD_VECTOR_SIZE * sizeof(int32_t);
	const idx_t bytes = STANDARD_VECTOR_SIZE * sizeof(int32_t) + ValidityMask::STANDARD_MASK_SIZE;
	const idx_t block = 2 * bytes + 8;
	values.column_data_block = CostColumnDataBlock {2 * bytes, block, {bytes}};
	for (idx_t rows : {idx_t(8), idx_t(2 * STANDARD_VECTOR_SIZE), idx_t(2 * STANDARD_VECTOR_SIZE + 1)}) {
		CAPTURE(rows);
		values.output = CostRows(rows, sizeof(int32_t));
		auto cost = model.Estimate(values, resources, {CostEstimate()});
		REQUIRE(cost.feasible);
		CHECK(cost.deferred_admission);
		CHECK(cost.read_bytes == rows * sizeof(int32_t));
		CHECK(cost.write_bytes == cost.read_bytes);
		CHECK(cost.peak_memory_bytes == values.fixed_memory_bytes + block * (rows > 2 * STANDARD_VECTOR_SIZE ? 2 : 1));
		CHECK(model.GetLowerBound(values, resources).total <= cost.total);
	}
}

TEST_CASE("CBO runtime VALUES prices batches without materializing rows",
          "[cbo][cbo_cost_search][cbo_dynamic_values]") {
	NativeCostModel model;
	CostResources resources;
	const auto rows = 2 * double(STANDARD_VECTOR_SIZE);
	CostInput values;
	values.operation = CostOperation::RUNTIME_VALUES;
	values.inputs = {CostRows(1)};
	values.output = CostRows(rows, 16);
	values.extra_cpu_work = 2 * rows;
	values.fixed_memory_bytes = 2 * double(STANDARD_VECTOR_SIZE) * 16;
	values.memory_check_deferred = true;
	auto cost = model.Estimate(values, resources, {CostEstimate()});
	REQUIRE(cost.feasible);
	CHECK(cost.cpu_work == 3 * rows);
	CHECK(cost.write_bytes == 0);
	CHECK(cost.peak_memory_bytes == values.fixed_memory_bytes);
	CHECK(cost.startup > 0);
	CHECK(cost.startup < cost.total);
	CHECK(model.GetLowerBound(values, resources).total <= cost.total);
}

TEST_CASE("CBO positional costs distinguish aligned scans from a blocking right build",
          "[cbo][cbo_cost_search][cbo_positional]") {
	NativeCostModel model;
	CostResources resources;
	CostInput join;
	const auto rows = double(STANDARD_VECTOR_SIZE) * 8;
	join.inputs = {CostRows(3, 8), CostRows(rows, 8)};
	join.output = CostRows(rows, 16);
	join.operation = CostOperation::POSITIONAL_SCAN;
	CostEstimate right;
	right.total = 12;
	auto scan = model.Estimate(join, resources, {CostEstimate(), right});
	REQUIRE(scan.feasible);
	CHECK(scan.cpu_work == rows);
	CHECK(scan.write_bytes == 0);
	CHECK(scan.peak_memory_bytes == STANDARD_VECTOR_SIZE * 16);
	join.operation = CostOperation::POSITIONAL_JOIN;
	auto buffered = model.Estimate(join, resources, {CostEstimate(), right});
	REQUIRE(buffered.feasible);
	CHECK(buffered.build_rows == rows);
	CHECK(buffered.probe_rows == 3);
	CHECK(buffered.cpu_work == 2 * rows);
	CHECK(buffered.write_bytes == rows * 8);
	CHECK(buffered.startup >= right.total);
	CHECK(buffered.total > scan.total);
	CHECK(model.GetLowerBound(join, resources, {CostEstimate(), right}).total <= buffered.total);
	resources.memory_limit_bytes = STANDARD_VECTOR_SIZE * 16;
	CHECK_FALSE(model.Estimate(join, resources, {CostEstimate(), right}).feasible);
	join.build_child = 0;
	CHECK_THROWS(model.Estimate(join, resources, {CostEstimate(), right}));
}

TEST_CASE("Recursive union repeats step work while rotating two frontier buffers",
          "[cbo][cbo_cost_search][cbo_recursive_cte]") {
	NativeCostModel model;
	CostResources resources;
	CostInput input;
	input.operation = CostOperation::RECURSIVE_UNION_ALL;
	input.inputs = {CostRows(5), CostRows(3)};
	input.output = CostRows(3005);
	vector<CostEstimate> children(2);
	children[0].total = 10;
	children[0].cpu_work = 4;
	children[0].peak_memory_bytes = 100;
	children[1].total = 20;
	children[1].startup = 17;
	children[1].cpu_work = 9;
	children[1].read_bytes = 16;
	children[1].write_bytes = 24;
	children[1].spill_bytes = 32;
	children[1].peak_memory_bytes = 200;
	const auto plain = model.Estimate(input, resources, children);
	REQUIRE(plain.feasible);
	CHECK(plain.child_cost == 10 + 1000 * 20);
	CHECK(plain.cpu_work == 4 + 1000 * 9 + 3005);
	CHECK(plain.read_bytes == 1000 * 16 + 3005 * 8);
	CHECK(plain.write_bytes == 1000 * 24 + 3005 * 8);
	CHECK(plain.spill_bytes == 1000 * 32);
	CHECK(plain.peak_memory_bytes == 300 + (5 + 3) * 8);
	CHECK(plain.memory_is_estimate);
	CHECK(plain.startup == 10 + 5 + 40.0 / 4096);
	CHECK(model.GetLowerBound(input, resources, children).total <= plain.total);
	input.ref_recurring = true;
	const auto history = model.Estimate(input, resources, children);
	REQUIRE(history.feasible);
	CHECK(history.peak_memory_bytes == plain.peak_memory_bytes + 3005 * 8);
	CHECK(history.write_bytes == plain.write_bytes + 3005 * 8);
	CHECK(history.startup == plain.startup);
	input.operation = CostOperation::RECURSIVE_UNION;
	CHECK_THROWS(model.Estimate(input, resources, children));
	input.aggregate_memory_bytes = 4096;
	const auto distinct = model.Estimate(input, resources, children);
	REQUIRE(distinct.feasible);
	CHECK(distinct.peak_memory_bytes == history.peak_memory_bytes + 4096);
	CHECK(distinct.cpu_work == history.cpu_work + 3005);
	CHECK(model.GetLowerBound(input, resources, children).total <= distinct.total);
	resources.memory_limit_bytes = distinct.peak_memory_bytes - 1;
	CHECK(model.Estimate(input, resources, children).rejection == CostRejection::MEMORY);
	resources.require_known_memory = true;
	CHECK(model.Estimate(input, resources, children).rejection == CostRejection::UNKNOWN_MEMORY);
	input.can_spill = true;
	CHECK_THROWS(model.Estimate(input, resources, children));
	input.can_spill = false;
	input.inputs[1].width_bytes = 16;
	CHECK_THROWS(model.Estimate(input, resources, children));
}

TEST_CASE("PIVOT prices output cells and retains batch memory", "[cbo][cbo_cost_search][cbo_pivot]") {
	NativeCostModel model;
	CostResources resources;
	CostInput input;
	input.operation = CostOperation::PIVOT;
	input.pivot_columns = 6;
	input.inputs = {CostRows(10, 40)};
	input.output = CostRows(10, 56);
	input.fixed_memory_bytes = 4096;
	vector<CostEstimate> children(1);
	const auto cost = model.Estimate(input, resources, children);
	REQUIRE(cost.feasible);
	CHECK(cost.cpu_work == 70);
	CHECK(cost.write_bytes == 560);
	CHECK(cost.peak_memory_bytes == 4096);
	CHECK(model.GetLowerBound(input, resources, children).total <= cost.total);
	resources.memory_limit_bytes = 4095;
	CHECK(model.Estimate(input, resources, children).rejection == CostRejection::MEMORY);
	resources.require_known_memory = true;
	CHECK(model.Estimate(input, resources, children).rejection == CostRejection::UNKNOWN_MEMORY);
}

TEST_CASE("Full recursive key probes reuse state without rescanning the table",
          "[cbo][cbo_cost_search][cbo_recursive_cte]") {
	NativeCostModel model;
	CostResources resources;
	CostInput join;
	join.operation = CostOperation::RECURSIVE_KEY_JOIN;
	join.inputs = {CostRows(4), CostRows(1000, 16)};
	join.output = CostRows(2);
	auto probe = model.Estimate(CostScan(4), resources, {});
	auto state = model.Estimate(CostScan(1000, 16), resources, {});
	auto result = model.Estimate(join, resources, {probe, state});
	REQUIRE(result.feasible);
	CHECK(result.child_cost == probe.total);
	CHECK(result.probe_rows == 4);
	CHECK(result.build_rows == 0);
	CHECK(result.read_bytes == probe.read_bytes + 4 * (8 + 16));
	CHECK(result.write_bytes == 0);
	CHECK(result.peak_memory_bytes == 0);
	auto bound = model.GetLowerBound(join, resources, {probe, state});
	CHECK(bound.total == result.total);
	join.operation = CostOperation::HASH_JOIN;
	CHECK(model.Estimate(join, resources, {probe, state}).total > result.total);
}

TEST_CASE("Partial recursive probes price index growth and fanout", "[cbo][cbo_cost_search][cbo_partial_key]") {
	NativeCostModel model;
	CostResources resources;
	CostInput join;
	join.operation = CostOperation::RECURSIVE_KEY_JOIN;
	join.recursive_partial_key = true;
	join.inputs = {CostRows(4), CostRows(1025, 16)};
	join.output = CostRows(10);
	auto probe = model.Estimate(CostScan(4), resources, {});
	auto state = model.Estimate(CostScan(1025, 16), resources, {});
	auto cost = model.Estimate(join, resources, {probe, state});
	REQUIRE(cost.feasible);
	CHECK(cost.child_cost == probe.total);
	CHECK(cost.build_rows == 1025);
	CHECK(cost.read_bytes == probe.read_bytes + 4 * 8 + 10 * 16);
	CHECK(cost.write_bytes > 0);
	CHECK(cost.peak_memory_bytes >= 2048 * sizeof(idx_t));
	CHECK(model.GetLowerBound(join, resources, {probe, state}).total <= cost.total);
	resources.memory_limit_bytes = cost.peak_memory_bytes - 1;
	CHECK(model.Estimate(join, resources, {probe, state}).rejection == CostRejection::MEMORY);
	resources.require_known_memory = true;
	CHECK(model.Estimate(join, resources, {probe, state}).rejection == CostRejection::UNKNOWN_MEMORY);
}

TEST_CASE("Keyed recursion prices state once and drains after convergence",
          "[cbo][cbo_cost_search][cbo_recursive_cte]") {
	NativeCostModel model;
	CostResources resources;
	CostInput input;
	input.operation = CostOperation::RECURSIVE_UNION_ALL;
	input.recursive_using_key = true;
	input.inputs = {CostRows(5), CostRows(3)};
	input.output = CostRows(3005, 16);
	vector<CostEstimate> children(2);
	children[1].total = 7;
	CHECK_THROWS(model.Estimate(input, resources, children));
	input.aggregate_memory_bytes = 4096;
	const auto raw = model.Estimate(input, resources, children);
	REQUIRE(raw.feasible);
	CHECK(raw.startup == raw.total);
	CHECK(raw.child_cost == 7000);
	CHECK(raw.peak_memory_bytes == 4096 + 8 * 8);
	input.ref_recurring = true;
	CHECK(model.Estimate(input, resources, children).peak_memory_bytes == raw.peak_memory_bytes);
	input.operation = CostOperation::RECURSIVE_UNION;
	const auto delta = model.Estimate(input, resources, children);
	REQUIRE(delta.feasible);
	CHECK(delta.startup == delta.total);
	CHECK(delta.peak_memory_bytes == 4096 + 8 * 16);
	CHECK(delta.write_bytes == 3005 * 16);
	CHECK(delta.cpu_work > raw.cpu_work);
	CHECK(model.GetLowerBound(input, resources, children).total <= delta.total);
	resources.memory_limit_bytes = delta.peak_memory_bytes - 1;
	CHECK(model.Estimate(input, resources, children).rejection == CostRejection::MEMORY);
	resources.require_known_memory = true;
	CHECK(model.Estimate(input, resources, children).rejection == CostRejection::UNKNOWN_MEMORY);
}

TEST_CASE("Only left Delim materializes the probe in addition to the hash build", "[cbo][cbo_cost_search][cbo_delim]") {
	NativeCostModel model;
	CostResources resources;
	CostInput join;
	join.operation = CostOperation::HASH_JOIN;
	join.inputs = {CostRows(4096, 32), CostRows(16, 16)};
	join.output = CostRows(4096);
	join.fixed_memory_bytes = 1024;
	vector<CostEstimate> children(2);
	children[0].total = 11;
	children[1].total = 13;
	join.delim_producer = 1;
	auto right = model.Estimate(join, resources, children);
	REQUIRE(right.feasible);
	join.delim_producer = 0;
	auto left = model.Estimate(join, resources, children);
	REQUIRE(left.feasible);
	CHECK(left.peak_memory_bytes >= right.peak_memory_bytes + 4096 * 32);
	CHECK(left.write_bytes >= right.write_bytes + 4096 * 32);
	CHECK(left.startup >= 24);
	CHECK(model.GetLowerBound(join, resources, children).total <= left.total);
	join.delim_producer = 2;
	CHECK_THROWS(model.Estimate(join, resources, children));
}

TEST_CASE("Inverse ASOF prices the numbered build and per-probe state", "[cbo][cbo_cost_search][cbo_asof]") {
	NativeCostModel model;
	CostResources resources;
	CostInput join;
	join.operation = CostOperation::ASOF_LOOP_JOIN;
	join.inputs = {CostRows(3, 16), CostRows(2048, 8)};
	join.output = CostRows(3);
	join.group_state_bytes = 48;
	CHECK_THROWS(model.Estimate(join, resources, {CostEstimate(), CostEstimate()}));
	join.build_child = 0;
	auto cost = model.Estimate(join, resources, {CostEstimate(), CostEstimate()});
	REQUIRE(cost.feasible);
	CHECK(cost.build_rows == 3);
	CHECK(cost.probe_rows == 2048);
	CHECK(cost.groups == 3);
	CHECK(cost.peak_memory_bytes >= 3 * (16 + 8 + 48));
	CHECK(model.GetLowerBound(join, resources, {CostEstimate(), CostEstimate()}).total <= cost.total);
	resources.memory_limit_bytes = 64;
	CHECK_FALSE(model.Estimate(join, resources, {CostEstimate(), CostEstimate()}).feasible);
}

TEST_CASE("CBO sorted ASOF retains both inputs without IEJoin union orders", "[cbo][cbo_cost_search][cbo_asof]") {
	NativeCostModel model;
	CostResources resources;
	CostInput join;
	join.operation = CostOperation::ASOF_JOIN;
	join.inputs = {CostRows(8, 16), CostRows(4, 8)};
	join.output = CostRows(8);
	vector<CostEstimate> children(2);
	children[0].total = 19;
	children[1].total = 23;
	auto cost = model.Estimate(join, resources, children);
	REQUIRE(cost.feasible);
	CHECK(cost.startup >= 42);
	CHECK(cost.peak_memory_bytes >= 8 * 16 + 4 * 8);
	CHECK(model.GetLowerBound(join, resources, children).total <= cost.total);
	join.operation = CostOperation::IE_JOIN;
	CHECK(model.Estimate(join, resources, children).cpu_work > cost.cpu_work);
	join.operation = CostOperation::ASOF_JOIN;
	join.build_child = 0;
	CHECK_THROWS(model.Estimate(join, resources, children));
}

TEST_CASE("CBO IEJoin charges both blocking inputs and the two union orders", "[cbo][cbo_cost_search][cbo_iejoin]") {
	NativeCostModel model;
	CostResources resources;
	CostInput join;
	join.operation = CostOperation::IE_JOIN;
	join.inputs = {CostRows(8, 16), CostRows(4, 8)};
	join.output = CostRows(3);
	auto left = CostEstimate();
	left.total = 19;
	auto right = CostEstimate();
	right.total = 23;
	auto cost = model.Estimate(join, resources, {left, right});
	REQUIRE(cost.feasible);
	CHECK(cost.build_rows == 4);
	CHECK(cost.probe_rows == 8);
	CHECK(cost.startup >= left.total + right.total);
	CHECK(cost.startup < cost.total);
	CHECK(cost.memory_is_estimate);
	CHECK(cost.peak_memory_bytes >= 8 * 16 + 4 * 8 + 12 * 4 * sizeof(int64_t));
	join.range_join_residuals = 1;
	auto extra = model.Estimate(join, resources, {left, right});
	CHECK(extra.cpu_work == Approx(cost.cpu_work + 8));
	CHECK(model.GetLowerBound(join, resources, {left, right}).total <= extra.total);
	resources.memory_limit_bytes = 128;
	CHECK_FALSE(model.Estimate(join, resources, {left, right}).feasible);
	join.build_child = 0;
	CHECK_THROWS(model.Estimate(join, resources, {left, right}));
}

TEST_CASE("CBO piecewise merge prices a global build and bounded probe batches", "[cbo][cbo_cost_search][cbo_pwmj]") {
	NativeCostModel model;
	CostResources resources;
	CostInput join;
	join.operation = CostOperation::PIECEWISE_MERGE_JOIN;
	join.output = CostRows(8);
	const auto rows = double(STANDARD_VECTOR_SIZE) + 1;
	join.inputs = {CostRows(rows, 8), CostRows(4, 16)};
	auto cost = model.Estimate(join, resources, {CostEstimate(), CostEstimate()});
	REQUIRE(cost.feasible);
	CHECK(cost.build_rows == 4);
	CHECK(cost.probe_rows == rows);
	CHECK(cost.peak_memory_bytes == 64 + 8 * double(STANDARD_VECTOR_SIZE));
	CHECK(cost.write_bytes == 64 + rows * 8);
	CHECK(cost.read_bytes == 3 * 64 + rows * 16);
	CHECK(cost.startup < cost.total);
	CHECK(model.GetLowerBound(join, resources).total <= cost.total);
	join.build_child = 0;
	CHECK_THROWS(model.Estimate(join, resources, {CostEstimate(), CostEstimate()}));
}

TEST_CASE("CBO hash build trades payload width against row count", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostResources resources;
	CostInput join;
	join.operation = CostOperation::HASH_JOIN;
	join.output = CostRows(200);
	join.inputs = {CostRows(300, 10), CostRows(200, 16)};
	auto estimate = [&](idx_t build) {
		join.build_child = build;
		return model.Estimate(join, resources, {CostEstimate(), CostEstimate()});
	};
	CHECK(estimate(1).total < estimate(0).total);
	join.inputs[1] = CostRows(200, 32);
	CHECK(estimate(0).total < estimate(1).total);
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
	// The four two-word tuples require four additional writes.
	CHECK(large_build.cpu_work - small_build.cpu_work == 92);
	join.inputs[1] = CostRows(4, 8);
	join.build_child = 1;
	auto narrow_build = model.Estimate(join, resources, {CostEstimate(), CostEstimate()});
	join.build_child = 0;
	auto narrow_probe = model.Estimate(join, resources, {CostEstimate(), CostEstimate()});
	CHECK(narrow_probe.cpu_work - narrow_build.cpu_work == 96);
	CHECK(large_build.write_bytes == 800);
	CHECK(small_build.write_bytes == 64);
	CHECK(small_build.total < large_build.total);
	CHECK(model.GetLowerBound(join, resources).total <= large_build.total);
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

TEST_CASE("CBO parent state can share memory with an evictable child", "[cbo][cbo_spill_memory]") {
	NativeCostModel model;
	CostResources resources;
	resources.memory_limit_bytes = 100;
	CostInput sort;
	sort.operation = CostOperation::SORT;
	sort.output = CostRows(100);
	sort.inputs = {CostRows(100)};
	sort.fixed_memory_bytes = 20;
	sort.can_spill = true;
	sort.can_spill_while_scanning = true;
	auto child = model.Estimate(sort, resources, {CostEstimate()});
	REQUIRE(child.feasible);
	REQUIRE(child.peak_memory_bytes == 100);
	REQUIRE(child.reclaimable_memory_bytes == 80);

	CostInput aggregate;
	aggregate.operation = CostOperation::HASH_AGGREGATE;
	aggregate.inputs = {sort.output};
	aggregate.output = CostRows(1);
	aggregate.groups = 1;
	aggregate.group_state_bytes = 24;
	auto parent = model.Estimate(aggregate, resources, {child});
	REQUIRE(parent.feasible);
	REQUIRE(parent.peak_memory_bytes == 100);
	REQUIRE(parent.reclaimable_memory_bytes == 56);
	REQUIRE(parent.spill_bytes > child.spill_bytes);
	REQUIRE(parent.total > child.total);
	REQUIRE(model.GetLowerBound(aggregate, resources).total <= parent.total);
	auto grandparent = model.Estimate(aggregate, resources, {parent});
	REQUIRE(grandparent.feasible);
	REQUIRE(grandparent.peak_memory_bytes == 100);
	REQUIRE(grandparent.reclaimable_memory_bytes == 32);
	REQUIRE(grandparent.spill_bytes > parent.spill_bytes);

	// Sink spilling alone does not promise that source buffers can be reclaimed.
	sort.can_spill_while_scanning = false;
	auto pinned = model.Estimate(sort, resources, {CostEstimate()});
	REQUIRE(pinned.feasible);
	REQUIRE(pinned.reclaimable_memory_bytes == 0);
	REQUIRE_FALSE(model.Estimate(aggregate, resources, {pinned}).feasible);

	aggregate.group_state_bytes = 81;
	REQUIRE_FALSE(model.Estimate(aggregate, resources, {child}).feasible);

	sort.can_spill_while_scanning = true;
	sort.can_spill = false;
	REQUIRE_THROWS_WITH(model.GetLowerBound(sort, resources), Catch::Contains("requires spill support"));
	for (auto invalid :
	     {-1.0, 101.0, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
		child.reclaimable_memory_bytes = invalid;
		REQUIRE_THROWS(model.Estimate(aggregate, resources, {child}));
	}
}

TEST_CASE("CBO spill retention stays within the limit after large estimates", "[cbo][cbo_spill_memory]") {
	NativeCostModel model;
	CostResources resources;
	resources.memory_limit_bytes = 100;
	CostInput sort;
	sort.operation = CostOperation::SORT;
	sort.inputs = {CostRows(1, std::ldexp(1.0, 60))};
	sort.output = CostRows(1);
	sort.fixed_memory_bytes = 20;
	sort.can_spill = sort.can_spill_while_scanning = true;
	auto result = model.Estimate(sort, resources, {CostEstimate()});
	REQUIRE(result.feasible);
	REQUIRE(result.peak_memory_bytes == 100);
	REQUIRE(result.reclaimable_memory_bytes == 80);
	REQUIRE(std::isfinite(result.spill_bytes));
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
	CHECK(result.write_bytes == 80);
	input.inputs[0] = CostRows(0);
	input.output = CostRows(0);
	auto empty_probe = model.Estimate(input, resources, {CostEstimate(), CostEstimate()});
	CHECK(empty_probe.cpu_work == 5);
	CHECK(empty_probe.write_bytes == 80);
	input.build_child = 0;
	auto empty_build = model.Estimate(input, resources, {CostEstimate(), CostEstimate()});
	CHECK(empty_build.write_bytes == 0);
	CHECK(empty_build.total < empty_probe.total);
	CHECK(model.GetLowerBound(input, resources).total <= empty_build.total);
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
	aggregate.aggregate_state_work = CostAggregateStateWork();
	auto &work = *aggregate.aggregate_state_work;
	work.merge_key_work = 4;
	work.combine_states = 1;
	work.import_states = 3;
	work.finalize_states = 3;
	work.startup_merge_work = 3;
	work.startup_finalize_states = 1;
	result = model.Estimate(aggregate, resources, {child});
	CHECK(result.total - result.startup == Approx(10));
	work.startup_merge_work = 9;
	REQUIRE_THROWS_WITH(model.Estimate(aggregate, resources, {child}), Catch::Contains("startup exceeds total merge"));
}

TEST_CASE("CBO dense count updates and projection setup preserve startup and lower bounds", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostResources resources;
	auto child = model.Estimate(CostScan(100), resources, {});
	CostInput input;
	input.operation = CostOperation::PERFECT_HASH_AGGREGATE;
	input.inputs = {CostRows(100)};
	input.output = CostRows(3);
	input.groups = 3;
	input.group_state_bytes = 24;
	input.allocated_groups = 8;
	input.aggregate_state_work = CostAggregateStateWork();
	auto &work = *input.aggregate_state_work;
	work.update_rows = 200;
	auto full = model.Estimate(input, resources, {child});
	work.validity_count_rows = 100;
	auto mixed = model.Estimate(input, resources, {child});
	CHECK(full.total - mixed.total == Approx(37.5));
	CHECK(full.startup - mixed.startup == Approx(37.5));
	CHECK(model.GetLowerBound(input, resources).total <= mixed.total);
	work.validity_count_rows = 201;
	REQUIRE_THROWS_WITH(model.Estimate(input, resources, {child}),
	                    Catch::Contains("Invalid dense validity count work"));
	work.validity_count_rows = 100;
	input.operation = CostOperation::HASH_AGGREGATE;
	REQUIRE_THROWS_WITH(model.Estimate(input, resources, {child}),
	                    Catch::Contains("Invalid dense validity count work"));

	CostInput projection;
	projection.operation = CostOperation::PROJECTION;
	projection.inputs = {input.output};
	projection.output = input.output;
	auto ordinary = model.Estimate(projection, resources, {mixed});
	const auto source = GENERATE(CostFinalizeSource::PERFECT_HASH, CostFinalizeSource::UNGROUPED);
	projection.finalize_source = source;
	auto finalize = model.Estimate(projection, resources, {mixed});
	CHECK(finalize.total > ordinary.total);
	CHECK(finalize.startup - ordinary.startup == Approx(finalize.total - ordinary.total));
	CHECK(model.GetLowerBound(projection, resources).total <= finalize.total);
	projection.operation = CostOperation::VECTOR_PROJECTION;
	REQUIRE_THROWS_WITH(model.Estimate(projection, resources, {mixed}),
	                    Catch::Contains("Aggregate finalization requires a projection"));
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

TEST_CASE("CBO internal Window costs preserve resource and lower-bound contracts", "[cbo][cbo_bag_window_cost]") {
	NativeCostModel model;
	CostInput input;
	input.operation = CostOperation::EXCEPT_ALL;
	input.inputs = {CostRows(10), CostRows(20)};
	input.output = CostRows(5);
	input.window_inputs = {{CostRows(10, 17), true}, {CostRows(20, 17), true}};
	CostResources resources;
	resources.require_known_memory = true;
	auto base = model.Estimate(input, resources, {CostEstimate(), CostEstimate()});
	REQUIRE(base.feasible);
	REQUIRE_FALSE(base.memory_is_estimate);
	REQUIRE(model.GetLowerBound(input, resources).total <= base.total);
	input.window_inputs[0].sort_key_bytes = 24;
	input.window_inputs[0].sort_payload_bytes = 8;
	auto packed = model.Estimate(input, resources, {CostEstimate(), CostEstimate()});
	REQUIRE(packed.feasible);
	REQUIRE(packed.cpu_work > base.cpu_work);
	REQUIRE(packed.write_bytes > base.write_bytes);
	REQUIRE(packed.read_bytes > base.read_bytes);
	REQUIRE(packed.peak_memory_bytes > base.peak_memory_bytes);
	REQUIRE(packed.startup > base.startup);
	REQUIRE(model.GetLowerBound(input, resources).total <= packed.total);
	input.window_inputs[0].variable_sort_width = true;
	REQUIRE(model.Estimate(input, resources, {CostEstimate(), CostEstimate()}).rejection ==
	        CostRejection::UNKNOWN_MEMORY);
	input.window_inputs[0].variable_sort_width = false;
	input.window_inputs[0].sort_key_bytes = std::numeric_limits<double>::quiet_NaN();
	REQUIRE_THROWS(model.GetLowerBound(input, resources));
	input.window_inputs[0].sort_key_bytes = 0;
	REQUIRE_THROWS(model.GetLowerBound(input, resources));
	input.window_inputs[0].sort_payload_bytes = 0;
	input.window_inputs[0].variable_sort_width = true;
	REQUIRE_THROWS(model.GetLowerBound(input, resources));
	input.window_inputs[0].variable_sort_width = false;
	input.window_inputs[0].grouping.width_bytes *= 4;
	auto wider = model.Estimate(input, resources, {CostEstimate(), CostEstimate()});
	REQUIRE(wider.cpu_work > base.cpu_work);
	REQUIRE(wider.write_bytes > base.write_bytes);
	REQUIRE(wider.peak_memory_bytes > base.peak_memory_bytes);
	resources.memory_limit_bytes = wider.peak_memory_bytes - 1;
	REQUIRE(model.Estimate(input, resources, {CostEstimate(), CostEstimate()}).rejection == CostRejection::MEMORY);
	resources.memory_limit_bytes = std::numeric_limits<double>::max();
	input.window_inputs[0].grouping.has_variable_width = true;
	REQUIRE(model.Estimate(input, resources, {CostEstimate(), CostEstimate()}).rejection ==
	        CostRejection::UNKNOWN_MEMORY);
	resources.require_known_memory = false;
	auto variable = model.Estimate(input, resources, {CostEstimate(), CostEstimate()});
	REQUIRE(variable.feasible);
	REQUIRE(variable.memory_is_estimate);
	REQUIRE_FALSE(variable.statistics_unknown);
	input.window_inputs[0].grouping.has_unknown_rows = true;
	REQUIRE(model.Estimate(input, resources, {CostEstimate(), CostEstimate()}).statistics_unknown);
	input.window_inputs[0].grouping.width_bytes = std::numeric_limits<double>::quiet_NaN();
	REQUIRE_THROWS(model.GetLowerBound(input, resources));
	input.window_inputs[0].grouping.width_bytes = 17;
	input.window_inputs[0].grouping.local_rows--;
	REQUIRE_THROWS(model.GetLowerBound(input, resources));
	input.window_inputs[0].grouping.local_rows++;
	input.window_inputs.pop_back();
	REQUIRE_THROWS(model.GetLowerBound(input, resources));
}

TEST_CASE("CBO UNION ALL routing does not reread or process child rows", "[cbo][cbo_setops][cbo_union_routing]") {
	NativeCostModel model;
	CostInput input;
	input.operation = CostOperation::UNION_ALL;
	input.inputs = {CostRows(100, 16), CostRows(200, 32)};
	input.output = CostRows(300, 32);
	CostEstimate left;
	left.total = 10;
	left.startup = 1;
	left.cpu_work = 9;
	left.read_bytes = 4096;
	left.peak_memory_bytes = 16;
	CostEstimate right;
	right.total = 20;
	right.startup = 2;
	right.cpu_work = 18;
	right.read_bytes = 8192;
	right.peak_memory_bytes = 32;
	auto routing = model.Estimate(input, CostResources(), {left, right});
	REQUIRE(routing.feasible);
	REQUIRE(routing.child_cost == 30);
	REQUIRE(routing.read_bytes == 12288);
	REQUIRE(routing.write_bytes == 0);
	REQUIRE(routing.peak_memory_bytes == 48);
	REQUIRE(routing.total > routing.child_cost);

	input.inputs = {CostRows(100000000, 4096), CostRows(200000000, 4096)};
	input.output = CostRows(300000000, 4096);
	auto large = model.Estimate(input, CostResources(), {left, right});
	REQUIRE(large.feasible);
	REQUIRE(large.cpu_work == routing.cpu_work);
	REQUIRE(large.read_bytes == routing.read_bytes);
	REQUIRE(large.total == routing.total);
	REQUIRE(model.GetLowerBound(input, CostResources()).total <= large.total);

	input.inputs.push_back(CostRows(0));
	auto nary = model.Estimate(input, CostResources(), {left, right, CostEstimate()});
	REQUIRE(nary.feasible);
	REQUIRE(nary.cpu_work > large.cpu_work);
	REQUIRE(nary.read_bytes == routing.read_bytes);
}

TEST_CASE("CBO cost walks poll for interruption inside large operator inputs",
          "[cbo][cbo_cost_search][cbo_cost_poll]") {
	constexpr idx_t width = 257;
	const bool bound = GENERATE(false, true);
	CostInput input;
	input.inputs = {CostRows(100)};
	input.output = input.inputs[0];
	SECTION("window stages") {
		input.operation = CostOperation::WINDOW;
		CostInput stage;
		stage.operation = CostOperation::PROJECTION;
		stage.inputs = input.inputs;
		stage.output = input.output;
		input.window_stages.resize(width, stage);
	}
	SECTION("wide union") {
		input.operation = CostOperation::UNION_ALL;
		input.inputs.resize(width, input.output);
	}
	SECTION("distinct replays") {
		input.operation = CostOperation::UNGROUPED_AGGREGATE;
		input.distinct_inputs.resize(width, input.output);
		input.output = CostRows(1);
		input.groups = 1;
		input.group_state_bytes = 8;
	}
	SECTION("mixed CTE storage vectors") {
		input.operation = CostOperation::CTE;
		input.inputs.push_back(input.output);
		input.cte_policy = CTEExecutionPolicy::MATERIALIZE;
		input.cte_materialization_rows = 128 * STANDARD_VECTOR_SIZE;
		input.column_data_block = CostColumnDataBlock {1024, 4096, vector<idx_t>(width, 3)};
		input.column_data_block->vector_bytes.back() = 5;
	}
	SECTION("dedicated CTE heaps") {
		input.operation = CostOperation::CTE;
		input.inputs.push_back(input.output);
		input.cte_policy = CTEExecutionPolicy::MATERIALIZE;
		input.cte_materialization_rows = 100;
		input.column_data_block = CostColumnDataBlock {1024, 4096, vector<idx_t>(width, 8)};
		for (idx_t i = 0; i < width; i++) {
			input.column_data_block->dedicated_heaps.push_back({i, 8192});
		}
	}
	vector<CostEstimate> children(input.inputs.size());
	auto price = [&](const NativeCostModel &model) {
		return bound ? model.GetLowerBound(input, {}, children) : model.Estimate(input, {}, children);
	};
	const auto expected = price(NativeCostModel());
	idx_t checks = 0;
	idx_t stop = 0;
	NativeCostModel model([&]() {
		if (++checks == stop) {
			throw InterruptException();
		}
	});
	CHECK(price(model).total == expected.total);
	REQUIRE(checks > 4);
	// Stop in the last loop before the final publication check.
	stop = checks - 1;
	checks = 0;
	REQUIRE_THROWS_MATCHES(price(model), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
	CHECK(checks == stop);
	auto retried = price(model);
	CHECK(retried.total == expected.total);
	CHECK(retried.peak_memory_bytes == expected.peak_memory_bytes);
	CHECK(retried.child_cost == expected.child_cost);
}

TEST_CASE("CBO Window pipelines compose fixed native stages and retain resource bounds",
          "[cbo][cbo_window_pipeline_cost]") {
	NativeCostModel model;
	CostInput pipeline;
	pipeline.operation = CostOperation::WINDOW;
	pipeline.inputs = {CostRows(100)};
	pipeline.output = CostRows(100, 16);
	CostInput materialize;
	materialize.operation = CostOperation::MATERIALIZE;
	materialize.inputs = pipeline.inputs;
	materialize.output = CostRows(100, 40);
	materialize.can_spill = true;
	CostInput project;
	project.operation = CostOperation::PROJECTION;
	project.inputs = {materialize.output};
	project.output = pipeline.output;
	project.extra_cpu_work = 300;
	pipeline.window_stages = {materialize, project};
	auto child = model.Estimate(CostScan(100), {}, {});
	auto first = model.Estimate(materialize, {}, {child});
	CHECK(first.write_bytes - child.write_bytes == 4000);
	auto expected = model.Estimate(project, {}, {first});
	auto actual = model.Estimate(pipeline, {}, {child});
	REQUIRE(actual.feasible);
	CHECK(actual.total == expected.total);
	CHECK(actual.cpu_work == expected.cpu_work);
	CHECK(actual.read_bytes == expected.read_bytes);
	CHECK(actual.write_bytes == expected.write_bytes);
	CHECK(actual.startup == expected.startup);
	CHECK(actual.peak_memory_bytes == expected.peak_memory_bytes);
	CHECK(actual.child_cost == child.total);
	CHECK(model.GetLowerBound(pipeline, {}).total <= actual.total);
	CHECK(model.GetLowerBound(pipeline, {}, {child}).total <= actual.total);
	pipeline.executions = 3;
	materialize.executions = 3;
	project.executions = 3;
	auto repeated = model.Estimate(pipeline, {}, {child});
	auto repeated_first = model.Estimate(materialize, {}, {child});
	CHECK(repeated.total == model.Estimate(project, {}, {repeated_first}).total);
	CostResources resources;
	resources.memory_limit_bytes = 400;
	auto spilled = model.Estimate(pipeline, resources, {child});
	REQUIRE(spilled.feasible);
	CHECK(spilled.spill_bytes > 0);
	pipeline.window_stages[0].can_spill = false;
	CHECK_FALSE(model.Estimate(pipeline, resources, {child}).feasible);
	pipeline.window_stages[0].variable_state = true;
	resources.require_known_memory = true;
	CHECK(model.Estimate(pipeline, resources, {child}).rejection == CostRejection::UNKNOWN_MEMORY);
	pipeline.window_stages[0].operation = CostOperation::WINDOW;
	CHECK_THROWS(model.GetLowerBound(pipeline, {}));
	pipeline.window_stages.clear();
	CHECK_THROWS(model.GetLowerBound(pipeline, {}));
}

TEST_CASE("CBO native aggregate memory includes its resident floor once", "[cbo][cbo_aggregate_memory]") {
	NativeCostModel model;
	CostResources resources;
	resources.memory_limit_bytes = 100;
	CostInput aggregate;
	aggregate.operation = CostOperation::HASH_AGGREGATE;
	aggregate.output = CostRows(3);
	aggregate.inputs = {CostRows(100)};
	aggregate.groups = 3;
	aggregate.group_state_bytes = 24;
	aggregate.fixed_memory_bytes = 24;
	aggregate.aggregate_memory_bytes = 96;
	aggregate.can_spill = aggregate.can_spill_while_scanning = true;
	auto result = model.Estimate(aggregate, resources, {CostEstimate()});
	REQUIRE(result.feasible);
	REQUIRE(result.peak_memory_bytes == 96);
	REQUIRE(result.reclaimable_memory_bytes == 72);
	aggregate.aggregate_memory_bytes = 200;
	result = model.Estimate(aggregate, resources, {CostEstimate()});
	REQUIRE(result.feasible);
	REQUIRE(result.peak_memory_bytes == 100);
	REQUIRE(result.reclaimable_memory_bytes == 76);
	REQUIRE(result.spill_bytes > 0);
	aggregate.aggregate_memory_bytes = 8;
	result = model.Estimate(aggregate, resources, {CostEstimate()});
	REQUIRE(result.peak_memory_bytes == 24);
	REQUIRE(result.reclaimable_memory_bytes == 0);
	aggregate.aggregate_memory_bytes = std::numeric_limits<double>::quiet_NaN();
	REQUIRE_THROWS(model.GetLowerBound(aggregate, resources));
	aggregate.aggregate_memory_bytes = 96;
	aggregate.operation = CostOperation::PERFECT_HASH_AGGREGATE;
	REQUIRE_THROWS_WITH(model.GetLowerBound(aggregate, resources), Catch::Contains("requires a hash aggregate"));
}

TEST_CASE("CBO deferred native memory remains unknown to strict admission", "[cbo][cbo_aggregate_memory]") {
	NativeCostModel model;
	CostResources resources;
	resources.memory_limit_bytes = 100;
	auto input = CostScan(1);
	input.memory_check_deferred = true;
	auto result = model.Estimate(input, resources, {});
	REQUIRE(result.feasible);
	REQUIRE(result.memory_check_deferred);
	REQUIRE(result.memory_is_estimate);
	REQUIRE(result.reclaimable_memory_bytes == 0);
	CostInput parent;
	parent.operation = CostOperation::PROJECTION;
	parent.inputs = {input.output};
	parent.output = input.output;
	auto combined = model.Estimate(parent, resources, {result});
	REQUIRE(combined.memory_check_deferred);
	REQUIRE(combined.memory_is_estimate);
	resources.require_known_memory = true;
	REQUIRE(model.Estimate(input, resources, {}).rejection == CostRejection::UNKNOWN_MEMORY);
	input.memory_check_deferred = false;
	input.variable_state = true;
	REQUIRE(model.Estimate(input, resources, {}).rejection == CostRejection::UNKNOWN_MEMORY);
}

TEST_CASE("CBO materialized CTE separates drained hash state from consumer memory", "[cbo][cbo_cost_search]") {
	NativeCostModel model;
	CostResources resources;
	resources.memory_limit_bytes = 100;
	CostEstimate scan;
	scan.peak_memory_bytes = 12;
	CostInput aggregate;
	aggregate.operation = CostOperation::HASH_AGGREGATE;
	aggregate.inputs = {CostRows(100)};
	aggregate.output = CostRows(1);
	aggregate.groups = 1;
	aggregate.group_state_bytes = 8;
	aggregate.fixed_memory_bytes = 56;
	aggregate.aggregate_memory_bytes = 56;
	aggregate.can_spill = aggregate.can_spill_while_scanning = true;
	auto producer = model.Estimate(aggregate, resources, {scan});
	REQUIRE(producer.peak_memory_bytes == 68);
	CostInput projection;
	projection.operation = CostOperation::PASS_THROUGH;
	projection.inputs = {aggregate.output};
	projection.output = aggregate.output;
	auto projected = model.Estimate(projection, resources, {producer});
	CostEstimate consumer;
	consumer.peak_memory_bytes = 80;
	CostInput cte;
	cte.operation = CostOperation::CTE;
	cte.inputs = {projection.output, CostRows(1)};
	cte.output = cte.inputs[1];
	cte.cte_materialization_rows = 1;
	cte.cte_policy = CTEExecutionPolicy::MATERIALIZE;
	auto cost = model.Estimate(cte, resources, {projected, consumer});
	REQUIRE(cost.feasible);
	CHECK(cost.peak_memory_bytes == 100);
	CHECK(cost.spill_bytes == 0);
	consumer.peak_memory_bytes++;
	CHECK_FALSE(model.Estimate(cte, resources, {projected, consumer}).feasible);
	consumer.peak_memory_bytes = 20;
	CHECK(model.Estimate(cte, resources, {projected, consumer}).peak_memory_bytes == 76);
	consumer.peak_memory_bytes = 80;
	aggregate.can_spill_while_scanning = false;
	auto pinned = model.Estimate(aggregate, resources, {scan});
	CHECK_FALSE(model.Estimate(cte, resources, {pinned, consumer}).feasible);
	cte.cte_policy = CTEExecutionPolicy::ADAPTIVE;
	cte.cte_materialization_rows = optional_idx();
	CHECK_FALSE(model.Estimate(cte, resources, {projected, consumer}).feasible);
}

TEST_CASE("CBO CTE cost stores the producer width once and defers unknown execution memory",
          "[cbo][cbo_cost_search][cbo_a54_cte_search]") {
	NativeCostModel model;
	CostInput cte;
	cte.operation = CostOperation::CTE;
	cte.inputs = {CostRows(8, 16), CostRows(5, 8)};
	cte.output = CostRows(5, 8);
	cte.memory_check_deferred = true;
	CostEstimate producer;
	producer.total = 2;
	CostEstimate consumer;
	consumer.total = 3;
	CostResources resources;
	auto result = model.Estimate(cte, resources, {producer, consumer});
	REQUIRE(result.feasible);
	CHECK(result.child_cost == 5);
	CHECK(result.global_rows == 5);
	CHECK(result.read_bytes == 128);
	CHECK(result.write_bytes == 128);
	CHECK(result.peak_memory_bytes == 128);
	CHECK(result.memory_is_estimate);
	CHECK(model.GetLowerBound(cte, resources).total <= result.total);
	resources.require_known_memory = true;
	auto rejected = model.Estimate(cte, resources, {producer, consumer});
	CHECK_FALSE(rejected.feasible);
	CHECK(rejected.rejection == CostRejection::UNKNOWN_MEMORY);
}

TEST_CASE("CBO cross product build blocks affect admission and preserve the cost bound",
          "[cbo][cbo_cost_search][cbo_cross_blocks]") {
	NativeCostModel model;
	CostInput join;
	join.operation = CostOperation::NESTED_LOOP_JOIN;
	join.inputs = {CostRows(3), CostRows(1)};
	join.output = CostRows(3);
	CostResources resources;
	const vector<CostEstimate> children(2);
	const auto plain = model.Estimate(join, resources, children);
	CHECK(plain.GetRequiredPeakMemory() == 8);
	join.column_data_block = CostColumnDataBlock {248, 256, {128}};
	resources.memory_limit_bytes = 256;
	const auto cost = model.Estimate(join, resources, children);
	REQUIRE(cost.feasible);
	CHECK(cost.GetRequiredPeakMemory() == 256);
	CHECK(cost.total == plain.total);
	const auto lower = model.GetLowerBound(join, resources, children);
	CHECK(lower.feasible);
	CHECK(lower.total <= cost.total);
	CHECK(lower.peak_memory_bytes == cost.peak_memory_bytes);
	resources.memory_limit_bytes = 255;
	CHECK(model.Estimate(join, resources, children).rejection == CostRejection::MEMORY);
	CHECK(model.GetLowerBound(join, resources).rejection == CostRejection::MEMORY);
	join.operation = CostOperation::HASH_JOIN;
	REQUIRE_THROWS_WITH(model.GetLowerBound(join, resources), Catch::Contains("Invalid CBO column data block layout"));
}

TEST_CASE("CBO adaptive CTE lower bounds do not require optional producer materialization",
          "[cbo][cbo_cost_search][cbo_a54_cte_admission]") {
	NativeCostModel model;
	CostInput cte;
	cte.operation = CostOperation::CTE;
	cte.inputs = {CostRows(8, 16), CostRows(1, 8)};
	cte.output = CostRows(1, 8);
	cte.memory_check_deferred = true;
	cte.column_data_block = CostColumnDataBlock {248, 256, {}};
	CostResources resources;
	resources.memory_limit_bytes = 64;
	auto lower = model.GetLowerBound(cte, resources);
	CHECK(lower.feasible);
	CHECK(lower.cpu_work == 0);
	CHECK(lower.read_bytes == 0);
	CHECK(lower.write_bytes == 0);
	CHECK(lower.startup == 0);
	CHECK(lower.peak_memory_bytes == 0);
	CHECK(lower.total == 0);

	cte.inputs[0] = CostRows(0, 16);
	cte.cte_materialization_rows = 0;
	for (auto policy : {CTEExecutionPolicy::ADAPTIVE, CTEExecutionPolicy::MATERIALIZE}) {
		cte.cte_policy = policy;
		cte.memory_check_deferred = policy == CTEExecutionPolicy::ADAPTIVE;
		const auto empty = model.Estimate(cte, resources, {CostEstimate(), CostEstimate()});
		REQUIRE(empty.feasible);
		CHECK(empty.cpu_work == 1);
		CHECK(empty.startup > 0);
		CHECK(model.GetLowerBound(cte, resources).total <= empty.total);
		CHECK(empty.peak_memory_bytes == 0);
		CHECK(empty.write_bytes == 0);
	}
}

TEST_CASE("CBO direct CTE pushes avoid table transfers while preserving conditional admission",
          "[cbo][cbo_cost_search][cbo_a54_cte_admission]") {
	NativeCostModel model;
	CostInput cte;
	cte.operation = CostOperation::CTE;
	cte.inputs = {CostRows(STANDARD_VECTOR_SIZE + 1, 16), CostRows(1, 8)};
	cte.output = CostRows(1, 8);
	cte.cte_delivery.direct = 2;
	CostResources resources;
	CostEstimate producer;
	producer.write_bytes = 42;
	producer.read_bytes = 84;
	const auto cost = model.Estimate(cte, resources, {producer, CostEstimate()});
	REQUIRE(cost.feasible);
	CHECK(cost.cpu_work == 4);
	CHECK(cost.write_bytes == 42);
	CHECK(cost.read_bytes == 84);
	CHECK(cost.GetRequiredPeakMemory() == 0);
	REQUIRE(cost.deferred_memory);
	CHECK(cost.deferred_memory->conditional_peak_bytes == (STANDARD_VECTOR_SIZE + 1) * 16);
	cte.direct_grouped_consumers = 2;
	const auto fixed = model.Estimate(cte, resources, {producer, CostEstimate()});
	REQUIRE(fixed.deferred_memory);
	CHECK(fixed.deferred_memory->conditional_peak_bytes == 0);
	CHECK(fixed.total == cost.total);
	cte.direct_grouped_consumers = 1;
	REQUIRE_THROWS_WITH(model.Estimate(cte, resources, {producer, CostEstimate()}),
	                    Catch::Contains("Fixed grouped CTE delivery"));
	cte.direct_grouped_consumers = 0;
	CHECK(model.GetLowerBound(cte, resources).total == 0);
	cte.cte_policy = CTEExecutionPolicy::MATERIALIZE;
	REQUIRE_THROWS_WITH(model.Estimate(cte, resources, {producer, CostEstimate()}),
	                    Catch::Contains("Consumer delivery requires an adaptive CTE cost"));
}

TEST_CASE("CBO buffered CTE delivery shares one pool and creates a spool above the watermark",
          "[cbo][cbo_cost_search][cbo_a54_cte_admission][cbo_cte_buffered_cost]") {
	const auto shape = GENERATE(0, 1, 2, 3);
	const auto capacity = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * STANDARD_VECTOR_SIZE;
	const auto rows =
	    GENERATE(idx_t(0), idx_t(1), idx_t(PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * STANDARD_VECTOR_SIZE),
	             idx_t(PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * STANDARD_VECTOR_SIZE + 1));
	CAPTURE(shape, rows);
	NativeCostModel model;
	CostInput cte;
	cte.operation = CostOperation::CTE;
	cte.inputs = {CostRows(rows, 8), CostRows(1, 8)};
	cte.output = CostRows(1, 8);
	cte.cte_delivery.buffered = shape == 1 ? 2 : 1;
	cte.cte_delivery.direct = shape == 2;
	cte.cte_delivery.materialized = shape == 3;
	CostResources resources;
	const auto cost = model.Estimate(cte, resources, {CostEstimate(), CostEstimate()});
	REQUIRE(cost.feasible);
	const auto chunks = (rows + STANDARD_VECTOR_SIZE - 1) / STANDARD_VECTOR_SIZE;
	const bool spool = (shape == 1 || shape == 2) && rows > capacity;
	const auto pool = spool ? rows : MinValue<idx_t>(rows, capacity);
	const auto copied = pool + (spool || shape == 3 ? rows : 0);
	CHECK(cost.read_bytes == double(copied * 8));
	CHECK(cost.write_bytes == double(copied * 8));
	CHECK(cost.cpu_work == (rows ? double(copied + (shape == 2 ? chunks : 0)) : 1.0));
	CHECK(cost.GetRequiredPeakMemory() == 0);
	REQUIRE(cost.deferred_memory);
	const auto buffered_rows = MinValue<idx_t>(chunks * STANDARD_VECTOR_SIZE, capacity);
	CHECK(cost.deferred_memory->conditional_peak_bytes == double((rows + buffered_rows) * 8));
	CHECK(model.GetLowerBound(cte, resources).total == 0);
	cte.cte_policy = CTEExecutionPolicy::MATERIALIZE;
	REQUIRE_THROWS_WITH(model.Estimate(cte, resources, {CostEstimate(), CostEstimate()}),
	                    Catch::Contains("Consumer delivery requires an adaptive CTE cost"));
}

TEST_CASE("CBO concurrent CTE delivery separates pinned chunks from read-ahead and retained tables",
          "[cbo][cbo_cost_search][cbo_a54_cte_admission][cbo_cte_buffered_cost]") {
	const auto windows = GENERATE(1, 2);
	const bool hybrid = GENERATE(false, true);
	const auto batch = STANDARD_VECTOR_SIZE / 2;
	const auto ahead = windows * PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS;
	const auto rows = (ahead + 3) * batch + 1;
	CostInput cte;
	cte.operation = CostOperation::CTE;
	cte.inputs = {CostRows(rows, 8), CostRows(1, 8)};
	cte.inputs[0].batch_rows = batch;
	cte.output = CostRows(1, 8);
	cte.cte_read_ahead_chunks = ahead;
	NativeCostModel model;
	CostResources resources;
	REQUIRE_THROWS_WITH(model.Estimate(cte, resources, {CostEstimate(), CostEstimate()}),
	                    Catch::Contains("CTE read-ahead requires a buffered consumer"));
	cte.cte_delivery.buffered = 1;
	cte.cte_delivery.materialized = idx_t(hybrid);
	for (auto prefix : vector<idx_t> {1, batch, batch + 1, rows, rows + 1}) {
		CAPTURE(windows, hybrid, prefix);
		cte.consumed_rows = double(prefix);
		const auto cost = model.Estimate(cte, resources, {CostEstimate(), CostEstimate()});
		REQUIRE(cost.feasible);
		const auto copies = MinValue(rows, (ahead + (prefix + batch - 1) / batch) * batch);
		const auto transfers = copies + (hybrid ? rows : 0);
		CHECK(cost.write_bytes == double(transfers * 8));
		CHECK(cost.read_bytes == cost.write_bytes);
		CHECK(cost.cpu_work == double(transfers));
		REQUIRE(cost.deferred_memory);
		CHECK(cost.deferred_memory->conditional_peak_bytes == double((rows + (ahead + 1) * STANDARD_VECTOR_SIZE) * 8));
		CHECK(cost.deferred_memory->retained_bytes == double(rows * 8));
		CHECK(cost.GetRequiredPeakMemory() == 0);
		CHECK(model.GetLowerBound(cte, resources).total == 0);
	}
}

TEST_CASE("CBO serial CTE refills increase transfers without growing the pool reservation",
          "[cbo][cbo_cost_search][cbo_cte_buffered_cost]") {
	const bool hybrid = GENERATE(false, true);
	const idx_t window = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * STANDARD_VECTOR_SIZE;
	const idx_t rows = 3 * window + 1;
	CostInput cte;
	cte.operation = CostOperation::CTE;
	cte.inputs = {CostRows(rows, 8), CostRows(1, 8)};
	cte.output = CostRows(1, 8);
	cte.cte_delivery.buffered = 1;
	cte.cte_delivery.materialized = idx_t(hybrid);
	NativeCostModel model;
	CostResources resources;
	for (auto prefix : vector<idx_t> {window, window + 1, 2 * window + 1, rows, rows + 1}) {
		CAPTURE(prefix, hybrid);
		cte.consumed_rows = double(prefix);
		auto cost = model.Estimate(cte, resources, {CostEstimate(), CostEstimate()});
		REQUIRE(cost.feasible);
		const auto copied = MinValue(rows, ((prefix + window - 1) / window) * window);
		const auto transfers = copied + (hybrid ? rows : 0);
		CHECK(cost.cpu_work == double(transfers));
		CHECK(cost.write_bytes == double(transfers * 8));
		CHECK(cost.read_bytes == cost.write_bytes);
		REQUIRE(cost.deferred_memory);
		CHECK(cost.deferred_memory->conditional_peak_bytes == double((rows + window) * 8));
		CHECK(cost.GetRequiredPeakMemory() == 0);
		CHECK(model.GetLowerBound(cte, resources).total == 0);
	}
}

TEST_CASE("CBO sliced pipeline prefixes count partial chunks at each boundary",
          "[cbo][cbo_cost_search][cbo_cte_sliced_batch]") {
	CostPipelineLayout layout;
	const idx_t batch = STANDARD_VECTOR_SIZE / 4;
	const idx_t window = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * batch;
	layout.Append(7, batch);
	layout.Append(window, batch, 1);
	layout.Append(5, batch, batch - 1);
	CHECK(layout.Chunks() == PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS + 4);
	CHECK(layout.Prefix(0, 1).chunks == 0);
	CHECK(layout.Prefix(7, 1).chunks == 1);
	CHECK(layout.Prefix(8, 1).rows == 7 + batch - 1);
	CHECK(layout.Prefix(7 + window - 1, PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS).rows == 7 + window - 1);
	auto end = layout.Prefix(7 + window, PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS);
	CHECK(end.rows == 7 + window);
	CHECK(end.chunks == PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS + 2);
	CHECK(layout.Prefix(8 + window, 1).rows == 8 + window);
	CHECK(layout.Prefix(12 + window, 1).chunks == layout.Chunks());
	CHECK(layout.Prefix(13 + window, 1).rows == layout.Rows());
	REQUIRE_THROWS_WITH(layout.Append(5, batch, batch), Catch::Contains("batch size or offset"));
	REQUIRE_THROWS_WITH(layout.Append(5, batch, -1), Catch::Contains("non-negative finite"));
}

TEST_CASE("CBO counts fills across unequal batch widths until the next pipeline", "[cbo][cbo_cte_uneven_batches]") {
	CostPipelineLayout layout;
	layout.Append(9, 5, 1);
	layout.Append(14, 4, 0, true);
	layout.Append(6, 3, 0, true);
	layout.Append(8, 5);
	layout.Append(12, 6, 0, true);
	const vector<idx_t> ends {4, 9, 13, 17, 21, 23, 26, 29, 34, 37, 43, 49};
	REQUIRE(layout.Chunks() == ends.size());
	for (idx_t fill : {1, 2, 3, 5, 8, 32}) {
		for (idx_t prefix = 1; prefix <= ends.back(); prefix++) {
			CAPTURE(fill, prefix);
			const idx_t first = prefix <= 29 ? 0 : 8;
			const idx_t last = prefix <= 29 ? 8 : ends.size();
			idx_t count = first;
			do {
				count = MinValue(count + fill, last);
			} while (ends[count - 1] < prefix);
			auto result = layout.Prefix(prefix, fill);
			CHECK(result.rows == ends[count - 1]);
			CHECK(result.chunks == count);
		}
	}
}

TEST_CASE("CBO prices a sliced repeating pipeline without expanding its batches", "[cbo][cbo_cte_mixed_cache]") {
	const idx_t full = 2 * STANDARD_VECTOR_SIZE;
	const idx_t tail = 17;
	const idx_t period = full + tail;
	for (idx_t skip : vector<idx_t> {0, 1, STANDARD_VECTOR_SIZE, full - 1, full, full + 7, period - 1}) {
		CostPipelineLayout compact;
		CostPipelineLayout expanded;
		compact.Append(9, 3);
		expanded.Append(9, 3);
		const auto rows = 4 * period - skip - 3;
		compact.Append(rows, 7, skip, true, false, {double(full), double(tail)});
		auto remaining = rows;
		auto offset = skip;
		for (idx_t repeat = 0; repeat < 4; repeat++) {
			for (idx_t size : vector<idx_t> {STANDARD_VECTOR_SIZE, STANDARD_VECTOR_SIZE, 7, 7, 3}) {
				auto removed = MinValue(offset, size);
				offset -= removed;
				auto take = MinValue(remaining, size - removed);
				expanded.Append(take, size, 0, true);
				remaining -= take;
			}
		}
		compact.Append(21, 5, 0, true);
		expanded.Append(21, 5, 0, true);
		compact.Append(6, 3);
		expanded.Append(6, 3);
		CHECK(compact.Chunks() == expanded.Chunks());
		for (auto &entry : expanded.Runs()) {
			for (auto fill : {1, 2, 5, 8, 32}) {
				for (auto prefix : {entry.end_rows, entry.end_rows + 1}) {
					CAPTURE(skip, prefix, fill);
					auto actual = compact.Prefix(prefix, fill);
					auto expected = expanded.Prefix(prefix, fill);
					CHECK(actual.chunks == expected.chunks);
					CHECK(actual.rows == expected.rows);
				}
			}
		}
	}
	CostPipelineLayout large;
	large.Append(1000000000.0 * period, 7, 0, false, false, {double(full), double(tail)});
	CHECK(large.Runs().size() == 1);
	CHECK(large.Chunks() == 5000000000.0);
	CHECK(large.Prefix(large.Rows() - 3, 1).rows == large.Rows() - 3);
	REQUIRE_THROWS(large.Append(1, 7, 0, false, false, {1, 7}));
	REQUIRE_THROWS(large.Append(1, 7, period, false, false, {double(full), double(tail)}));
}

TEST_CASE("CBO matches repeated packed scans against individual chunks",
          "[cbo][cbo_cte_mixed_cache][cbo_cte_packed_cycle]") {
	const idx_t full = STANDARD_VECTOR_SIZE;
	const idx_t width = GENERATE(7, 128, 255);
	const idx_t tail = 2 * width + 3;
	const idx_t scan = full + tail;
	const idx_t period = full + 3 * scan;
	const CostPipelineLayout::Cycle cycle {double(full), double(tail), double(full), 3};
	vector<idx_t> sizes {full};
	for (idx_t i = 0; i < 3; i++) {
		sizes.insert(sizes.end(), {full, width, width, 3});
	}
	for (auto skip : vector<idx_t> {0, 1, full - 1, full, 2 * full, 2 * full + 8, full + scan - 1, full + scan,
	                                2 * full + scan + 15, period - 1}) {
		auto rows = 4 * period - skip - 2;
		CostPipelineLayout compact;
		CostPipelineLayout expanded;
		compact.Append(rows, width, skip, false, false, cycle);
		CostBatchWork eligible {};
		auto offset = skip;
		for (idx_t iteration = 0; iteration < 4; iteration++) {
			for (auto size : sizes) {
				auto removed = MinValue(offset, size);
				offset -= removed;
				auto take = MinValue(rows, size - removed);
				expanded.Append(take, size, 0, true);
				if (take >= ClusteredAggr::SAMPLE_SIZE) {
					eligible.rows += take;
					eligible.chunks++;
				}
				rows -= take;
			}
		}
		REQUIRE(rows == 0);
		CAPTURE(skip, width);
		const auto work = cbo::ClusteredBatchWork(compact.Runs().front(), compact.Rows());
		CHECK(work.rows == eligible.rows);
		CHECK(work.chunks == eligible.chunks);
		REQUIRE(compact.Chunks() == expanded.Chunks());
		for (auto &entry : expanded.Runs()) {
			for (auto fill : {1, 3, 4, 13, 32}) {
				for (auto prefix : {entry.end_rows, entry.end_rows + 1}) {
					CAPTURE(skip, prefix, fill);
					auto actual = compact.Prefix(prefix, fill);
					auto expected = expanded.Prefix(prefix, fill);
					CHECK(actual.rows == expected.rows);
					CHECK(actual.chunks == expected.chunks);
				}
			}
		}
	}
	CostPipelineLayout large;
	large.Append(1000000000.0 * period, width, 0, false, false, cycle);
	CHECK(large.Runs().size() == 1);
	CHECK(large.Chunks() == 13000000000.0);
	const auto work = cbo::ClusteredBatchWork(large.Runs().front(), large.Rows());
	CHECK(work.chunks == (width < ClusteredAggr::SAMPLE_SIZE ? 4e9 : 10e9));
	CHECK(large.Prefix(large.Rows() - 3, 1).rows == large.Rows() - 3);
	REQUIRE_THROWS(large.Append(1, 7, 0, false, false, {double(full), 17, 1, 3}));
	REQUIRE_THROWS(large.Append(1, 7, 0, false, false, {double(full), 17, 0, 0.5}));
	REQUIRE_THROWS(large.Append(1, 7, 0, false, false, {0, 0, double(full), 1}));
}

TEST_CASE("CBO distinguishes early stopping batches even when their widths match", "[cbo][cbo_cte_mixed_cache]") {
	auto make_input = [](bool limited) {
		auto layout = make_shared_ptr<CostPipelineLayout>();
		layout->Append(63, 63, 0, false, limited);
		layout->Append(7, 7, 0, true);
		layout->Append(8, 8);
		auto relation = CostRows(78, 8);
		relation.pipelines = std::move(layout);
		return relation;
	};
	const auto input = make_input(true);
	CHECK(input.SameBatching(make_input(true)));
	CHECK_FALSE(input.SameBatching(make_input(false)));
	CHECK(input.pipelines->Runs()[1].may_stop_early);
	CHECK_FALSE(input.pipelines->Runs()[2].may_stop_early);
}

static void SetCostPipelines(CostRelation &relation, double first) {
	auto layout = make_shared_ptr<CostPipelineLayout>();
	layout->Append(first, relation.batch_rows);
	layout->Append(MaxValue(0.0, relation.local_rows - first), relation.batch_rows);
	relation.pipelines = std::move(layout);
}

TEST_CASE("CBO serial CTE prefixes can end in the first producer pipeline",
          "[cbo][cbo_cost_search][cbo_cte_batch_sources]") {
	CostInput cte;
	cte.operation = CostOperation::CTE;
	cte.inputs = {CostRows(1024, 8), CostRows(1, 8)};
	cte.output = CostRows(1, 8);
	cte.cte_delivery.buffered = 1;
	cte.inputs[0].batch_rows = 512;
	NativeCostModel model;
	auto price = [&]() {
		return model.Estimate(cte, {}, {CostEstimate(), CostEstimate()});
	};
	cte.consumed_rows = 1;
	auto full = price();
	REQUIRE(full.feasible);
	CHECK(full.write_bytes == 8192);
	SetCostPipelines(cte.inputs[0], 512);
	auto prefix = price();
	REQUIRE(prefix.feasible);
	CHECK(prefix.write_bytes == 4096);
	CHECK(prefix.peak_memory_bytes == full.peak_memory_bytes);
	cte.consumed_rows = 513;
	CHECK(price().write_bytes == full.write_bytes);
	cte.consumed_rows = 1;
	cte.cte_delivery.buffered = 2;
	CHECK(price().write_bytes == full.write_bytes);
	SetCostPipelines(cte.inputs[0], 1025);
	REQUIRE_THROWS_WITH(price(), Catch::Contains("pipeline row count"));
}

TEST_CASE("CBO CTEs keep partial chunks on both sides of a pipeline boundary",
          "[cbo][cbo_cost_search][cbo_cte_union_refill]") {
	const idx_t batch = STANDARD_VECTOR_SIZE / 4;
	const idx_t window = batch * PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS;
	CostInput cte;
	cte.operation = CostOperation::CTE;
	cte.inputs = {CostRows(window, 8), CostRows(1, 8)};
	cte.inputs[0].batch_rows = batch;
	SetCostPipelines(cte.inputs[0], batch + 1);
	cte.output = CostRows(1, 8);
	NativeCostModel model;
	auto price = [&]() {
		return model.Estimate(cte, {}, {CostEstimate(), CostEstimate()});
	};
	cte.cte_delivery.direct = 1;
	CHECK(price().cpu_work == double(PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS + 1));
	cte.cte_delivery.buffered = 1;
	cte.consumed_rows = 1;
	CHECK(price().write_bytes == double(2 * window * 8));
	SetCostPipelines(cte.inputs[0], batch);
	CHECK(price().write_bytes == double(window * 8));
	cte.cte_delivery.direct = 0;
	cte.inputs[0] = CostRows(3 * window, 8);
	cte.inputs[0].batch_rows = batch;
	SetCostPipelines(cte.inputs[0], batch);
	cte.consumed_rows = batch + window;
	auto first_fill = price();
	CHECK(first_fill.write_bytes == double((batch + window) * 8));
	cte.consumed_rows++;
	auto second_fill = price();
	CHECK(second_fill.write_bytes == double((batch + 2 * window) * 8));
	CHECK(first_fill.peak_memory_bytes == second_fill.peak_memory_bytes);
	CHECK(model.GetLowerBound(cte, {}).total == 0);
}

TEST_CASE("CBO prices producer batches separately from exchange capacity and storage vectors",
          "[cbo][cbo_cost_search][cbo_cte_small_batches]") {
	const idx_t batch = STANDARD_VECTOR_SIZE / 4;
	const idx_t batches = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS + 1;
	const idx_t rows = batch * batches;
	CostInput cte;
	cte.operation = CostOperation::CTE;
	cte.inputs = {CostRows(rows, 8), CostRows(1, 8)};
	cte.inputs[0].batch_rows = batch;
	cte.output = CostRows(1, 8);
	cte.column_data_block =
	    CostColumnDataBlock {STANDARD_VECTOR_SIZE * 8, STANDARD_VECTOR_SIZE * 8, {STANDARD_VECTOR_SIZE * 8}};
	NativeCostModel model;
	CostResources resources;
	auto price = [&]() {
		return model.Estimate(cte, resources, {CostEstimate(), CostEstimate()});
	};
	cte.cte_delivery.direct = 2;
	auto direct = price();
	REQUIRE(direct.feasible);
	REQUIRE(direct.deferred_memory);
	CHECK(direct.cpu_work == double(2 * batches));
	CHECK(direct.write_bytes == 0);
	cte.cte_delivery.direct = 1;
	cte.cte_delivery.buffered = 1;
	auto mixed = price();
	REQUIRE(mixed.feasible);
	REQUIRE(mixed.deferred_memory);
	CHECK(mixed.write_bytes == double(2 * rows * 8));
	const auto storage_vectors = (rows + STANDARD_VECTOR_SIZE - 1) / STANDARD_VECTOR_SIZE;
	CHECK(mixed.cpu_work == double(batches + 2 * rows + storage_vectors));
	CHECK(mixed.deferred_memory->conditional_peak_bytes ==
	      double((storage_vectors + PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS) * STANDARD_VECTOR_SIZE * 8));
	CHECK(model.GetLowerBound(cte, resources).total == 0);
	for (auto invalid : {idx_t(0), idx_t(STANDARD_VECTOR_SIZE + 1)}) {
		cte.inputs[0].batch_rows = invalid;
		REQUIRE_THROWS_WITH(price(), Catch::Contains("Invalid CBO relation batch size"));
	}
}

TEST_CASE("CBO CTE rounds retained storage in payload blocks while costing logical transfers",
          "[cbo][cbo_cost_search][cbo_a54_cte_admission]") {
	const auto policy = GENERATE(CTEExecutionPolicy::ADAPTIVE, CTEExecutionPolicy::MATERIALIZE);
	const bool adaptive = policy == CTEExecutionPolicy::ADAPTIVE;
	CAPTURE(adaptive);
	NativeCostModel model;
	CostInput cte;
	cte.operation = CostOperation::CTE;
	cte.cte_policy = policy;
	cte.column_data_block = CostColumnDataBlock {248, 256, {}};
	cte.cte_materialization_rows = 63;
	cte.inputs = {CostRows(63, 4), CostRows(1, 4)};
	cte.output = CostRows(1, 4);
	CostResources resources;
	const auto cost = model.Estimate(cte, resources, {CostEstimate(), CostEstimate()});
	REQUIRE(cost.feasible);
	CHECK(cost.read_bytes == 252);
	CHECK(cost.write_bytes == 252);
	CHECK(cost.peak_memory_bytes == 512);
	CHECK(cost.GetRequiredPeakMemory() == (adaptive ? 0 : 512));
	const auto lower = model.GetLowerBound(cte, resources);
	CHECK(lower.peak_memory_bytes == (adaptive ? 0 : 512));
	CHECK(lower.total <= cost.total);
}

TEST_CASE("CBO CTE startup charges copied values and append segments separately",
          "[cbo][cbo_cost_search][cbo_cte_vector_work]") {
	NativeCostModel model;
	CostInput cte;
	cte.operation = CostOperation::CTE;
	cte.cte_policy = GENERATE(CTEExecutionPolicy::ADAPTIVE, CTEExecutionPolicy::MATERIALIZE);
	cte.output = CostRows(1, 8);
	for (idx_t rows : vector<idx_t> {0, 1, STANDARD_VECTOR_SIZE, STANDARD_VECTOR_SIZE + 1}) {
		CAPTURE(rows);
		cte.inputs = {CostRows(rows, 16), CostRows(1, 8)};
		cte.cte_materialization_rows = rows;
		cte.column_data_block = CostColumnDataBlock {262136, 262144, {32768}};
		const auto single = model.Estimate(cte, {}, {CostEstimate(), CostEstimate()});
		cte.column_data_block = CostColumnDataBlock {262136, 262144, {16384, 16384}, {}, 2};
		const auto pair = model.Estimate(cte, {}, {CostEstimate(), CostEstimate()});
		REQUIRE(single.feasible);
		REQUIRE(pair.feasible);
		const auto chunks = (rows + STANDARD_VECTOR_SIZE - 1) / STANDARD_VECTOR_SIZE;
		CHECK(pair.cpu_work == single.cpu_work + chunks + rows);
		CHECK(pair.read_bytes == single.read_bytes);
		CHECK(pair.write_bytes == single.write_bytes);
		CHECK(pair.peak_memory_bytes == single.peak_memory_bytes);
		CHECK(model.GetLowerBound(cte, {}).total <= single.total);
		if (chunks) {
			CHECK(pair.startup > single.startup);
		}
	}
}

TEST_CASE("CBO flat CTE allocation follows next-fit vector packing across blocks",
          "[cbo][cbo_cost_search][cbo_cte_vector_packing]") {
	NativeCostModel model;
	CostInput cte;
	cte.operation = CostOperation::CTE;
	cte.inputs = {CostRows(1, 16), CostRows(1, 8)};
	cte.output = CostRows(1, 8);
	cte.cte_policy = CTEExecutionPolicy::MATERIALIZE;
	const vector<vector<idx_t>> layouts {{3, 3}, {3, 5}, {5, 3, 2}, {9, 7, 8, 5}, {4, 6, 9, 2, 1}};
	for (const auto &sizes : layouts) {
		for (idx_t capacity = 9; capacity <= 23; capacity++) {
			cte.column_data_block = CostColumnDataBlock {capacity, 32, sizes};
			idx_t blocks = 0;
			idx_t available = 0;
			for (idx_t chunk = 0; chunk < 48; chunk++) {
				for (auto bytes : sizes) {
					if (available < bytes) {
						blocks++;
						available = capacity;
					}
					available -= bytes;
				}
				cte.cte_materialization_rows = chunk * STANDARD_VECTOR_SIZE + 1;
				CAPTURE(sizes, capacity, chunk);
				REQUIRE(model.GetLowerBound(cte, {}).GetRequiredPeakMemory() == blocks * 32);
			}
		}
	}
	// The trailing four bytes can share a block with the next chunk's first six bytes.
	cte.column_data_block = CostColumnDataBlock {10, 32, {6, 5, 4}, {{0, 64}, {1, 96}}};
	for (idx_t rows : {idx_t(1), idx_t(STANDARD_VECTOR_SIZE), idx_t(2 * STANDARD_VECTOR_SIZE + 1)}) {
		cte.cte_materialization_rows = rows;
		const auto chunks = (rows + STANDARD_VECTOR_SIZE - 1) / STANDARD_VECTOR_SIZE;
		CHECK(model.GetLowerBound(cte, {}).GetRequiredPeakMemory() == (2 * chunks + 1) * 32 + rows * 160);
	}
	for (idx_t invalid : {idx_t(0), idx_t(3)}) {
		cte.column_data_block->dedicated_heaps.back().descriptor_index = invalid;
		REQUIRE_THROWS_WITH(model.GetLowerBound(cte, {}), Catch::Contains("Invalid CBO column data dedicated heap"));
	}
	cte.cte_materialization_rows = 16;
	cte.column_data_block = CostColumnDataBlock {10, 32, {6}, {{0, 64, 0.25, 2}}};
	CHECK(model.GetLowerBound(cte, {}).GetRequiredPeakMemory() == 5 * 32 + 4 * 64);
	auto &mixed = cte.column_data_block->dedicated_heaps.front();
	mixed.ordinary_length = 6;
	CHECK(model.GetLowerBound(cte, {}).GetRequiredPeakMemory() == 13 * 32 + 4 * 64);
	mixed.ordinary_length = 11;
	REQUIRE_THROWS_WITH(model.GetLowerBound(cte, {}), Catch::Contains("Invalid CBO column data dedicated heap"));
	mixed.ordinary_length = 0;
	for (auto fraction : {0.0, 1.1}) {
		mixed.oversized_fraction = fraction;
		REQUIRE_THROWS_WITH(model.GetLowerBound(cte, {}), Catch::Contains("Invalid CBO column data dedicated heap"));
	}
	cte.column_data_block = CostColumnDataBlock {10, 32, {6, 5}};
	cte.cte_materialization_rows = (idx_t(1) << 32) * STANDARD_VECTOR_SIZE;
	CHECK(model.GetLowerBound(cte, {}).GetRequiredPeakMemory() == double(idx_t(1) << 38));
	for (auto invalid : {idx_t(0), idx_t(11)}) {
		cte.column_data_block = CostColumnDataBlock {10, 32, {invalid}};
		REQUIRE_THROWS_WITH(model.GetLowerBound(cte, {}), Catch::Contains("Invalid CBO column data vector allocation"));
	}
}

TEST_CASE("CBO adaptive CTE materialization estimates do not become parent resident floors",
          "[cbo][cbo_cost_search][cbo_a54_cte_admission]") {
	NativeCostModel model;
	CostInput cte;
	cte.operation = CostOperation::CTE;
	cte.inputs = {CostRows(8, 16), CostRows(1, 8)};
	cte.output = CostRows(1, 8);
	cte.memory_check_deferred = true;
	cte.column_data_block = CostColumnDataBlock {248, 256, {}};
	CostResources resources;
	resources.memory_limit_bytes = 64;
	auto result = model.Estimate(cte, resources, {CostEstimate(), CostEstimate()});
	REQUIRE(result.feasible);
	CHECK(result.peak_memory_bytes == 256);
	REQUIRE(result.deferred_memory);
	CHECK(result.deferred_memory->required_peak_bytes == 0);
	CHECK(result.deferred_memory->conditional_peak_bytes == 256);
	CHECK(result.memory_check_deferred);
	CHECK(result.memory_is_estimate);
	CHECK(result.reclaimable_memory_bytes == 0);
	CHECK(result.spill_bytes == 0);
	CostInput parent;
	parent.operation = CostOperation::PROJECTION;
	parent.inputs = {cte.output};
	parent.output = cte.output;
	parent.fixed_memory_bytes = 16;
	auto combined = model.Estimate(parent, resources, {result});
	REQUIRE(combined.feasible);
	CHECK(combined.peak_memory_bytes == 272);
	CHECK(result.deferred_admission);
	CHECK(combined.deferred_admission);
	auto exact = resources;
	exact.memory_limit_bytes = 256;
	auto admitted = model.Estimate(cte, exact, {CostEstimate(), CostEstimate()});
	CHECK_FALSE(admitted.deferred_admission);
	CHECK(model.Estimate(parent, exact, {admitted}).deferred_admission);
	exact.memory_limit_bytes = 272;
	CHECK_FALSE(model.Estimate(parent, exact, {admitted}).deferred_admission);
	REQUIRE(combined.deferred_memory);
	CHECK(combined.deferred_memory->required_peak_bytes == 16);
	CHECK(combined.deferred_memory->conditional_peak_bytes == 256);
	CHECK(combined.memory_check_deferred);
	CHECK(combined.reclaimable_memory_bytes == 0);
	CHECK(combined.spill_bytes == 0);
	parent.fixed_memory_bytes = 65;
	CHECK(model.Estimate(parent, resources, {result}).rejection == CostRejection::MEMORY);
	resources.require_known_memory = true;
	CHECK(model.Estimate(cte, resources, {CostEstimate(), CostEstimate()}).rejection == CostRejection::UNKNOWN_MEMORY);
}

TEST_CASE("CBO blocking sinks separate projection peaks while retaining adaptive storage",
          "[cbo][cbo_cost_search][cbo_projection_lifetime]") {
	NativeCostModel model;
	CostResources resources;
	CostInput cte;
	cte.operation = CostOperation::CTE;
	cte.inputs = {CostRows(8, 16), CostRows(1, 8)};
	cte.output = CostRows(1, 8);
	cte.memory_check_deferred = true;
	cte.column_data_block = CostColumnDataBlock {248, 256, {}};
	const auto storage = model.Estimate(cte, resources, {CostEstimate(), CostEstimate()});
	REQUIRE(storage.deferred_memory);
	auto project = [&](const CostEstimate &child, double bytes) {
		CostInput input;
		input.operation = CostOperation::PROJECTION;
		input.inputs = {cte.output};
		input.output = cte.output;
		input.projection_memory_bytes = bytes;
		return model.Estimate(input, resources, {child});
	};
	const auto first = project(storage, 128);
	for (auto operation :
	     {CostOperation::UNGROUPED_AGGREGATE, CostOperation::HASH_AGGREGATE, CostOperation::PARTITIONED_AGGREGATE,
	      CostOperation::PERFECT_HASH_AGGREGATE, CostOperation::SORT, CostOperation::TOP_N}) {
		CAPTURE(operation);
		CostInput sink;
		sink.operation = operation;
		sink.inputs = {cte.output};
		sink.output = cte.output;
		if (operation == CostOperation::TOP_N) {
			sink.retained_rows = 1;
		} else if (operation != CostOperation::SORT) {
			sink.groups = 1;
			sink.group_state_bytes = 8;
			if (operation == CostOperation::PERFECT_HASH_AGGREGATE) {
				sink.allocated_groups = 1;
			}
		}
		const auto barrier = model.Estimate(sink, resources, {first});
		REQUIRE(barrier.feasible);
		REQUIRE(barrier.deferred_memory);
		CHECK(barrier.deferred_memory->conditional_peak_bytes == 384);
		CHECK(barrier.deferred_memory->output_pipeline_bytes == 256);
		CHECK(barrier.deferred_memory->retained_bytes == 256);
		auto second = project(barrier, 64);
		REQUIRE(second.deferred_memory);
		CHECK(second.deferred_memory->conditional_peak_bytes == 384);
		CHECK(second.deferred_memory->output_pipeline_bytes == 320);
		auto third = project(second, 96);
		REQUIRE(third.deferred_memory);
		CHECK(third.deferred_memory->conditional_peak_bytes == 416);
		CHECK(third.GetRequiredPeakMemory() == barrier.GetRequiredPeakMemory());
		CHECK(third.spill_bytes == 0);
	}
}

TEST_CASE("CBO conditional memory preserves required bytes when the reported peak saturates",
          "[cbo][cbo_cost_search][cbo_a54_cte_admission]") {
	NativeCostModel model;
	CostResources resources;
	resources.memory_limit_bytes = 64;
	CostInput cte;
	cte.operation = CostOperation::CTE;
	cte.inputs = {CostRows(std::numeric_limits<double>::max() / 8, 16), CostRows(1, 8)};
	cte.output = CostRows(1, 8);
	cte.fixed_memory_bytes = 32;
	auto result = model.Estimate(cte, resources, {CostEstimate(), CostEstimate()});
	REQUIRE(result.feasible);
	REQUIRE(result.deferred_memory);
	CHECK(result.peak_memory_bytes == std::numeric_limits<double>::max());
	CHECK(result.GetRequiredPeakMemory() == 32);
	CHECK(result.deferred_memory->conditional_peak_bytes == std::numeric_limits<double>::max());
	CHECK(result.memory_check_deferred);
	CostInput parent;
	parent.operation = CostOperation::PROJECTION;
	parent.inputs = {cte.output};
	parent.output = cte.output;
	parent.fixed_memory_bytes = 16;
	auto combined = model.Estimate(parent, resources, {result});
	REQUIRE(combined.feasible);
	CHECK(combined.GetRequiredPeakMemory() == 48);
	parent.fixed_memory_bytes = 33;
	CHECK(model.Estimate(parent, resources, {result}).rejection == CostRejection::MEMORY);
}

TEST_CASE("CBO conditional memory does not add spill credit to a reclaimable child",
          "[cbo][cbo_cost_search][cbo_a54_cte_admission]") {
	NativeCostModel model;
	CostResources resources;
	resources.memory_limit_bytes = 64;
	CostInput sort;
	sort.operation = CostOperation::SORT;
	sort.inputs = {CostRows(10, 8)};
	sort.output = sort.inputs[0];
	sort.can_spill = true;
	sort.can_spill_while_scanning = true;
	sort.fixed_memory_bytes = 16;
	auto sorted = model.Estimate(sort, resources, {CostEstimate()});
	REQUIRE(sorted.feasible);
	REQUIRE(sorted.reclaimable_memory_bytes > 0);
	CostInput cte;
	cte.operation = CostOperation::CTE;
	cte.inputs = {sort.output, sort.output};
	cte.output = cte.inputs[1];
	auto conditional = model.Estimate(cte, resources, {sorted, CostEstimate()});
	REQUIRE(conditional.feasible);
	CostInput parent;
	parent.operation = CostOperation::PROJECTION;
	parent.inputs = {cte.output};
	parent.output = cte.output;
	parent.fixed_memory_bytes = 32;
	auto baseline = model.Estimate(parent, resources, {sorted});
	auto combined = model.Estimate(parent, resources, {conditional});
	REQUIRE(baseline.feasible);
	REQUIRE(combined.feasible);
	CHECK(combined.GetRequiredPeakMemory() == baseline.peak_memory_bytes);
	CHECK(combined.reclaimable_memory_bytes == baseline.reclaimable_memory_bytes);
	CHECK(combined.spill_bytes == baseline.spill_bytes);
	REQUIRE(combined.deferred_memory);
	CHECK(combined.deferred_memory->conditional_peak_bytes == 80);
}

TEST_CASE("CBO conditional child memory rejects inconsistent profiles",
          "[cbo][cbo_cost_search][cbo_a54_cte_admission]") {
	CostEstimate child;
	child.peak_memory_bytes = 128;
	child.memory_check_deferred = true;
	child.memory_is_estimate = true;
	child.deferred_memory = CostDeferredMemory {16, 112};
	SECTION("output larger than peak") {
		child.deferred_memory->output_pipeline_bytes = 113;
	}
	SECTION("retained larger than output") {
		child.deferred_memory->retained_bytes = 113;
	}
	SECTION("negative conditional bytes") {
		child.deferred_memory->conditional_peak_bytes = -1;
	}
	SECTION("nonfinite required bytes") {
		child.deferred_memory->required_peak_bytes = std::numeric_limits<double>::infinity();
	}
	SECTION("inconsistent total") {
		child.peak_memory_bytes = 127;
	}
	SECTION("conditional allocation cannot be reclaimed") {
		child.reclaimable_memory_bytes = 17;
	}
	SECTION("missing deferred flag") {
		child.memory_check_deferred = false;
	}
	SECTION("missing estimate flag") {
		child.memory_is_estimate = false;
	}
	CostInput parent;
	parent.operation = CostOperation::PROJECTION;
	parent.inputs = {CostRows(1)};
	parent.output = parent.inputs[0];
	CHECK_THROWS(NativeCostModel().Estimate(parent, {}, {child}));
}

TEST_CASE("CBO grouped MARK memory adds nonspillable counters to hash state", "[cbo][cbo_a54_quantified_model]") {
	NativeCostModel model;
	CostInput input;
	input.operation = CostOperation::HASH_JOIN;
	input.inputs = {CostRows(3, 4), CostRows(4, 4)};
	input.output = CostRows(3, 1);
	input.fixed_memory_bytes = 8;
	input.groups = 2;
	input.group_state_bytes = 16;
	input.aggregate_memory_bytes = 96;
	input.variable_state = true;
	CostResources resources;
	auto estimate = model.Estimate(input, resources, {CostEstimate(), CostEstimate()});
	REQUIRE(estimate.feasible);
	REQUIRE(estimate.peak_memory_bytes == 120);
	REQUIRE(estimate.groups == 2);
	REQUIRE(estimate.group_state_bytes == 16);
	REQUIRE(estimate.memory_is_estimate);
	REQUIRE(estimate.spill_bytes == 0);
	REQUIRE(model.GetLowerBound(input, resources).peak_memory_bytes == 120);
	resources.memory_limit_bytes = 119;
	REQUIRE_FALSE(model.Estimate(input, resources, {CostEstimate(), CostEstimate()}).feasible);
	input.group_state_bytes = 0;
	REQUIRE_THROWS(model.GetLowerBound(input, {}));
	input.group_state_bytes = 16;
	input.can_spill = true;
	REQUIRE_THROWS(model.GetLowerBound(input, {}));
	input.can_spill = false;
	input.can_spill_while_scanning = true;
	REQUIRE_THROWS(model.GetLowerBound(input, {}));
	input.can_spill_while_scanning = false;
	input.operation = CostOperation::NESTED_LOOP_JOIN;
	REQUIRE_THROWS(model.GetLowerBound(input, {}));
}

TEST_CASE("CBO native DISTINCT replay reads retain child cost execution scaling and input validity",
          "[cbo][cbo_cost_search][cbo_distinct_reads]") {
	NativeCostModel model;
	CostResources resources;
	CostInput input;
	input.operation = CostOperation::HASH_AGGREGATE;
	input.inputs = {CostRows(100)};
	input.output = CostRows(3);
	input.groups = 3;
	input.group_state_bytes = 24;
	input.executions = 3;
	CostEstimate child;
	child.read_bytes = 17;
	child.total = 7;
	child.startup = 2;
	auto baseline = model.Estimate(input, resources, {child});
	input.distinct_inputs = {{20, 20, 16, false, false}, {10, 10, 4, false, false}};
	auto replay = model.Estimate(input, resources, {child});
	CHECK(replay.read_bytes - baseline.read_bytes == Approx(1080));
	CHECK(replay.total - baseline.total == Approx(1080.0 / 4096));
	CHECK(replay.startup - baseline.startup == Approx(1080.0 / 4096));
	CHECK(replay.cpu_work == baseline.cpu_work);
	CHECK(replay.child_cost == baseline.child_cost);
	CHECK(replay.peak_memory_bytes == baseline.peak_memory_bytes);
	CHECK(replay.write_bytes == baseline.write_bytes);
	CHECK(model.GetLowerBound(input, resources).read_bytes == Approx(replay.read_bytes - child.read_bytes));
	input.distinct_inputs[0].has_unknown_rows = true;
	CHECK(model.Estimate(input, resources, {child}).statistics_unknown);
	for (auto invalid : {std::numeric_limits<double>::quiet_NaN(), -1.0, std::numeric_limits<double>::infinity()}) {
		auto wrong = input;
		wrong.distinct_inputs[0].width_bytes = invalid;
		CHECK_THROWS_MATCHES(model.Estimate(wrong, resources, {child}), std::exception,
		                     ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("non-negative finite")));
	}
	{
		auto wrong = input;
		wrong.distinct_inputs[0].global_rows = 19;
		CHECK_THROWS_MATCHES(model.Estimate(wrong, resources, {child}), std::exception,
		                     ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("explicit host scope")));
		wrong.distinct_inputs[0] = CostRows(101);
		CHECK_THROWS_MATCHES(model.Estimate(wrong, resources, {child}), std::exception,
		                     ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("exceeds its input")));
	}
	{
		auto many = input;
		many.distinct_inputs.assign(100001, CostRelation {0, 0, 8, false, false});
		CHECK(model.GetLowerBound(many, resources).feasible);
	}
	input.operation = CostOperation::FILTER;
	CHECK_THROWS_MATCHES(model.Estimate(input, resources, {child}), std::exception,
	                     ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("hash aggregate inputs")));
}

TEST_CASE("CBO local quotes drain selected slots before startup and release transient buffers",
          "[cbo][cbo_local_cost]") {
	class Quote final : public cbo::LocalCostModel {
	public:
		cbo::LocalCost Estimate(const cbo::LocalCostInput &input) const override {
			return {input.inputs.at(0).local_rows, 4096, 0, input.inputs.at(1).local_rows, 0, 30};
		}
	};
	NativeCostModel model;
	Quote quote;
	CostResources resources;
	resources.max_threads = 2;
	CostInput input;
	input.operation = CostOperation::PROVIDER;
	input.inputs = {CostRows(10), CostRows(2)};
	input.output = CostRows(1);
	input.executions = 3;
	input.threads = input.topology.workers_per_host = 2;
	input.parallel = true;
	CostEstimate probe, build;
	probe.total = 9;
	probe.startup = 1;
	probe.peak_memory_bytes = 7;
	build.total = 20;
	build.startup = 4;
	build.peak_memory_bytes = 5;
	input.consumption = {InputConsumption::STREAM};
	REQUIRE_THROWS(model.Estimate(input, resources, {probe, build}, quote));
	input.consumption.push_back(InputConsumption::DRAIN);
	REQUIRE_THROWS(model.Estimate(input, resources, {probe}, quote));
	REQUIRE(model.GetLowerBound(input, resources, {probe, build}, quote).total == 29);
	auto cost = model.Estimate(input, resources, {probe, build}, quote);
	REQUIRE(cost.feasible);
	REQUIRE(cost.child_cost == 29);
	REQUIRE(cost.total == 47);
	REQUIRE(cost.startup == 24);
	REQUIRE(cost.peak_memory_bytes == 42);
	resources.memory_limit_bytes = 41;
	REQUIRE(model.Estimate(input, resources, {probe, build}, quote).rejection == CostRejection::MEMORY);
	resources.memory_limit_bytes = 100;
	build.deferred_memory = CostDeferredMemory {1, 4, 3, 1};
	build.memory_is_estimate = build.memory_check_deferred = true;
	cost = model.Estimate(input, resources, {probe, build}, quote);
	REQUIRE(cost.deferred_memory);
	REQUIRE(cost.deferred_memory->conditional_peak_bytes == 4);
	REQUIRE(cost.deferred_memory->output_pipeline_bytes == 1);
	std::swap(input.consumption[0], input.consumption[1]);
	cost = model.Estimate(input, resources, {probe, build}, quote);
	REQUIRE(cost.total == 47);
	REQUIRE(cost.startup == 16);
	REQUIRE(cost.deferred_memory->output_pipeline_bytes == 3);
}
