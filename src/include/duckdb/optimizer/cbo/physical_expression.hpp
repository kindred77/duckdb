#pragma once

#include "duckdb/optimizer/cbo/memo.hpp"

namespace duckdb {
namespace cbo {

//! Borrow the actual physical inputs, which can differ from the logical origin.
class PhysicalExpressionHandle {
public:
	PhysicalExpressionHandle(const Memo &memo_p, GroupExpressionId expression_p)
	    : memo(memo_p), expression(expression_p), version(memo.GetPhysicalExpression(expression).memo_version) {
	}

	const PhysicalExpressionDescriptor &Descriptor() const {
		const auto &descriptor = memo.GetPhysicalExpression(expression);
		if (descriptor.memo_version != version) {
			throw InternalException("Stale physical expression handle");
		}
		return descriptor;
	}

	const vector<GroupId> &ChildGroups() const {
		Descriptor();
		return memo.GetChildGroups(expression);
	}

private:
	const Memo &memo;
	GroupExpressionId expression;
	idx_t version;
};

} // namespace cbo
} // namespace duckdb
