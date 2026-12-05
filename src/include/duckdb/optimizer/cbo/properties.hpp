#pragma once

#include "duckdb/common/enums/order_type.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/planner/column_binding.hpp"

namespace duckdb {

struct LocalTopology {
	idx_t hosts = 1;
	idx_t workers_per_host = 1;
	void Validate() const;
	idx_t GetWorkerCount() const;
	bool operator==(const LocalTopology &other) const;
};

enum class PropertyScope : uint8_t { LOCAL, GLOBAL };
enum class PartitionScope : uint8_t { HOST, WORKER };
enum class DistributionType : uint8_t { ANY, SINGLE, HASH, REPLICATED };

struct PropertyColumn {
	idx_t slot;
	LogicalType type;
	bool operator==(const PropertyColumn &other) const;
};

struct OrderKey {
	idx_t slot;
	OrderType direction;
	OrderByNullType null_order;
	string collation;
	bool operator==(const OrderKey &other) const;
};

struct OrderSpec {
	vector<OrderKey> keys;
	PropertyScope scope = PropertyScope::LOCAL;
	bool Satisfies(const OrderSpec &required) const;
	bool operator==(const OrderSpec &other) const;
};

struct DistributionSpec {
	DistributionType type = DistributionType::ANY;
	PartitionScope scope = PartitionScope::HOST;
	vector<idx_t> keys;
	string hash_function;
	vector<idx_t> placements;
	bool nulls_colocated = true;
	void Validate(const LocalTopology &topology) const;
	bool Satisfies(const DistributionSpec &required) const;
	bool operator==(const DistributionSpec &other) const;
};

struct RewindabilitySpec {
	bool rescan = false;
	bool replay = false;
	bool mark_restore = false;
	bool Satisfies(const RewindabilitySpec &required) const;
	bool operator==(const RewindabilitySpec &other) const;
};

struct CorrelatedColumn {
	ColumnBinding binding;
	idx_t depth;
	LogicalType type;
	bool operator==(const CorrelatedColumn &other) const;
};

//! Columns use stable group slots; the selected recipe separately records physical layout.
struct PlanProperties {
	vector<PropertyColumn> columns;
	OrderSpec order;
	DistributionSpec distribution;
	RewindabilitySpec rewindability;
	//! Native source batches with one value per requested column, independent of hash distribution.
	vector<idx_t> single_value_partitions;
	//! Required: available outer bindings. Derived: outer bindings actually used.
	vector<CorrelatedColumn> correlations;
	void Validate(const LocalTopology &topology) const;
	bool operator==(const PlanProperties &other) const;
};

struct RequiredProperties : PlanProperties {};

struct DerivedProperties : PlanProperties {
	void Validate(const LocalTopology &topology) const;
	bool Satisfies(const RequiredProperties &required, const LocalTopology &topology) const;
};

enum class PropertyEnforcer : uint8_t { SORT, MATERIALIZE };

//! Capabilities are supplied by registered implementations, never inferred from topology.
struct EnforcerCapabilities {
	bool sort = false;
	RewindabilitySpec sort_rewindability;
	bool materialize = false;
};

struct PropertyEnforcement {
	bool feasible = false;
	vector<PropertyEnforcer> enforcers;
	DerivedProperties properties;
};

PropertyEnforcement EnforceProperties(const RequiredProperties &required, const DerivedProperties &derived,
                                      const LocalTopology &topology, const EnforcerCapabilities &capabilities);

} // namespace duckdb
