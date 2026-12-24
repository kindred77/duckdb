#pragma once

#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/planner/column_binding_map.hpp"

namespace duckdb {
namespace cbo {

//! Per extraction. Operators may share a pass over the complete selected logical view.
class SelectionBindings {
public:
	template <class PASS>
	PASS &Pass() {
		for (auto &pass : passes) {
			if (pass->TryGet<PASS>()) {
				return pass->Get<PASS>();
			}
		}
		auto pass = make_uniq<PASS>();
		auto &result = *pass;
		passes.push_back(std::move(pass));
		tasks.emplace_back(
		    [&result](ClientContext &context, LogicalOperator &root, const std::function<void()> &checkpoint) {
			    result.Bind(context, root, checkpoint);
		    });
		return result;
	}
	bool Empty() const {
		return tasks.empty();
	}
	void Bind(ClientContext &context, LogicalOperator &root, const std::function<void()> &checkpoint) {
		for (auto &task : tasks) {
			task(context, root, checkpoint);
		}
	}

private:
	vector<unique_ptr<PhysicalBinding>> passes;
	vector<std::function<void(ClientContext &, LogicalOperator &, const std::function<void()> &)>> tasks;
};
struct ExtractedOccurrence {
	PhysicalExpression &node;
	const CostContext &selection;
	const NativeCandidateParameters &recipe;
	SelectionBindings &bindings;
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
