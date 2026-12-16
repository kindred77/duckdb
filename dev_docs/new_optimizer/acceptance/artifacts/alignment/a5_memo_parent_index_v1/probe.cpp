#include "duckdb/optimizer/cbo/memo.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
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
	std::cout << "reads\tparents\twidth\trepeat\tmerge_ns\n";
	for (bool reads : {false, true}) {
		for (idx_t width : {128, 1024, 4096}) {
			for (idx_t parents : {idx_t(0), idx_t(4), width}) {
				for (idx_t repeat = 0; repeat < 12; repeat++) {
					Memo memo;
					auto left = memo.InsertLogicalPlan(Constant(1));
					auto right = memo.InsertLogicalPlan(Constant(2));
					vector<GroupId> expected;
					for (idx_t i = 0; i < width; i++) {
						auto node = Constant(3 + i);
						if (i < parents) {
							node->children[0] = Constant(2);
							if (reads) {
								node->expressions[0] = make_uniq<BoundColumnRefExpression>(
								    LogicalType::INTEGER, ColumnBinding(TableIndex(2), ProjectionIndex(0)));
							}
						}
						expected.push_back(memo.InsertLogicalPlan(std::move(node)));
					}
					auto version = memo.GetVersion();
					auto start = std::chrono::steady_clock::now();
					memo.MergeGroups(left, right);
					auto elapsed = std::chrono::steady_clock::now() - start;
					for (idx_t i = 0; i < width; i++) {
						auto node = Constant(3 + i);
						if (i < parents) {
							node->children[0] = Constant(1);
							if (reads) {
								node->expressions[0] = make_uniq<BoundColumnRefExpression>(
								    LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0)));
							}
						}
						if (memo.InsertLogicalPlan(std::move(node)) != expected[i]) {
							return 1;
						}
					}
					if (memo.GetVersion() != version + 1 || memo.ResolveGroup(right) != left) {
						return 2;
					}
					std::cout << reads << '\t' << parents << '\t' << width << '\t' << repeat << '\t'
					          << std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() << '\n';
				}
			}
		}
	}
}
