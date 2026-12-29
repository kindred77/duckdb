#pragma once

#include "duckdb/planner/operator/logical_comparison_join.hpp"

namespace duckdb {

//! Scalar operands are compared separately in their input binding coordinates.
inline bool SameComparisonJoinParameters(const LogicalComparisonJoin &a, const LogicalComparisonJoin &b) {
	if (a.join_type != b.join_type || a.mark_index != b.mark_index || a.mark_types != b.mark_types ||
	    a.duplicate_eliminated_columns.size() != b.duplicate_eliminated_columns.size() ||
	    a.delim_flipped != b.delim_flipped || a.left_projection_map != b.left_projection_map ||
	    a.right_projection_map != b.right_projection_map || a.conditions.size() != b.conditions.size()) {
		return false;
	}
	for (idx_t i = 0; i < a.conditions.size(); i++) {
		if (a.conditions[i].IsComparison() != b.conditions[i].IsComparison()) {
			return false;
		}
		if (a.conditions[i].IsComparison() &&
		    a.conditions[i].GetComparisonType() != b.conditions[i].GetComparisonType()) {
			return false;
		}
	}
	return true;
}

} // namespace duckdb
