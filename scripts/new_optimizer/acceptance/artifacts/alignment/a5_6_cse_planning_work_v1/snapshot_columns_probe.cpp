#include "duckdb.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/optimizer/cbo/search/search_scheduler.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"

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
	SearchBudget budget(*connection.context, 1000000);
	for (bool with_metadata : {false, true}) {
		for (idx_t width : {1, 17, 65}) {
			NativeStatisticsView view;
			view.columns.reserve(width);
			view.relation.columns.reserve(width);
			for (idx_t i = 0; i < width; i++) {
				view.columns.push_back({LogicalType::INTEGER, optional_idx(i + 1), nullptr});
				view.relation.columns.emplace_back(ColumnBinding(TableIndex(1), ProjectionIndex(i)),
				                                   DistinctCount(1, DistinctCountSource::EXACT),
				                                   DistinctCount(1, DistinctCountSource::EXACT), "k");
				if (with_metadata) {
					auto metadata = make_shared_ptr<BaseStatistics>(BaseStatistics::FromConstant(Value::BIGINT(i)));
					view.columns.back().type = LogicalType::BIGINT;
					view.columns.back().statistics = metadata;
					view.relation.columns.back().base_stats = metadata;
				}
			}
			AllocationCount freeze;
			tracking = &freeze;
			NativeStatisticsSnapshot snapshot({1, 2, 3, 4, 5}, GroupId(0), view, budget, GroupPropertyVersion {1, 1},
			                                  {});
			tracking = nullptr;
			AllocationCount copy;
			tracking = &copy;
			auto output = snapshot.CopyStatistics(budget);
			tracking = nullptr;
			for (idx_t i = 0; i < width; i++) {
				if (output.columns[i].type != view.columns[i].type ||
				    output.columns[i].distinct_count != view.columns[i].distinct_count ||
				    output.relation.columns[i].binding != view.relation.columns[i].binding) {
					return 1;
				}
			}
			std::cout << with_metadata << '\t' << width << '\t' << freeze.count << '\t' << freeze.bytes << '\t'
			          << copy.count << '\t' << copy.bytes << '\n';
		}
	}
}
