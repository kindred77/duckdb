#include "duckdb/optimizer/cbo/native_candidate_plan.hpp"

namespace duckdb {

NativeCandidateInput NativeCandidateInput::ExistingGroup(GroupId group) {
	return {group, CandidateExpressionId()};
}

NativeCandidateInput NativeCandidateInput::NewExpression(CandidateExpressionId expression) {
	return {GroupId(), expression};
}

CandidateExpressionId NativeCandidatePlan::AddExpression(unique_ptr<NativeOperatorSnapshot> snapshot,
                                                         vector<NativeCandidateInput> children) {
	if (!snapshot || snapshot->GetChildOutputBindings().size() != children.size()) {
		throw InternalException("Native candidate expression has no snapshot or incompatible arity");
	}
	if (expressions.size() >= 100000) {
		throw InvalidInputException("Native candidate expression limit exceeded");
	}
	for (auto &child : children) {
		if (child.group.IsValid() == child.expression.IsValid()) {
			throw InternalException("Native candidate input requires exactly one group or expression");
		}
		if (child.expression.IsValid() && child.expression.index >= expressions.size()) {
			throw InvalidInputException("Native candidate input must reference an earlier expression");
		}
	}
	auto id = CandidateExpressionId(expressions.size());
	expressions.push_back({std::move(snapshot), std::move(children)});
	return id;
}

const NativeOperatorSnapshot &NativeCandidatePlan::GetRootSnapshot() const {
	if (expressions.empty()) {
		throw InvalidInputException("Native candidate plan has no root expression");
	}
	return *expressions.back().snapshot;
}

idx_t NativeCandidatePlan::GetExpressionCount() const {
	return expressions.size();
}

} // namespace duckdb
