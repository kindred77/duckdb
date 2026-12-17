#pragma once

#include "duckdb/execution/window_plan.hpp"

namespace duckdb {

//! Retains the mutated window and completed classifications if a partition check suspends.
class NativeWindowPlanner {
public:
	NativeWindowPlanner(LogicalWindow &op, const vector<ColumnBinding> &bindings);
	NativeWindowPlan Plan(ClientContext &context, const vector<column_binding_set_t> &uccs,
	                      const vector<ColumnBinding> &bindings, bool single_source,
	                      const NativeWindowPartitionCheck &partition_check);

private:
	LogicalWindow &op;
	NativeWindowPlan result;
	vector<idx_t> blocking_windows;
	vector<idx_t> streaming_windows;
	vector<idx_t> partitioned_windows;
	vector<idx_t> degenerate_frames;
	vector<vector<column_t>> partitioned_columns;
	bool checking_partition = false;
};

} // namespace duckdb
