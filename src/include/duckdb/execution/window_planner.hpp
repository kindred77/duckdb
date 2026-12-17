#pragma once

#include "duckdb/execution/window_plan.hpp"

namespace duckdb {

//! Resume with the same inputs after a partition check or checkpoint suspends.
class NativeWindowPlanner {
public:
	NativeWindowPlanner(ClientContext &context, LogicalWindow &op, idx_t input_width);
	NativeWindowPlan Plan(const vector<column_binding_set_t> &uccs, const vector<ColumnBinding> &bindings,
	                      bool single_source, const NativeWindowPartitionCheck &partition_check,
	                      const std::function<void()> &checkpoint = {});

private:
	void Checkpoint(const std::function<void()> &checkpoint) const;
	void GroupWindows(const std::function<void()> &checkpoint);
	void MatchWindow(idx_t idx, idx_t output_pos, const std::function<void()> &checkpoint);

private:
	ClientContext &context;
	LogicalWindow &op;
	NativeWindowPlan result;
	vector<optional<NativeWindowMode>> modes;
	vector<vector<column_t>> partitioned_columns;
	optional_idx widest;
	bool has_streaming = false;
	bool checking_partition = false;

	idx_t next_mode = 0;
	vector<idx_t> blocking_windows;
	vector<idx_t> special_windows;
	vector<idx_t> degenerate_frames;

	idx_t next_expression = 0;
	idx_t over_idx = 0;
	optional_idx next_match;
	vector<idx_t> matching;
	vector<idx_t> unprocessed;
	optional<NativeWindowGroup> pending_group;

	idx_t next_input = 0;
	idx_t next_frame = 0;
};

} // namespace duckdb
