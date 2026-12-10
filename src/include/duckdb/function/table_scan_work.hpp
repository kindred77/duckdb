#pragma once

namespace duckdb {

// Local scan work estimates, not device IO measurements or row-truth proofs.
struct TableScanWork {
	double base_gets = 0, delta_gets = 0;
	double base_bytes = 0, delta_bytes = 0;
	double synopsis_gets = 0, storage_predicate_evaluations = 0;
	double native_filter_rows = 0, candidate_batches = 0;
};

} // namespace duckdb
