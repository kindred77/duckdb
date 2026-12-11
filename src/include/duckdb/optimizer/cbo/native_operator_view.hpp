#pragma once

#include "duckdb/planner/logical_operator.hpp"
#include <functional>

namespace duckdb {

class NativeOperatorSnapshot;
class LogicalGet;

//! Equal frozen scan descriptions; callers also preserve the source evaluation occurrence.
bool NativeScansEqual(const LogicalGet &left, const LogicalGet &right, const std::function<void()> &checkpoint);

struct CapturedNativeOperator {
	unique_ptr<NativeOperatorSnapshot> snapshot;
	vector<unique_ptr<LogicalOperator>> children;
};

class NativeOperatorSnapshot {
public:
	NativeOperatorSnapshot() = default;
	NativeOperatorSnapshot(const NativeOperatorSnapshot &) = delete;
	NativeOperatorSnapshot &operator=(const NativeOperatorSnapshot &) = delete;
	NativeOperatorSnapshot(NativeOperatorSnapshot &&) = delete;
	NativeOperatorSnapshot &operator=(NativeOperatorSnapshot &&) = delete;
	static CapturedNativeOperator CaptureOperator(unique_ptr<LogicalOperator> node);
	static void ValidateSupportedOperator(const LogicalOperator &node);
	unique_ptr<LogicalOperator> CopyOperatorWithoutChildren() const;
	const LogicalOperator &GetOperator() const;
	const vector<ColumnBinding> &GetOutputBindings() const;
	const vector<vector<ColumnBinding>> &GetChildOutputBindings() const;
	const vector<vector<LogicalType>> &GetChildOutputTypes() const;
	bool RequiresSeparateEvaluation() const;

private:
	unique_ptr<LogicalOperator> node;
	vector<ColumnBinding> bindings;
	vector<vector<ColumnBinding>> child_bindings;
	vector<vector<LogicalType>> child_types;
};

} // namespace duckdb
