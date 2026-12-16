#include "duckdb/optimizer/cbo/memo.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

#include <chrono>
#include <iostream>

using namespace duckdb;

static unique_ptr<LogicalOperator> Constant(idx_t table) {
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
	auto result = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
	result->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	result->ResolveOperatorTypes();
	return result;
}

int main() {
	std::cout << "members\trepeat\tmerge_ns\n";
	for (idx_t width : {128, 1024, 4096}) {
		for (idx_t repeat = 0; repeat < 12; repeat++) {
			Memo memo;
			auto group = memo.InsertLogicalPlan(Constant(1));
			auto inputs = memo.GetChildGroups(memo.GetRepresentativeExpressionId(group));
			for (idx_t i = 2; i <= width; i++) {
				auto snapshot = NativeOperatorSnapshot::CaptureOperator(Constant(i));
				memo.InsertEquivalentExpression(group, std::move(snapshot.snapshot), inputs);
			}
			auto extra = memo.InsertLogicalPlan(Constant(width + 1));
			if (memo.GetLogicalGroupExpressions(group).size() != width || extra == group) {
				return 1;
			}
			auto start = std::chrono::steady_clock::now();
			memo.MergeGroups(group, extra);
			auto elapsed = std::chrono::steady_clock::now() - start;
			if (memo.GetLogicalGroupExpressions(group).size() != width + 1 || memo.ResolveGroup(extra) != group) {
				return 2;
			}
			std::cout << width << '\t' << repeat << '\t'
			          << std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() << '\n';
		}
	}
}
