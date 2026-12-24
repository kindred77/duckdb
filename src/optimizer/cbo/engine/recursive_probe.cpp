#include "recursive_probe.hpp"
#include "../metadata/cost_metadata.hpp"
#include "duckdb/optimizer/cbo/operators/native_implementation.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"

namespace duckdb {
namespace cbo {
static optional_ptr<const BoundColumnRefExpression>
RecursiveKeyColumn(ClientContext &context, const Expression &expression, NativeCandidateWork &work) {
	optional_ptr<const Expression> input = expression;
	while (input->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		work.budget.CheckInterrupt();
		const auto &children = input->Cast<BoundFunctionExpression>().GetChildren();
		if (children.size() != 1) {
			return nullptr;
		}
		input = children.front().get();
	}
	if (input->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return nullptr;
	}
	const auto &column = input->Cast<BoundColumnRefExpression>();
	const auto &type = column.GetReturnType();
	if (column.Depth() != 0 || type.IsNested()) {
		return nullptr;
	}
	if (type.IsIntegral()) {
		if (input.get() != &expression) {
			return nullptr;
		}
		return column;
	}
	unique_ptr<Expression> expected = column.Copy();
	ExpressionBinder::PushCollation(context, expected, type);
	if (!Expression::Equals(expression, *expected)) {
		return nullptr;
	}
	return column;
}

optional<RecursiveKeyMatch> MatchRecursiveKeys(const CostMetadata &metadata, GroupExpressionId expression,
                                               NativeCandidateWork &work) {
	const auto &memo = metadata.memo;
	auto &statistics = metadata.statistics;
	const auto &snapshot = memo.GetOperatorSnapshot(expression);
	const auto &join = snapshot.GetOperator().Cast<LogicalComparisonJoin>();
	const auto &children = memo.GetChildGroups(expression);
	if (!NativeAdmission::IsSupported(join, NativePhysicalImplementation::RECURSIVE_KEY_JOIN, children.size())) {
		return nullopt;
	}
	const auto &left = memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(children[0])).GetOperator();
	if (left.type == LogicalOperatorType::LOGICAL_CTE_REF && left.Cast<LogicalCTERef>().is_recurring) {
		return nullopt;
	}
	auto reader = memo.GetRepresentativeExpressionId(children[1]);
	const auto &state = memo.GetOperatorSnapshot(reader);
	if (state.GetOperator().type != LogicalOperatorType::LOGICAL_CTE_REF) {
		return nullopt;
	}
	const auto &ref = state.GetOperator().Cast<LogicalCTERef>();
	if (!ref.is_recurring || ref.correlated_columns || memo.ResolveGroup(children[1]) != children[1] ||
	    state.GetOutputBindings() != memo.GetOriginalOutputBindings(children[1])) {
		return nullopt;
	}
	auto owner = statistics.GetUniqueCTEDefinition(reader);
	if (!owner || !statistics.IsRecursiveCTEReference(reader)) {
		return nullopt;
	}
	const auto &cte = memo.GetOperatorSnapshot(*owner).GetOperator().Cast<LogicalRecursiveCTE>();
	if (cte.key_targets.empty()) {
		return nullopt;
	}
	vector<idx_t> distinct_idx;
	unordered_set<idx_t> keys;
	for (auto &key : cte.key_targets) {
		work.budget.CheckInterrupt();
		auto slot = key->Cast<BoundColumnRefExpression>().Binding().column_index.GetIndex();
		distinct_idx.push_back(slot);
		keys.insert(slot);
	}
	const auto &bindings = snapshot.GetChildOutputBindings()[1];
	idx_t residuals = 0;
	for (auto &condition : join.conditions) {
		work.budget.CheckInterrupt();
		auto comparison = condition.GetComparisonType();
		if (comparison != ExpressionType::COMPARE_EQUAL && comparison != ExpressionType::COMPARE_NOT_DISTINCT_FROM) {
			residuals++;
			continue;
		}
		auto column = RecursiveKeyColumn(metadata.context, condition.GetRHS(), work);
		auto probe = RecursiveKeyColumn(metadata.context, condition.GetLHS(), work);
		if (!column || !probe || !column->GetReturnType().EqualsIncludingCollation(probe->GetReturnType())) {
			return nullopt;
		}
		auto index = column->Binding().column_index;
		if (!index.IsValid() || index.GetIndex() >= bindings.size() ||
		    bindings[index.GetIndex()] != column->Binding() || !keys.erase(index.GetIndex())) {
			return nullopt;
		}
	}
	if (keys.size() == cte.key_targets.size()) {
		return nullopt;
	}
	return RecursiveKeyMatch {std::move(distinct_idx), !keys.empty(), residuals};
}

} // namespace cbo
} // namespace duckdb
