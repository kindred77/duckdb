#include "duckdb.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/optimizer/cbo/search/search_scheduler.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"

#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <new>

using namespace duckdb;

struct AllocationCount {
	idx_t count = 0;
	idx_t bytes = 0;
};

static thread_local AllocationCount *tracking = nullptr;

void *operator new(std::size_t bytes) {
	if (tracking) {
		tracking->count++;
		tracking->bytes += bytes;
	}
	if (void *memory = std::malloc(bytes ? bytes : 1)) {
		return memory;
	}
	throw std::bad_alloc();
}

void operator delete(void *memory) noexcept {
	std::free(memory);
}

void operator delete(void *memory, std::size_t) noexcept {
	std::free(memory);
}

int main() {
	DuckDB database(nullptr);
	Connection connection(database);
	connection.BeginTransaction();
	for (idx_t width : {8, 32, 256, 1024}) {
		for (idx_t count : {idx_t(1), width, width * 2}) {
			Memo memo;
			vector<unique_ptr<Expression>> values;
			for (idx_t i = 0; i < width; i++) {
				values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(NumericCast<int32_t>(i))));
			}
			auto source = make_uniq<LogicalProjection>(TableIndex(1), std::move(values));
			source->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
			vector<unique_ptr<Expression>> outputs;
			for (idx_t i = 0; i < count; i++) {
				auto binding = ColumnBinding(TableIndex(1), ProjectionIndex(width - 1 - i % width));
				outputs.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, binding));
			}
			auto plan = make_uniq<LogicalProjection>(TableIndex(2), std::move(outputs));
			plan->children.push_back(std::move(source));
			plan->ResolveOperatorTypes();
			auto root = memo.InsertLogicalPlan(std::move(plan));
			auto expression = memo.GetRepresentativeExpressionId(root);
			SearchBudget budget(*connection.context, 100000000);
			NativeStatisticsProvider provider(*connection.context, memo, budget);
			auto input = provider.GetGroupStatisticsSnapshot(memo.GetChildGroups(expression)[0]);
			vector<shared_ptr<const NativeStatisticsSnapshot>> inputs {input};
			vector<int64_t> samples;
			AllocationCount allocations;
			idx_t work = 0;
			for (idx_t repeat = 0; repeat < 32; repeat++) {
				auto before = budget.GetMandatoryWorkCount();
				allocations = {};
				auto start = std::chrono::steady_clock::now();
				tracking = &allocations;
				auto result = provider.GetPlanStatistics(expression, inputs);
				tracking = nullptr;
				auto end = std::chrono::steady_clock::now();
				work = budget.GetMandatoryWorkCount() - before;
				if (result.columns.size() != count || !result.columns[0].statistics) {
					return 1;
				}
				if (repeat) {
					samples.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
				}
			}
			std::sort(samples.begin(), samples.end());
			std::cout << width << '\t' << count << '\t' << work << '\t' << allocations.count << '\t'
			          << allocations.bytes << '\t' << samples[samples.size() / 2] << '\n';
		}
	}
	connection.Rollback();
}
