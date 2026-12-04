#pragma once

#include "duckdb/planner/logical_operator.hpp"

namespace duckdb {

class NativeOperatorSnapshot;

struct CapturedNativeOperator {
	unique_ptr<NativeOperatorSnapshot> snapshot;
	vector<unique_ptr<LogicalOperator>> children;
};

class NativeOperatorSnapshot {
public:
	static CapturedNativeOperator Capture(unique_ptr<LogicalOperator> node);
	static void Validate(const LogicalOperator &node);
	unique_ptr<LogicalOperator> CloneForMaterialization() const;
	const LogicalOperator &Operator() const;
	const vector<ColumnBinding> &Bindings() const;
	const vector<vector<ColumnBinding>> &ChildBindings() const;
	const vector<vector<LogicalType>> &ChildTypes() const;
	bool RequiresOccurrence() const;

private:
	unique_ptr<LogicalOperator> node;
	vector<ColumnBinding> bindings;
	vector<vector<ColumnBinding>> child_bindings;
	vector<vector<LogicalType>> child_types;
};

} // namespace duckdb
