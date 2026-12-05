#pragma once

#include "duckdb/optimizer/cbo/properties.hpp"

#include <limits>

namespace duckdb {

struct NativeStatisticsView;

enum class CostOperation : uint8_t {
	SCAN,
	FILTER,
	PROJECTION,
	HASH_JOIN,
	NESTED_LOOP_JOIN,
	HASH_AGGREGATE,
	PERFECT_HASH_AGGREGATE,
	PARTITIONED_AGGREGATE,
	SORT,
	TOP_N,
	UNNEST,
	UNION_ALL,
	UNION_DISTINCT,
	EXCEPT_ALL,
	EXCEPT_DISTINCT,
	INTERSECT_ALL,
	INTERSECT_DISTINCT,
	LIMIT,
	MATERIALIZE,
	PASS_THROUGH
};

enum class CostRejection : uint8_t { NONE, CHILD, THREADS, MEMORY, UNKNOWN_MEMORY };

struct CostRelation {
	double global_rows = 0;
	//! Rows processed on this host, supplied explicitly by the physical candidate.
	double local_rows = 0;
	double width_bytes = 0;
	bool has_unknown_rows = false;
	bool has_variable_width = false;
	static CostRelation FromStatistics(const NativeStatisticsView &statistics, double local_rows);
};

struct CostResources {
	double memory_limit_bytes = std::numeric_limits<double>::max();
	idx_t max_threads = 1;
	bool require_known_memory = false;
	bool operator==(const CostResources &other) const;
};

struct CostInput {
	CostOperation operation = CostOperation::SCAN;
	CostRelation output;
	vector<CostRelation> inputs;
	LocalTopology topology;
	idx_t threads = 1;
	bool parallel = false;
	bool can_spill = false;
	idx_t build_child = 1;
	double groups = 0;
	//! Dense perfect hash slots, including unoccupied entries.
	double allocated_groups = 0;
	double retained_rows = 0;
	double group_state_bytes = 0;
	//! Native packed sort layouts; zero key width uses the relation-width estimate.
	double sort_key_bytes = 0;
	double sort_payload_bytes = 0;
	bool variable_state = false;
	double fixed_memory_bytes = 0;
	double extra_cpu_work = 0;
	double executions = 1;
};

struct CostEstimate {
	double executions = 1;
	bool feasible = true;
	CostRejection rejection = CostRejection::NONE;
	//! Relative work units, not elapsed milliseconds.
	double total = 0;
	double startup = 0;
	double child_cost = 0;
	double cpu_work = 0;
	double read_bytes = 0;
	double write_bytes = 0;
	double spill_bytes = 0;
	double peak_memory_bytes = 0;
	double global_rows = 0;
	double local_rows = 0;
	double build_rows = 0;
	double probe_rows = 0;
	double groups = 0;
	double group_state_bytes = 0;
	idx_t threads = 1;
	bool statistics_unknown = false;
	bool memory_is_estimate = false;
};

//! Non-negative additive work. Changing overlap semantics requires a new pruning proof.
class NativeCostModel {
public:
	CostEstimate Estimate(const CostInput &input, const CostResources &resources,
	                      const vector<CostEstimate> &children) const;
	CostEstimate GetLowerBound(const CostInput &input, const CostResources &resources) const;

private:
	CostEstimate EstimateInternal(const CostInput &input, const CostResources &resources,
	                              const vector<CostEstimate> &children, bool lower_bound) const;
};

} // namespace duckdb
