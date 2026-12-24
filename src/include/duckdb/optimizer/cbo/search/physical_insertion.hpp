#pragma once

#include "duckdb/optimizer/cbo/search/memo.hpp"
#include "duckdb/optimizer/cbo/search/search_scheduler.hpp"

namespace duckdb {

// Owned by one job until its current template or enforcer is published.
class PhysicalInsertionProgress {
public:
	optional<MemoInsertion> Insert(Memo &memo, SearchBudget &budget, const PhysicalExpressionDescriptor &physical,
	                               const vector<GroupId> &children) {
		// Reserve the input walk before entering the atomic insertion, including on very short stages.
		const auto prefix = 1 + children.size() + physical.order.keys.size();
		for (; reserved < prefix; reserved++) {
			if (!budget.TryConsumeWork(SearchWork::INSERT)) {
				return nullopt;
			}
		}
		idx_t visited = 0;
		auto inserted = memo.InsertPhysicalExpression(physical, children, [&]() {
			if (visited++ < reserved) {
				return !budget.DeadlineReached();
			}
			if (!budget.TryConsumeWork(SearchWork::INSERT)) {
				return false;
			}
			reserved++;
			return true;
		});
		if (inserted) {
			reserved = 0;
		}
		return inserted;
	}

private:
	idx_t reserved = 0;
};

} // namespace duckdb
