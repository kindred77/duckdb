#pragma once

#include "duckdb/optimizer/cbo/native_operator_view.hpp"

namespace duckdb {

//! The operator owns the expressions until the walk finishes.
struct NativeScalarWalk {
	NativeScalarProperties result;
	struct PendingExpression {
		reference<const Expression> expression;
		idx_t depth;
		bool full_batch;
		idx_t case_conversions;
	};
	vector<PendingExpression> pending;

	idx_t next_root = 0;
	bool roots_ready = false;

	void Run(const LogicalOperator &op, const std::function<void()> &checkpoint,
	         optional_ptr<vector<ColumnBinding>> used_columns);
};
} // namespace duckdb
