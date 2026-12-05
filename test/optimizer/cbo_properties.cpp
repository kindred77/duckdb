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
