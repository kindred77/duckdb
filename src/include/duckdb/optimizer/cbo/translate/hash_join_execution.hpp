#pragma once

#include "duckdb/execution/operator/join/physical_hash_join.hpp"
#include "duckdb/optimizer/cbo/xforms/implementation_offers.hpp"
#include "duckdb/optimizer/cbo/operators/physical_plan.hpp"

namespace duckdb {
namespace cbo {

struct HashJoinExecution final : TypedPhysicalBinding<HashJoinExecution> {
	HashJoinExecution(PreparedHashJoin layout_p, ExecutionRegistration registration, const vector<LogicalType> &probe,
	                  const vector<LogicalType> &build)
	    : layout(std::move(layout_p)), register_operator(std::move(registration)), probe_types(probe),
	      build_types(build) {
	}
	PreparedHashJoin layout;
	ExecutionRegistration register_operator;
	const vector<LogicalType> probe_types;
	const vector<LogicalType> build_types;
};

} // namespace cbo
} // namespace duckdb
