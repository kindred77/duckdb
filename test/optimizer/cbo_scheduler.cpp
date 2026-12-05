#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/optimizer/cbo/search_scheduler.hpp"

#include <type_traits>

using namespace duckdb;

static_assert(!std::is_copy_constructible<SearchBudget>::value && !std::is_copy_assignable<SearchBudget>::value,
              "Copying a query budget must not duplicate its remaining work allowance");
static_assert(!std::is_move_constructible<SearchBudget>::value && !std::is_move_assignable<SearchBudget>::value,
              "Moving a query budget must not invalidate scheduler references");
static_assert(!std::is_copy_constructible<SearchScheduler>::value && !std::is_copy_assignable<SearchScheduler>::value,
              "Copying a scheduler must not duplicate query tasks");
static_assert(!std::is_move_constructible<SearchScheduler>::value && !std::is_move_assignable<SearchScheduler>::value,
              "Moving a scheduler must not invalidate callback captures");

TEST_CASE("CBO search shares an exact optional budget across work kinds", "[cbo][cbo_scheduler]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 2);
	REQUIRE(budget.TryConsumeWork(SearchWork::MATCH));
	REQUIRE(budget.TryConsumeWork(SearchWork::GENERATE));
	REQUIRE_FALSE(budget.TryConsumeWork(SearchWork::INSERT));
	REQUIRE(budget.GetConsumedWork() == 2);
	REQUIRE(budget.GetConsumedWork(SearchWork::MATCH) == 1);
	REQUIRE(budget.GetConsumedWork(SearchWork::GENERATE) == 1);
	REQUIRE(budget.GetConsumedWork(SearchWork::INSERT) == 0);
	budget.RecordMandatoryWork();
	budget.RecordMandatoryWork();
	REQUIRE(budget.GetMandatoryWorkCount() == 2);
	REQUIRE(budget.GetConsumedWork() == 2);
	REQUIRE_FALSE(budget.TryConsumeWork(SearchWork::CONTEXT));
}

TEST_CASE("CBO scheduler completes dependencies before their parent", "[cbo][cbo_scheduler]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 20);
	SearchScheduler scheduler(budget);
	vector<int32_t> order;
	auto parent = scheduler.ScheduleTask({SearchTaskType::EXPLORE, 0, 0, 0}, [&]() {
		order.push_back(3);
		return true;
	});
	auto first = scheduler.ScheduleTask({SearchTaskType::EXPLORE, 1, 0, 0}, [&]() {
		order.push_back(1);
		return true;
	});
	auto second = scheduler.ScheduleTask({SearchTaskType::IMPLEMENT, 2, 0, 0}, [&]() {
		order.push_back(2);
		return true;
	});
	scheduler.AddDependency(parent, first);
	scheduler.AddDependency(parent, first);
	scheduler.AddDependency(parent, second);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(order == vector<int32_t> {1, 2, 3});
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(order.size() == 3);
}

TEST_CASE("CBO scheduler coalesces work and revisits new revisions", "[cbo][cbo_scheduler]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 10);
	SearchScheduler scheduler(budget);
	idx_t calls = 0;
	auto task = scheduler.ScheduleTask({SearchTaskType::EXPLORE, 7, 2, 0}, [&]() {
		calls++;
		return true;
	});
	REQUIRE(scheduler.ScheduleTask({SearchTaskType::EXPLORE, 7, 2, 0}, [&]() {
		calls += 100;
		return true;
	}) == task);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(calls == 1);
	REQUIRE(scheduler.ScheduleTask({SearchTaskType::EXPLORE, 7, 2, 1}, [&]() {
		calls++;
		return true;
	}) != task);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(calls == 2);
}

TEST_CASE("CBO scheduler wakes a suspended task after late child insertion", "[cbo][cbo_scheduler]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 10);
	SearchScheduler scheduler(budget);
	vector<int32_t> order;
	bool expanded = false;
	SearchTaskId parent;
	parent = scheduler.ScheduleTask({SearchTaskType::OPTIMIZE, 0, 0, 0}, [&]() {
		if (!expanded) {
			expanded = true;
			auto child = scheduler.ScheduleTask({SearchTaskType::OPTIMIZE, 1, 0, 0}, [&]() {
				order.push_back(1);
				return true;
			});
			scheduler.AddDependency(parent, child);
			return false;
		}
		order.push_back(2);
		return true;
	});
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(order == vector<int32_t> {1, 2});
	REQUIRE(budget.GetConsumedWork(SearchWork::SCHEDULE) == 3);
}

TEST_CASE("CBO scheduler rejects dependency cycles without damaging queued work", "[cbo][cbo_scheduler]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 10);
	SearchScheduler scheduler(budget);
	vector<int32_t> order;
	auto a = scheduler.ScheduleTask({SearchTaskType::EXPLORE, 0, 0, 0}, [&]() {
		order.push_back(2);
		return true;
	});
	auto b = scheduler.ScheduleTask({SearchTaskType::EXPLORE, 1, 0, 0}, [&]() {
		order.push_back(1);
		return true;
	});
	scheduler.AddDependency(a, b);
	REQUIRE_THROWS_WITH(scheduler.AddDependency(b, a), Catch::Contains("dependency would create a cycle"));
	REQUIRE_THROWS_WITH(scheduler.AddDependency(a, a), Catch::Contains("dependency would create a cycle"));
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(order == vector<int32_t> {1, 2});
}

TEST_CASE("CBO scheduler bounds yielding tasks and does not reset the budget", "[cbo][cbo_scheduler]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 3);
	SearchScheduler scheduler(budget);
	idx_t calls = 0;
	scheduler.ScheduleTask({SearchTaskType::EXPLORE, 0, 0, 0}, [&]() {
		calls++;
		return false;
	});
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
	REQUIRE(calls == 3);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
	REQUIRE(calls == 3);
}

TEST_CASE("CBO search propagates interruption even with no optional budget", "[cbo][cbo_scheduler]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 0);
	SearchScheduler scheduler(budget);
	bool called = false;
	scheduler.ScheduleTask({SearchTaskType::EXPLORE, 0, 0, 0}, [&]() {
		called = true;
		return true;
	});
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
	con.Interrupt();
	REQUIRE_THROWS_WITH(budget.TryConsumeWork(SearchWork::MATCH), Catch::Contains("Interrupted!"));
	REQUIRE_THROWS_WITH(budget.RecordMandatoryWork(), Catch::Contains("Interrupted!"));
	REQUIRE_THROWS_WITH(scheduler.ExecuteTasks(), Catch::Contains("Interrupted!"));
	REQUIRE_FALSE(called);
}

TEST_CASE("CBO scheduler propagates internal errors instead of reporting budget exhaustion", "[cbo][cbo_scheduler]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 10);
	SearchScheduler scheduler(budget);
	scheduler.ScheduleTask({SearchTaskType::EXPLORE, 0, 0, 0},
	                       [&]() -> bool { throw InternalException("CBO scheduler test failure"); });
	REQUIRE_THROWS_WITH(scheduler.ExecuteTasks(), Catch::Contains("CBO scheduler test failure"));
	REQUIRE_THROWS_WITH(scheduler.ExecuteTasks(), Catch::Contains("Cannot resume a failed"));
}

TEST_CASE("CBO scheduler bounds task allocation while retaining deduplication", "[cbo][cbo_scheduler]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 10);
	SearchScheduler scheduler(budget, 1);
	idx_t calls = 0;
	auto callback = [&]() {
		calls++;
		return true;
	};
	auto first = scheduler.ScheduleTask({SearchTaskType::EXPLORE, 0, 0, 0}, callback);
	REQUIRE(scheduler.ScheduleTask({SearchTaskType::EXPLORE, 0, 0, 0}, callback) == first);
	REQUIRE_THROWS_WITH(scheduler.ScheduleTask({SearchTaskType::EXPLORE, 1, 0, 0}, callback),
	                    Catch::Contains("CBO task limit exceeded"));
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(calls == 1);
}

TEST_CASE("CBO dependency traversal consumes the shared search budget", "[cbo][cbo_scheduler]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 1);
	SearchScheduler scheduler(budget);
	bool called = false;
	auto callback = [&]() {
		called = true;
		return true;
	};
	auto parent = scheduler.ScheduleTask({SearchTaskType::EXPLORE, 0, 0, 0}, callback);
	auto child = scheduler.ScheduleTask({SearchTaskType::EXPLORE, 1, 0, 0}, callback);
	REQUIRE(scheduler.AddDependency(parent, child));
	REQUIRE(budget.GetConsumedWork() == 1);
	REQUIRE(budget.GetConsumedWork(SearchWork::DEPENDENCY) == 1);
	REQUIRE_FALSE(scheduler.AddDependency(child, parent));
	REQUIRE_FALSE(scheduler.AddDependency(child, parent));
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
	REQUIRE_FALSE(called);
}
