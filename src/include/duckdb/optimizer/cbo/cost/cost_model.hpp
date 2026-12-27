#pragma once

#include "duckdb/optimizer/cbo/base/properties.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/vector_size.hpp"
#include "duckdb/common/enums/cte_execution_policy.hpp"
#include "duckdb/function/table_scan_work.hpp"
#include "duckdb/parallel/pipeline_broadcast_exchange_policy.hpp"

#include <functional>
#include <limits>

namespace duckdb {

struct NativeStatisticsView;
struct NativeStatisticsSnapshot;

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
	PASS_THROUGH,
	VECTOR_PROJECTION,
	WINDOW,
	SAMPLE,
	SAMPLE_SCAN,
	TOP_KEY_FILTER,
	CTE,
	FILTER_SCAN,
	TABLE_IN_OUT,
	LIMITED_DISTINCT,
	FOLDED_VALUES,
	RUNTIME_VALUES,
	UNGROUPED_AGGREGATE,
	PIECEWISE_MERGE_JOIN,
	IE_JOIN,
	POSITIONAL_SCAN,
	POSITIONAL_JOIN,
	ASOF_JOIN,
	ASOF_LOOP_JOIN,
	RECURSIVE_UNION_ALL,
	RECURSIVE_UNION,
	PIVOT,
	RECURSIVE_KEY_JOIN,
	PROVIDER
};

enum class CostFinalizeSource : uint8_t { NONE, PERFECT_HASH, UNGROUPED };

inline CostFinalizeSource GetFinalizeSource(CostOperation operation) {
	switch (operation) {
	case CostOperation::PERFECT_HASH_AGGREGATE:
		return CostFinalizeSource::PERFECT_HASH;
	case CostOperation::UNGROUPED_AGGREGATE:
		return CostFinalizeSource::UNGROUPED;
	default:
		return CostFinalizeSource::NONE;
	}
}

enum class CostRejection : uint8_t { NONE, CHILD, THREADS, MEMORY, UNKNOWN_MEMORY };

struct CostBatchWork {
	double rows;
	double chunks;
};

class CostPipelineLayout {
public:
	//! A full-vector prefix followed by repeated scans of full vectors and a narrower tail.
	struct Cycle {
		double full_rows;
		double tail_rows;

		double prefix_rows = 0;
		double repetitions = 1;

		double ScanRows() const {
			return full_rows + tail_rows;
		}
		double Rows() const {
			return prefix_rows + repetitions * ScanRows();
		}
		bool operator==(const Cycle &other) const {
			return full_rows == other.full_rows && tail_rows == other.tail_rows && prefix_rows == other.prefix_rows &&
			       repetitions == other.repetitions;
		}
	};
	//! Consecutive chunks of the same width or repetitions of one cycle within a serial pipeline.
	struct BatchRun {
		idx_t first_run;
		double end_rows;
		idx_t batch_rows;
		//! Rows skipped within the first chunk or cycle by streaming limits.
		double first_offset;
		double end_chunks;
		//! Streaming operators in the same pipeline can disable downstream caching.
		bool may_stop_early;
		Cycle cycle;

		double ChunksThrough(double rows) const;
		double RowsThrough(double chunks) const;

		bool operator==(const BatchRun &other) const {
			return first_run == other.first_run && end_rows == other.end_rows && batch_rows == other.batch_rows &&
			       first_offset == other.first_offset && end_chunks == other.end_chunks &&
			       may_stop_early == other.may_stop_early && cycle == other.cycle;
		}
	};

public:
	void Append(double rows, idx_t batch_rows, double first_offset = 0, bool continues_pipeline = false,
	            bool may_stop_early = false, Cycle cycle = {0, 0, 0, 1});
	CostBatchWork Prefix(double prefix, idx_t chunks_per_fill) const;
	double Rows() const {
		return runs.empty() ? 0 : runs.back().end_rows;
	}
	double Chunks() const {
		return runs.empty() ? 0 : runs.back().end_chunks;
	}
	const vector<BatchRun> &Runs() const {
		return runs;
	}

private:
	vector<BatchRun> runs;
};

struct CostRelation {
	double global_rows = 0;
	//! Rows processed on this host, supplied explicitly by the physical candidate.
	double local_rows = 0;
	double width_bytes = 0;
	bool has_unknown_rows = false;
	bool has_variable_width = false;
	//! Expected rows per full output batch of the selected plan, independent of vector allocation capacity.
	idx_t batch_rows = STANDARD_VECTOR_SIZE;
	//! Selected serial pipelines in delivery order, when known.
	shared_ptr<const CostPipelineLayout> pipelines = nullptr;
	//! Alternative delivery when a downstream operator can stop this pipeline early.
	shared_ptr<const CostPipelineLayout> uncached_pipelines = nullptr;

	CostBatchWork Batches() const;
	bool SameBatching(const CostRelation &other) const;
	static CostRelation FromStatistics(const NativeStatisticsView &statistics, double local_rows);
	static CostRelation FromStatistics(const NativeStatisticsSnapshot &statistics, double local_rows);
	static CostRelation FromSingleHostStatistics(const NativeStatisticsSnapshot &statistics);
};

struct CostResources {
	double memory_limit_bytes = std::numeric_limits<double>::max();
	idx_t max_threads = 1;
	bool require_known_memory = false;
	bool operator==(const CostResources &other) const;
};

struct CostWindowInput {
	CostRelation grouping;
	//! Partition sorting may be bypassed at execution; grouping materialization remains.
	bool partitioned = false;
	//! Native packed sort layouts for the coarse sorting proxy, when available.
	double sort_key_bytes = 0;
	double sort_payload_bytes = 0;
	bool variable_sort_width = false;
};

struct CostAggregateStateWork {
	double initialize_states = 0;
	double update_rows = 0;
	//! Subset of updates that only count valid arguments in a dense table.
	double validity_count_rows = 0;
	//! Ungrouped payload updates dispatched to a clustered integer accumulator.
	double integer_accumulation_rows = 0;
	double state_pointer_writes = 0;
	//! Hash table key work on partial rows, including rows that supply the first state for a key.
	double merge_key_work = 0;
	double combine_states = 0;
	//! State initialization while importing exported partial rows.
	double import_states = 0;
	double finalize_states = 0;
	//! Lookup, import and combine work needed by the first producing partition.
	optional<double> startup_merge_work;
	//! Scan-time aggregate finalization before the first output vector.
	optional<double> startup_finalize_states;
};

struct CostColumnDataBlock {
	struct DedicatedHeap {
		idx_t descriptor_index;
		idx_t allocation_bytes;
		double oversized_fraction = 1;
		//! Non-inline bytes per ordinary value interspersed with oversized strings.
		idx_t ordinary_length = 0;
	};

	idx_t payload_bytes;
	idx_t allocation_bytes;
	//! Per-column storage in append order for one flat chunk, including validity masks.
	vector<idx_t> vector_bytes;
	//! Oversized strings allocate a separate buffer per row immediately after their descriptor vector.
	vector<DedicatedHeap> dedicated_heaps = {};
	//! Logical columns copied per row, excluding string heap allocations.
	idx_t column_count = 1;
};

enum class InputConsumption : uint8_t { STREAM, DRAIN };

struct CostInput {
	CostOperation operation = CostOperation::SCAN;
	optional<TableScanWork> scan_work;
	CostRelation output;
	vector<CostRelation> inputs;
	//! Empty means all inputs stream. Otherwise one entry per physical slot.
	vector<InputConsumption> consumption;
	//! Native DISTINCT source reads, once per aggregate and grouping set.
	vector<CostRelation> distinct_inputs;
	//! Native internal Window grouping layouts, in input order.
	vector<CostWindowInput> window_inputs;
	//! Fixed native Window lowering stages; external child costs enter the pipeline once.
	vector<CostInput> window_stages;
	LocalTopology topology;
	idx_t threads = 1;
	bool parallel = false;
	bool can_spill = false;
	//! Spillable state remains evictable while this operator produces its output.
	bool can_spill_while_scanning = false;
	idx_t build_child = 1;
	//! Comparisons evaluated on pairs returned by the range keys.
	idx_t range_join_residuals = 0;
	double groups = 0;
	//! Dense perfect hash slots, including unoccupied entries.
	double allocated_groups = 0;
	double retained_rows = 0;
	double group_state_bytes = 0;
	//! Native aggregate peak, including row blocks and hash slots; also used for internal MARK groups.
	optional<double> aggregate_memory_bytes;
	//! A left Delim producer also caches its rows for the probe pipeline.
	optional_idx delim_producer;
	optional<CostAggregateStateWork> aggregate_state_work;
	optional<double> sample_memory_bytes;
	optional<double> top_key_memory_bytes;
	//! Estimated resident projection buffers whose actual allocations are admitted at execution.
	optional<double> projection_memory_bytes;
	//! One result projection per source, independent of the number of integer finalizers.
	CostFinalizeSource finalize_source = CostFinalizeSource::NONE;
	bool sample_blocking = false;
	//! Keyed recursion drains its hash state only after convergence.
	bool recursive_using_key = false;
	//! A partial probe maintains a separate index over the recurring state.
	bool recursive_partial_key = false;
	//! Only unkeyed recurring scans retain previous frontiers in a separate collection.
	bool ref_recurring = false;
	//! Output cells initialized per PIVOT input row, excluding forwarded grouping columns.
	idx_t pivot_columns = 0;
	//! Native packed sort layouts; zero key width uses the relation-width estimate.
	double sort_key_bytes = 0;
	double sort_payload_bytes = 0;
	bool variable_state = false;
	//! Conditional native allocations still require runtime admission, not spill credit.
	bool memory_check_deferred = false;
	CTEExecutionPolicy cte_policy = CTEExecutionPolicy::ADAPTIVE;
	//! Expected delivery of the selected CTE branches. Empty means use the working table estimate.
	PipelineBroadcastExchangeConsumerSummary cte_delivery;
	//! Nonzero only when every reader has a fixed, independent grouped sink.
	idx_t direct_grouped_consumers = 0;
	//! Concurrent producer windows, including pending ordered batches. Zero means serial refills.
	idx_t cte_read_ahead_chunks = 0;
	//! Selected producer's semantic row bound for required materialization.
	optional_idx cte_materialization_rows;
	//! Allocator layout for a CTE producer or the build side of a cross product.
	optional<CostColumnDataBlock> column_data_block;
	double fixed_memory_bytes = 0;
	double extra_cpu_work = 0;
	double executions = 1;
	//! Input prefix for bounded distinct or the longest buffered CTE consumer, including skipped rows.
	double consumed_rows = 0;
};

namespace cbo {
struct ScopeWork;

//! One execution on this host. Child prices, concurrency and execution counts belong to the cost service.
struct LocalCostInput {
	CostOperation operation;
	const CostRelation &output;
	const vector<CostRelation> &inputs;
	double expression_work;
	const optional<TableScanWork> &scan_work;
	CostFinalizeSource finalize_source;
	idx_t build_child;
	double input_bytes = 0;
	double allocated_groups = 0;
	double sort_key_bytes = 0;
	double sort_payload_bytes = 0;
	double retained_rows = 0;
	idx_t pivot_columns = 0;
	bool sample_blocking = false;
	double processed_rows = 0;
	double materialized_bytes = 0;
	double group_state_bytes = 0;
	idx_t threads = 1;
	optional_ptr<const ScopeWork> scope = nullptr;
};

struct LocalCost {
	double cpu_work = 0;
	double read_bytes = 0;
	double write_bytes = 0;
	double startup_cpu = 0;
	double startup_bytes = 0;
	//! Additional state beyond the fixed reservation in CostInput.
	double state_bytes = 0;
};

class LocalCostModel {
public:
	virtual ~LocalCostModel() = default;
	virtual LocalCost Estimate(const LocalCostInput &input) const = 0;
	//! Without a proof only non-negativity is known.
	virtual LocalCost LowerBound(const LocalCostInput &input) const {
		return {};
	}
};

class OrderingCostModel final : public LocalCostModel {
public:
	explicit OrderingCostModel(CostOperation operation_p) : operation(operation_p) {
	}
	LocalCost Estimate(const LocalCostInput &input) const override;
	LocalCost LowerBound(const LocalCostInput &input) const override {
		return Estimate(input);
	}

private:
	const CostOperation operation;
};

class BlockingCostModel final : public LocalCostModel {
public:
	explicit BlockingCostModel(CostOperation operation_p) : operation(operation_p) {
	}
	LocalCost Estimate(const LocalCostInput &input) const override;
	LocalCost LowerBound(const LocalCostInput &input) const override {
		return Estimate(input);
	}

private:
	const CostOperation operation;
};

class JoinCostModel final : public LocalCostModel {
public:
	explicit JoinCostModel(CostOperation operation_p) : operation(operation_p) {
	}
	LocalCost Estimate(const LocalCostInput &input) const override;
	LocalCost LowerBound(const LocalCostInput &input) const override {
		return Estimate(input);
	}

private:
	const CostOperation operation;
};

class RelationalCostModel final : public LocalCostModel {
public:
	LocalCost Estimate(const LocalCostInput &input) const override;
	LocalCost LowerBound(const LocalCostInput &input) const override {
		return Estimate(input);
	}
};

} // namespace cbo

struct CostDeferredMemory {
	double required_peak_bytes = 0;
	double conditional_peak_bytes = 0;
	//! Conditional allocations that can overlap a downstream projection.
	double output_pipeline_bytes = conditional_peak_bytes;
	//! Allocations such as adaptive CTE storage that survive a blocking sink.
	double retained_bytes = output_pipeline_bytes;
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
	//! Part of the overlapping peak that can be evicted while producing output.
	double reclaimable_memory_bytes = 0;
	//! Resident state destroyed only after the source has been fully drained.
	double released_on_drain_bytes = 0;
	double global_rows = 0;
	double local_rows = 0;
	double build_rows = 0;
	double probe_rows = 0;
	double groups = 0;
	double group_state_bytes = 0;
	idx_t threads = 1;
	bool statistics_unknown = false;
	bool memory_is_estimate = false;
	bool memory_check_deferred = false;
	//! At least one selected stage depends on admission at execution.
	bool deferred_admission = false;
	//! Keep both components explicitly: their saturated sum cannot recover the required peak.
	optional<CostDeferredMemory> deferred_memory;

	double AddToChildCost(double prefix) const;
	double GetRequiredPeakMemory() const {
		return deferred_memory ? deferred_memory->required_peak_bytes : peak_memory_bytes;
	}
};

//! Non-negative additive work. Changing overlap semantics requires a new pruning proof.
class NativeCostModel {
public:
	NativeCostModel() = default;
	explicit NativeCostModel(std::function<void()> check_interrupt_p) : check_interrupt(std::move(check_interrupt_p)) {
	}

	CostEstimate Estimate(const CostInput &input, const CostResources &resources, const vector<CostEstimate> &children,
	                      optional_ptr<const cbo::LocalCostModel> local = nullptr) const;
	//! Supply all selected child costs once the inputs are fixed, or none before child optimization.
	CostEstimate GetLowerBound(const CostInput &input, const CostResources &resources,
	                           const vector<CostEstimate> &children = {},
	                           optional_ptr<const cbo::LocalCostModel> local = nullptr) const;

private:
	CostEstimate EstimateInternal(const CostInput &input, const CostResources &resources,
	                              const vector<CostEstimate> &children, bool lower_bound,
	                              optional_ptr<const cbo::LocalCostModel> local = nullptr) const;

private:
	std::function<void()> check_interrupt;
};

} // namespace duckdb
