#pragma once

#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/common/reference_map.hpp"

namespace duckdb {
class LogicalTopKeyFilter;
class LogicalTopN;
enum class TopNStrategy : uint8_t;

namespace cbo {

//! Borrow the selected occurrences until their full logical inputs are attached.
struct SelectedBounds {
	struct TopKey {
		reference<NativePlanBinding> binding;
		reference<LogicalTopKeyFilter> filter;
	};
	struct TopN {
		reference<NativePlanBinding> binding;
		reference<LogicalTopN> logical;
		TopNStrategy strategy;
	};
	reference_map_t<const LogicalTopKeyFilter, TopKey> top_keys;
	vector<TopN> top_ns;

	bool Empty() const {
		return top_keys.empty() && top_ns.empty();
	}
	void Bind(ClientContext &context, LogicalOperator &root, const std::function<void()> &checkpoint);
};

struct ExtractedOccurrence {
	PhysicalExpression &node;
	const CostContext &selection;
	const NativeCandidateParameters &recipe;
	SelectedBounds &bounds;
	NativeSelectionPurpose purpose;
	SearchBudget &budget;
};
struct EnforcedOccurrence {
	PhysicalExpression &node;
	const NativeCandidateParameters &recipe;
	const MemoSlotMapping &mapping;
	SearchBudget &budget;
};
struct ReboundOccurrence {
	LogicalOperator &logical;
	const NativeCandidateParameters &recipe;
	const column_binding_map_t<ColumnBinding> &replacements;
	SearchBudget &budget;
};
} // namespace cbo
} // namespace duckdb
