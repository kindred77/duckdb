#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include <functional>

namespace duckdb {
class ClientContext;
class LogicalWindow;
class PhysicalOperator;
class PhysicalPlanGenerator;

enum class NativeWindowMode : uint8_t { BLOCKING, STREAMING, PARTITIONED };

struct NativeWindowGroup {
	NativeWindowMode mode = NativeWindowMode::BLOCKING;
	vector<unique_ptr<Expression>> expressions;
	vector<column_t> partition_columns;
	vector<LogicalType> types;
};

struct NativeWindowPlan {
	vector<LogicalType> child_types;
	vector<LogicalType> input_types;
	vector<LogicalType> output_types;
	optional_idx partition_limit;
	vector<unique_ptr<Expression>> hoisted;
	vector<NativeWindowGroup> groups;
	vector<unique_ptr<Expression>> projection;
	NativeWindowPlan Copy() const;
};

//! Frozen query-local program: consumers receive independent expression copies only.
class NativeWindowRecipe {
public:
	explicit NativeWindowRecipe(NativeWindowPlan plan_p) : plan(std::move(plan_p)) {
	}
	NativeWindowPlan Copy() const {
		return plan.Copy();
	}

private:
	NativeWindowPlan plan;
};

using NativeWindowPartitionCheck = std::function<bool(const vector<unique_ptr<Expression>> &, vector<column_t> &)>;

//! Consumes owned window expressions without creating physical operators or execution state.
NativeWindowPlan CreateNativeWindowPlan(ClientContext &context, LogicalWindow &op,
                                        const vector<column_binding_set_t> &unique_sets,
                                        const vector<ColumnBinding> &bindings, bool single_source,
                                        const NativeWindowPartitionCheck &partition_check);
//! Constructs a fixed lowering and verifies its input capabilities, without selecting a different mode.
PhysicalOperator &BuildNativeWindowPlan(ClientContext &context, PhysicalPlanGenerator &generator,
                                        PhysicalOperator &child, NativeWindowPlan plan, idx_t estimated_cardinality);
} // namespace duckdb
