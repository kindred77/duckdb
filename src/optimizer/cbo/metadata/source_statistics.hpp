#pragma once

#include "duckdb/optimizer/cbo/cost/cost_preparation.hpp"
#include "duckdb/optimizer/partition_statistics_snapshot.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

namespace duckdb {
namespace cbo {
struct PartitionReadProgress {
	optional_idx count;
	idx_t paid = 0;
	optional<vector<PartitionColumnStatistics>> ranges;
	idx_t range = 0;
};

struct SourceStatistics {
	SourceStatistics(ClientContext &context, idx_t native_threads, bool verify_parallelism, bool statistics_enabled)
	    : context(context), native_threads(native_threads), verify_parallelism(verify_parallelism),
	      statistics_enabled(statistics_enabled) {
	}
	ClientContext &context;
	const idx_t native_threads;
	const bool verify_parallelism;
	const bool statistics_enabled;
	unordered_map<table_function_get_scan_work_t, shared_ptr<TableFunctionInfo>> scan_work_states;
	unordered_map<table_function_get_staged_scan_t, shared_ptr<TableFunctionInfo>> staged_scan_states;
	unordered_map<table_function_get_staged_filter_t, shared_ptr<TableFunctionInfo>> staged_filter_states;

	idx_t NativeRowGroupWorkers(const LogicalGet &get) const;
	bool ReadPartitionStatistics(const LogicalGet &get, ProjectionIndex column, NativeCandidateWork &work,
	                             PartitionReadProgress &cursor, const std::function<void()> &validate);
};
struct StringScanProgress {
	idx_t next = 0;
	double bytes_per_row = 0;
};

double StringScanWork(const NativeStatisticsColumns &input, double rows, const vector<idx_t> &slots,
                      NativeCandidateWork &work, optional_ptr<StringScanProgress> progress = nullptr);
double StringScanWidth(const BaseStatistics &stats);
double ConversionBufferBytes(const BaseStatistics &stats, idx_t batch_rows);
} // namespace cbo
} // namespace duckdb
