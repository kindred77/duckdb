#include "duckdb/optimizer/cbo/search/memo.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>

using namespace duckdb;

static unique_ptr<NativeOperatorSnapshot> Snapshot(idx_t table, int32_t value) {
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(value)));
	auto projection = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
	projection->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	projection->ResolveOperatorTypes();
	return std::move(NativeOperatorSnapshot::CaptureOperator(std::move(projection)).snapshot);
}

int main() {
	for (idx_t unrelated : {0, 1000, 4000}) {
		Memo memo;
		auto dummy = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
		auto base = memo.InsertGroupExpression(Snapshot(1, 7), {dummy});
		for (idx_t i = 0; i < unrelated; i++) {
			memo.InsertGroupExpression(Snapshot(i + 2, 7), {dummy});
		}
		auto groups = memo.GetGroupCount();
		auto expressions = memo.GetExpressionCount();
		auto version = memo.GetVersion();
		vector<double> elapsed;
		const idx_t repetitions = 256;
		for (idx_t sample = 0; sample < 9; sample++) {
			vector<unique_ptr<NativeOperatorSnapshot>> snapshots;
			for (idx_t i = 0; i < repetitions; i++) {
				snapshots.push_back(Snapshot(1, 7));
			}
			auto start = std::chrono::steady_clock::now();
			for (auto &snapshot : snapshots) {
				auto entry = memo.InsertEquivalentExpression(base.group, std::move(snapshot), {dummy});
				if (entry.expression != base.expression || entry.group != base.group) {
					throw InternalException("Equivalent insertion changed the result");
				}
			}
			auto end = std::chrono::steady_clock::now();
			if (memo.GetGroupCount() != groups || memo.GetExpressionCount() != expressions ||
			    memo.GetVersion() != version) {
				throw InternalException("Equivalent insertion changed the Memo");
			}
			elapsed.push_back(std::chrono::duration<double, std::micro>(end - start).count() / repetitions);
		}
		std::sort(elapsed.begin(), elapsed.end());
		std::cout << unrelated << '\t' << elapsed[4] << '\t' << elapsed[1] << '\t' << elapsed[7] << '\n';
	}
}
