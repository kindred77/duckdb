#pragma once

#include "duckdb/common/vector.hpp"

namespace duckdb {
class ClientContext;
class LogicalOperator;

// Local scan work estimates, not device IO measurements or row-truth proofs.
struct TableScanWork {
	double base_gets = 0, delta_gets = 0;
	double index_gets = 0, index_bytes = 0;
	double base_bytes = 0, delta_bytes = 0;
	double synopsis_gets = 0, storage_predicate_evaluations = 0;
	double native_filter_rows = 0, candidate_batches = 0;
	double selection_rows = 0;
};

//! A source's frozen execution choice; applying it must validate its captured inputs first.
class TableScanPlan {
public:
	virtual ~TableScanPlan() = default;
	virtual void Bind(ClientContext &context, LogicalOperator &op) const = 0;
	TableScanWork work;
	//! Compact fused-source outputs in original scan-input coordinates, preserving order and duplicates.
	bool compact_output = false;
	vector<idx_t> final_columns;
};

} // namespace duckdb
