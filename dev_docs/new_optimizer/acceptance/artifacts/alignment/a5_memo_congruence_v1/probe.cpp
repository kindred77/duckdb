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
	std::cout << "sparse\tlevels\tpairs\trepeat\thashes\tmerge_ns\n";
	for (bool sparse : {false, true}) {
		for (idx_t levels : {1, 2}) {
			for (idx_t width : {8, 32, 128}) {
				for (idx_t repeat = 0; repeat < 9; repeat++) {
					MemoProfile profile;
					Memo memo(1000, 100000, repeat == 0 ? &profile : nullptr);
					auto left = memo.InsertLogicalPlan(Constant(1));
					auto right = memo.InsertLogicalPlan(Constant(2));
					if (sparse) {
						for (idx_t i = 0; i < width * levels * 3; i++) {
							memo.InsertLogicalPlan(Constant(1000 + i));
						}
					}
					auto parent = [&](GroupId child, idx_t table) {
						auto node = Constant(table);
						node->children[0] = memo.CopyRepresentativePlan(child);
						auto binding = node->children[0]->GetColumnBindings().at(0);
						node->expressions[0] = make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, binding);
						return memo.InsertLogicalPlan(std::move(node));
					};
					vector<pair<GroupId, GroupId>> pairs;
					for (idx_t i = 0; i < levels * width; i++) {
						auto a = parent(i < width ? left : pairs[i - width].first, 10 + i);
						auto b = parent(i < width ? right : pairs[i - width].second, 10 + i);
						if (memo.ResolveGroup(a) == memo.ResolveGroup(b)) {
							return 1;
						}
						pairs.emplace_back(a, b);
					}
					auto &calls = profile.counters[static_cast<idx_t>(MemoProfileKind::HASH)].calls;
					const auto before = calls;
					auto start = std::chrono::steady_clock::now();
					memo.MergeGroups(left, right);
					auto elapsed = std::chrono::steady_clock::now() - start;
					auto hashes = calls - before;
					auto version = memo.GetVersion();
					for (idx_t i = 0; i < pairs.size(); i++) {
						auto owner = memo.ResolveGroup(pairs[i].first);
						if (owner != memo.ResolveGroup(pairs[i].second) ||
						    memo.GetLogicalGroupExpressions(owner).size() != 1 ||
						    memo.ResolveGroup(parent(i < width ? left : pairs[i - width].first, 10 + i)) != owner) {
							return 2;
						}
					}
					if (memo.GetVersion() != version) {
						return 3;
					}
					std::cout << sparse << '\t' << levels << '\t' << width << '\t' << repeat << '\t' << hashes << '\t'
					          << std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() << '\n';
				}
			}
		}
	}
}
