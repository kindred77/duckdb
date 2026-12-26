#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/column_index.hpp"
#include "duckdb/planner/column_binding.hpp"
#include "duckdb/planner/expression.hpp"

namespace duckdb {
class TopN;
class LogicalTopN;
class ClientContext;

//! Owned scan placements without producer state or references into a logical tree.
class NativeDynamicFilterPlan {
	friend class TopN;

public:
	NativeDynamicFilterPlan() = default;
	static unique_ptr<NativeDynamicFilterPlan> ForHeap(ClientContext &context, LogicalTopN &top);
	unique_ptr<NativeDynamicFilterPlan> Copy() const;
	idx_t TargetCount() const {
		return targets.size();
	}
	const LogicalType &GetKeyType() const {
		return key_type;
	}

private:
	struct Target {
		idx_t node_index = 0;
		TableIndex table_index;
		ProjectionIndex column_index;
		Identifier function_name;
		vector<ColumnIndex> column_ids;
		vector<LogicalType> types;
		vector<LogicalType> returned_types;
		vector<ProjectionIndex> projection_ids;
		LogicalType storage_type;
		unique_ptr<Expression> input;
	};

	unique_ptr<Expression> scan_predicate;
	ColumnBinding binding;
	LogicalType key_type;
	bool nulls_first = false;
	ExpressionType comparison_type = ExpressionType::INVALID;
	idx_t node_count = 0;
	vector<Target> targets;
};
} // namespace duckdb
