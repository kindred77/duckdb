#pragma once

#include "duckdb/optimizer/cbo/memo.hpp"

namespace duckdb {

struct CandidateExpressionId : public TypedIndex<CandidateExpressionId> {
	using TypedIndex::TypedIndex;
};

struct NativeCandidateInput {
	GroupId group;
	CandidateExpressionId expression;

	static NativeCandidateInput ExistingGroup(GroupId group);
	static NativeCandidateInput NewExpression(CandidateExpressionId expression);
};

//! A bounded logical candidate in topological order; the last expression is its root.
class NativeCandidatePlan {
public:
	NativeCandidatePlan() = default;
	NativeCandidatePlan(const NativeCandidatePlan &) = delete;
	NativeCandidatePlan &operator=(const NativeCandidatePlan &) = delete;
	NativeCandidatePlan(NativeCandidatePlan &&) = default;
	NativeCandidatePlan &operator=(NativeCandidatePlan &&) = default;
	CandidateExpressionId AddExpression(unique_ptr<NativeOperatorSnapshot> snapshot,
	                                    vector<NativeCandidateInput> children);
	const NativeOperatorSnapshot &GetRootSnapshot() const;
	idx_t GetExpressionCount() const;

private:
	friend class Memo;
	struct CandidateExpression {
		unique_ptr<NativeOperatorSnapshot> snapshot;
		vector<NativeCandidateInput> children;
	};
	vector<CandidateExpression> expressions;
};

} // namespace duckdb
