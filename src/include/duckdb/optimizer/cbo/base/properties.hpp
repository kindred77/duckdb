#pragma once

#include "duckdb/common/enums/order_type.hpp"
#include "duckdb/common/enums/order_preservation_type.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/planner/column_binding.hpp"

namespace duckdb {

struct LocalTopology {
	idx_t hosts = 1;
	idx_t workers_per_host = 1;
	void Validate() const;
	idx_t GetWorkerCount() const;
	bool operator==(const LocalTopology &other) const;
};

//! Positional scans accept a direct source or one parallel-safe projection over a direct source.
enum class PositionalInput : uint8_t { NONE, SCAN_OR_PROJECTION, SCAN };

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
	//! Proof that the selected native recipe exposes exactly one physical source.
	bool single_source = false;
	//! Selected leaf scan accepts native SYSTEM sampling without filters or an existing sample.
	bool sample_scan_input = false;
	//! A direct ordinary native source that can own a complete staged Filter.
	bool filter_scan_input = false;
	PositionalInput positional_input = PositionalInput::NONE;
	//! Required permits early group termination; derived identifies a partial distinct result.
	optional_idx distinct_limit;
	//! A distinct stop request may pass through one output projection.
	bool allow_distinct_limit_projection = false;
	//! Proof that all selected native sources declare batch-index support.
	bool source_batch_index = false;
	//! Proof that the native source-order policy requires order preservation.
	bool preserve_source_order = false;
	//! Required: exact native classification, or any if unset. Derived: known classification.
	optional<OrderPreservationType> native_source_order;
	//! Exact native declarations; unset required values accept any, unset derived values are unknown.
	optional<bool> native_source_batch_index;
	optional<bool> native_single_source;
	//! Native source batches with one value per requested column, independent of hash distribution.
	vector<idx_t> single_value_partitions;
	//! Required: available outer bindings. Derived: outer bindings actually used.
	vector<CorrelatedColumn> correlations;
	void Validate(const LocalTopology &topology) const;
	bool operator==(const PlanProperties &other) const;
};

struct RequiredProperties : PlanProperties {};

struct NativePartitionSource {
	optional_idx source;
	//! Stable output slot to the source LogicalGet output position; invalid for computed columns.
	vector<optional_idx> columns;
};

struct DerivedProperties : PlanProperties {
	NativePartitionSource partition_source;
	using PlanProperties::operator==;
	bool operator==(const DerivedProperties &other) const;
	void Validate(const LocalTopology &topology) const;
	bool Satisfies(const RequiredProperties &required, const LocalTopology &topology) const;
};

} // namespace duckdb
