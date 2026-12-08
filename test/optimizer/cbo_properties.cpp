#include "catch.hpp"
#include "duckdb/optimizer/cbo/properties.hpp"

using namespace duckdb;

namespace {
DerivedProperties PropertyInput() {
	DerivedProperties result;
	result.columns = {{0, LogicalType::INTEGER}, {1, LogicalType::VARCHAR}};
	return result;
}

OrderKey PropertyOrder(idx_t slot = 0) {
	return {slot, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""};
}
} // namespace

TEST_CASE("CBO properties require available typed output slots", "[cbo][cbo_properties]") {
	LocalTopology topology;
	auto derived = PropertyInput();
	RequiredProperties required;
	required.columns = {{1, LogicalType::VARCHAR}};
	REQUIRE(derived.Satisfies(required, topology));
	required.columns[0].type = LogicalType::VARCHAR_COLLATION("nocase");
	REQUIRE_FALSE(derived.Satisfies(required, topology));
	required.columns = {{2, LogicalType::INTEGER}};
	REQUIRE_FALSE(derived.Satisfies(required, topology));
	derived.columns.push_back({0, LogicalType::INTEGER});
	REQUIRE_THROWS_WITH(derived.Validate(topology), Catch::Contains("duplicate output slot"));
}

TEST_CASE("CBO order properties compare prefix direction nulls collation and scope", "[cbo][cbo_properties]") {
	LocalTopology topology;
	auto derived = PropertyInput();
	derived.order.keys = {PropertyOrder(), PropertyOrder(1)};
	derived.order.scope = PropertyScope::GLOBAL;
	RequiredProperties required;
	required.order.keys = {PropertyOrder()};
	REQUIRE(derived.Satisfies(required, topology));
	required.order.keys[0].direction = OrderType::DESCENDING;
	REQUIRE_FALSE(derived.Satisfies(required, topology));
	required.order.keys[0] = PropertyOrder();
	required.order.keys[0].null_order = OrderByNullType::NULLS_FIRST;
	REQUIRE_FALSE(derived.Satisfies(required, topology));
	required.order.keys = {PropertyOrder(1)};
	required.order.keys[0].collation = "nocase";
	REQUIRE_FALSE(derived.Satisfies(required, topology));
	required.order.keys = {PropertyOrder()};
	required.order.scope = PropertyScope::GLOBAL;
	derived.order.scope = PropertyScope::LOCAL;
	REQUIRE_FALSE(derived.Satisfies(required, topology));
	required.order.keys.clear();
	REQUIRE(derived.Satisfies(required, topology));
	derived.order.keys[0].direction = OrderType::ORDER_DEFAULT;
	REQUIRE_THROWS_WITH(derived.Validate(topology), Catch::Contains("resolved order"));
}

TEST_CASE("CBO correlation and rescan properties retain independent capabilities", "[cbo][cbo_properties]") {
	LocalTopology topology;
	auto derived = PropertyInput();
	RequiredProperties required;
	auto binding = ColumnBinding(TableIndex(9), ProjectionIndex(0));
	derived.correlations = {{binding, 1, LogicalType::INTEGER}};
	REQUIRE_FALSE(derived.Satisfies(required, topology));
	required.correlations = derived.correlations;
	REQUIRE(derived.Satisfies(required, topology));
	required.correlations[0].depth = 2;
	REQUIRE_FALSE(derived.Satisfies(required, topology));
	required.correlations = derived.correlations;
	derived.rewindability.rescan = true;
	required.rewindability.replay = true;
	REQUIRE_FALSE(derived.Satisfies(required, topology));
	derived.rewindability.replay = true;
	REQUIRE(derived.Satisfies(required, topology));
	required.rewindability.mark_restore = true;
	REQUIRE_FALSE(derived.Satisfies(required, topology));
}

TEST_CASE("CBO topology distinguishes hosts from workers and distribution identities", "[cbo][cbo_properties]") {
	LocalTopology local {1, 8};
	LocalTopology remote {8, 1};
	REQUIRE(local.GetWorkerCount() == remote.GetWorkerCount());
	REQUIRE_FALSE(local == remote);
	auto derived = PropertyInput();
	derived.distribution.type = DistributionType::HASH;
	derived.distribution.keys = {0};
	derived.distribution.hash_function = "native_hash_v1";
	derived.distribution.placements = {0};
	RequiredProperties required;
	required.distribution = derived.distribution;
	REQUIRE(derived.Satisfies(required, local));
	required.distribution.hash_function = "other_hash";
	REQUIRE_FALSE(derived.Satisfies(required, local));
	required.distribution = derived.distribution;
	required.distribution.nulls_colocated = false;
	REQUIRE_FALSE(derived.Satisfies(required, local));
	required.distribution = derived.distribution;
	required.distribution.scope = PartitionScope::WORKER;
	REQUIRE_FALSE(derived.Satisfies(required, local));
	derived.distribution.placements = {1};
	REQUIRE_THROWS_WITH(derived.Validate(local), Catch::Contains("placement"));
	REQUIRE_THROWS_WITH((LocalTopology {0, 1}).Validate(), Catch::Contains("topology"));
}

TEST_CASE("CBO property enforcement needs registered local capabilities", "[cbo][cbo_properties]") {
	LocalTopology topology {1, 4};
	auto derived = PropertyInput();
	RequiredProperties required;
	required.order.keys = {PropertyOrder()};
	required.order.scope = PropertyScope::GLOBAL;
	EnforcerCapabilities capabilities;
	REQUIRE_FALSE(EnforceProperties(required, derived, topology, capabilities).feasible);
	capabilities.sort = true;
	auto sorted = EnforceProperties(required, derived, topology, capabilities);
	REQUIRE(sorted.feasible);
	REQUIRE(sorted.enforcers == vector<PropertyEnforcer> {PropertyEnforcer::SORT});
	REQUIRE(sorted.properties.Satisfies(required, topology));
	required.rewindability.replay = true;
	REQUIRE_FALSE(EnforceProperties(required, derived, topology, capabilities).feasible);
	capabilities.materialize = true;
	auto materialized = EnforceProperties(required, derived, topology, capabilities);
	REQUIRE(materialized.feasible);
	REQUIRE(materialized.enforcers.size() == 2);
	REQUIRE(materialized.properties.Satisfies(required, topology));
	required.rewindability.mark_restore = true;
	REQUIRE_FALSE(EnforceProperties(required, derived, topology, capabilities).feasible);
}

TEST_CASE("CBO property enforcement never invents a remote exchange", "[cbo][cbo_properties]") {
	LocalTopology topology {2, 4};
	auto derived = PropertyInput();
	RequiredProperties required;
	required.order.keys = {PropertyOrder()};
	required.order.scope = PropertyScope::GLOBAL;
	EnforcerCapabilities capabilities;
	capabilities.sort = true;
	capabilities.materialize = true;
	REQUIRE_FALSE(EnforceProperties(required, derived, topology, capabilities).feasible);
	required.order.scope = PropertyScope::LOCAL;
	REQUIRE(EnforceProperties(required, derived, topology, capabilities).feasible);
	required.distribution.type = DistributionType::SINGLE;
	required.distribution.placements = {0};
	REQUIRE_FALSE(EnforceProperties(required, derived, topology, capabilities).feasible);
	required.distribution = DistributionSpec();
	required.columns = {{3, LogicalType::INTEGER}};
	REQUIRE_FALSE(EnforceProperties(required, derived, topology, capabilities).feasible);
}

TEST_CASE("CBO sort enforcement derives its own replay capabilities", "[cbo][cbo_properties]") {
	LocalTopology topology;
	auto derived = PropertyInput();
	derived.rewindability.mark_restore = true;
	RequiredProperties required;
	required.order.keys = {PropertyOrder()};
	required.rewindability.mark_restore = true;
	EnforcerCapabilities capabilities;
	capabilities.sort = true;
	REQUIRE_FALSE(EnforceProperties(required, derived, topology, capabilities).feasible);
	capabilities.sort_rewindability.mark_restore = true;
	REQUIRE(EnforceProperties(required, derived, topology, capabilities).feasible);
}

TEST_CASE("CBO order enforcement cannot synthesize a missing key", "[cbo][cbo_properties]") {
	LocalTopology topology;
	auto derived = PropertyInput();
	RequiredProperties required;
	required.order.keys = {PropertyOrder(3)};
	EnforcerCapabilities capabilities;
	capabilities.sort = true;
	REQUIRE_FALSE(EnforceProperties(required, derived, topology, capabilities).feasible);
}

TEST_CASE("CBO native single value batches are independent of hash distribution",
          "[cbo][cbo_properties][cbo_partitioned_aggregate]") {
	auto derived = PropertyInput();
	RequiredProperties required;
	required.single_value_partitions = {1};
	REQUIRE_FALSE(derived.Satisfies(required, LocalTopology()));
	derived.distribution.type = DistributionType::HASH;
	derived.distribution.keys = {1};
	derived.distribution.hash_function = "native_hash";
	derived.distribution.placements = {0};
	REQUIRE_FALSE(derived.Satisfies(required, LocalTopology()));
	derived.single_value_partitions = {1};
	REQUIRE(derived.Satisfies(required, LocalTopology()));
	auto different = required;
	different.single_value_partitions = {0};
	REQUIRE_FALSE(required == different);
	REQUIRE_FALSE(derived.Satisfies(different, LocalTopology()));
	EnforcerCapabilities capabilities;
	capabilities.sort = true;
	required.order.keys = {PropertyOrder(0)};
	REQUIRE_FALSE(EnforceProperties(required, derived, LocalTopology(), capabilities).feasible);
	derived.single_value_partitions = {2};
	REQUIRE_THROWS_WITH(derived.Validate(LocalTopology()), Catch::Contains("partition"));
}

TEST_CASE("CBO single physical source proof is independent of distribution and workers", "[cbo][cbo_single_source]") {
	auto derived = PropertyInput();
	derived.distribution.type = DistributionType::SINGLE;
	derived.distribution.placements = {0};
	RequiredProperties required;
	auto unconstrained = required;
	required.single_source = true;
	CHECK_FALSE(required == unconstrained);
	CHECK_FALSE(derived.Satisfies(required, LocalTopology {1, 1}));
	CHECK_FALSE(derived.Satisfies(required, LocalTopology {1, 8}));
	derived.single_source = true;
	REQUIRE(derived.Satisfies(required, LocalTopology {1, 8}));
	derived.single_source = false;
	required.order.keys = {PropertyOrder()};
	EnforcerCapabilities capabilities;
	capabilities.sort = true;
	REQUIRE_FALSE(EnforceProperties(required, derived, LocalTopology(), capabilities).feasible);
	capabilities.sort_single_source = true;
	auto sorted = EnforceProperties(required, derived, LocalTopology(), capabilities);
	REQUIRE(sorted.feasible);
	REQUIRE(sorted.properties.single_source);
	REQUIRE(sorted.enforcers == vector<PropertyEnforcer> {PropertyEnforcer::SORT});
}

TEST_CASE("CBO partition source capabilities retain identity and stop at enforcers",
          "[cbo][cbo_window_partition_source]") {
	auto source = PropertyInput();
	source.partition_source.source = optional_idx(17);
	source.partition_source.columns = {optional_idx(0), optional_idx(1)};
	auto other = source;
	other.partition_source.columns = {optional_idx(1), optional_idx(0)};
	REQUIRE_FALSE(source == other);
	other = source;
	other.partition_source.source = optional_idx(18);
	REQUIRE_FALSE(source == other);
	RequiredProperties required;
	required.order.keys = {PropertyOrder()};
	EnforcerCapabilities capabilities;
	capabilities.sort = true;
	auto sorted = EnforceProperties(required, source, LocalTopology(), capabilities);
	REQUIRE(sorted.feasible);
	REQUIRE_FALSE(sorted.properties.partition_source.source.IsValid());
	required.order.keys.clear();
	required.rewindability.replay = true;
	capabilities.materialize = true;
	auto materialized = EnforceProperties(required, source, LocalTopology(), capabilities);
	REQUIRE(materialized.feasible);
	REQUIRE_FALSE(materialized.properties.partition_source.source.IsValid());
	source.partition_source.source.SetInvalid();
	REQUIRE_THROWS_WITH(source.Validate(LocalTopology()), Catch::Contains("partition source"));
}

TEST_CASE("Native source requirements are independent and enforcers declare new facts",
          "[cbo][cbo_source_properties]") {
	auto derived = PropertyInput();
	derived.single_source = true;
	RequiredProperties batch;
	batch.source_batch_index = true;
	RequiredProperties preserve;
	preserve.preserve_source_order = true;
	REQUIRE_FALSE(batch == RequiredProperties());
	REQUIRE_FALSE(preserve == RequiredProperties());
	REQUIRE_FALSE(batch == preserve);
	REQUIRE_FALSE(derived.Satisfies(batch, LocalTopology()));
	REQUIRE_FALSE(derived.Satisfies(preserve, LocalTopology()));
	derived.single_source = false;
	derived.source_batch_index = true;
	derived.preserve_source_order = true;
	derived.native_source_order = OrderPreservationType::FIXED_ORDER;
	REQUIRE(derived.Satisfies(batch, LocalTopology {1, 8}));
	REQUIRE(derived.Satisfies(preserve, LocalTopology {1, 8}));
	auto other = derived;
	other.native_source_order = OrderPreservationType::INSERTION_ORDER;
	REQUIRE_FALSE(other == derived);
	other = derived;
	other.source_batch_index = false;
	REQUIRE_FALSE(other == derived);
	other = derived;
	other.preserve_source_order = false;
	REQUIRE_FALSE(other == derived);
	RequiredProperties ordered;
	ordered.order.keys = {PropertyOrder()};
	EnforcerCapabilities caps;
	caps.sort = true;
	auto sorted = EnforceProperties(ordered, derived, LocalTopology(), caps);
	REQUIRE(sorted.feasible);
	REQUIRE_FALSE(sorted.properties.source_batch_index);
	REQUIRE_FALSE(sorted.properties.preserve_source_order);
	REQUIRE_FALSE(sorted.properties.native_source_order);
	ordered.source_batch_index = true;
	ordered.preserve_source_order = true;
	REQUIRE_FALSE(EnforceProperties(ordered, derived, LocalTopology(), caps).feasible);
	caps.sort_source_batch_index = true;
	caps.sort_preserve_source_order = true;
	caps.sort_native_source_order = OrderPreservationType::FIXED_ORDER;
	sorted = EnforceProperties(ordered, PropertyInput(), LocalTopology(), caps);
	REQUIRE(sorted.feasible);
	REQUIRE(sorted.properties.source_batch_index);
	REQUIRE(sorted.properties.preserve_source_order);
	REQUIRE(*sorted.properties.native_source_order == OrderPreservationType::FIXED_ORDER);
	RequiredProperties rewind;
	rewind.rewindability.replay = true;
	caps.materialize = true;
	auto materialized = EnforceProperties(rewind, derived, LocalTopology(), caps);
	REQUIRE(materialized.feasible);
	REQUIRE_FALSE(materialized.properties.source_batch_index);
	REQUIRE_FALSE(materialized.properties.preserve_source_order);
	REQUIRE_FALSE(materialized.properties.native_source_order);
}

TEST_CASE("Exact native source order requirements reject unknown and different classifications",
          "[cbo][cbo_source_properties]") {
	RequiredProperties required;
	required.native_source_order = OrderPreservationType::FIXED_ORDER;
	REQUIRE_FALSE(required == RequiredProperties());
	auto derived = PropertyInput();
	REQUIRE_FALSE(derived.Satisfies(required, LocalTopology()));
	derived.native_source_order = OrderPreservationType::INSERTION_ORDER;
	derived.preserve_source_order = true;
	REQUIRE_FALSE(derived.Satisfies(required, LocalTopology()));
	derived.native_source_order = OrderPreservationType::FIXED_ORDER;
	REQUIRE(derived.Satisfies(required, LocalTopology()));
	required.native_source_order = OrderPreservationType::NO_ORDER;
	REQUIRE_FALSE(derived.Satisfies(required, LocalTopology()));
	derived.native_source_order = OrderPreservationType::NO_ORDER;
	REQUIRE(derived.Satisfies(required, LocalTopology()));
}

TEST_CASE("Exact negative source requirements need declarations and enforcers replace them",
          "[cbo][cbo_source_exact]") {
	auto unknown = PropertyInput();
	RequiredProperties batch;
	batch.native_source_batch_index = false;
	RequiredProperties multiple;
	multiple.native_single_source = false;
	REQUIRE_FALSE(unknown.Satisfies(batch, LocalTopology()));
	REQUIRE_FALSE(unknown.Satisfies(multiple, LocalTopology()));
	REQUIRE_FALSE(batch == RequiredProperties());
	REQUIRE_FALSE(multiple == RequiredProperties());
	REQUIRE_FALSE(batch == multiple);
	auto known = unknown;
	known.native_source_batch_index = false;
	known.native_single_source = false;
	REQUIRE_FALSE(known == unknown);
	REQUIRE(known.Satisfies(batch, LocalTopology()));
	REQUIRE(known.Satisfies(multiple, LocalTopology()));
	known.source_batch_index = true;
	known.native_source_batch_index = true;
	known.single_source = true;
	known.native_single_source = true;
	REQUIRE_FALSE(known.Satisfies(batch, LocalTopology()));
	REQUIRE_FALSE(known.Satisfies(multiple, LocalTopology()));
	batch.native_source_batch_index = true;
	multiple.native_single_source = true;
	REQUIRE(known.Satisfies(batch, LocalTopology()));
	REQUIRE(known.Satisfies(multiple, LocalTopology()));
	auto positive = unknown;
	positive.source_batch_index = true;
	positive.single_source = true;
	REQUIRE(positive.Satisfies(batch, LocalTopology()));
	REQUIRE(positive.Satisfies(multiple, LocalTopology()));
	auto invalid = known;
	invalid.native_source_batch_index = false;
	REQUIRE_THROWS(invalid.Validate(LocalTopology()));
	invalid = known;
	invalid.native_single_source = false;
	REQUIRE_THROWS(invalid.Validate(LocalTopology()));
	RequiredProperties ordered;
	ordered.order.keys = {PropertyOrder()};
	EnforcerCapabilities caps;
	caps.sort = true;
	auto sorted = EnforceProperties(ordered, known, LocalTopology(), caps);
	REQUIRE(sorted.feasible);
	REQUIRE_FALSE(sorted.properties.native_source_batch_index);
	REQUIRE_FALSE(sorted.properties.native_single_source);
	ordered.native_source_batch_index = true;
	ordered.native_single_source = true;
	REQUIRE_FALSE(EnforceProperties(ordered, unknown, LocalTopology(), caps).feasible);
	caps.sort_native_source_batch_index = true;
	caps.sort_native_single_source = true;
	sorted = EnforceProperties(ordered, unknown, LocalTopology(), caps);
	REQUIRE(sorted.feasible);
	REQUIRE(sorted.properties.source_batch_index);
	REQUIRE(sorted.properties.single_source);
	RequiredProperties rewind;
	rewind.rewindability.replay = true;
	rewind.native_source_batch_index = false;
	rewind.native_single_source = true;
	caps.materialize = true;
	REQUIRE_FALSE(EnforceProperties(rewind, known, LocalTopology(), caps).feasible);
	caps.materialize_native_source_batch_index = false;
	caps.materialize_native_single_source = true;
	auto materialized = EnforceProperties(rewind, known, LocalTopology(), caps);
	REQUIRE(materialized.feasible);
	REQUIRE_FALSE(*materialized.properties.native_source_batch_index);
	REQUIRE(*materialized.properties.native_single_source);
}

TEST_CASE("Native sample scan input proof is independent and cannot survive enforcers",
          "[cbo][cbo_sample_scan_input]") {
	auto derived = PropertyInput();
	RequiredProperties required;
	required.sample_scan_input = true;
	REQUIRE_FALSE(derived.Satisfies(required, LocalTopology()));
	REQUIRE_FALSE(required == RequiredProperties());
	auto plain = derived;
	derived.sample_scan_input = true;
	REQUIRE_FALSE(derived == plain);
	REQUIRE(derived.Satisfies(required, LocalTopology()));
	EnforcerCapabilities caps;
	caps.sort = true;
	caps.materialize = true;
	RequiredProperties ordered;
	ordered.order.keys = {PropertyOrder()};
	auto sorted = EnforceProperties(ordered, derived, LocalTopology(), caps);
	REQUIRE(sorted.feasible);
	REQUIRE_FALSE(sorted.properties.sample_scan_input);
	ordered.sample_scan_input = true;
	REQUIRE_FALSE(EnforceProperties(ordered, derived, LocalTopology(), caps).feasible);
	RequiredProperties replay;
	replay.rewindability.replay = true;
	auto materialized = EnforceProperties(replay, derived, LocalTopology(), caps);
	REQUIRE(materialized.feasible);
	REQUIRE_FALSE(materialized.properties.sample_scan_input);
}
