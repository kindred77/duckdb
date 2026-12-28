#include "cbo_test_helpers.hpp"
#include "catch.hpp"
#include "test_helpers.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/optimizer/cbo/search/search_scheduler.hpp"

#include <type_traits>
#include <chrono>
#include <thread>

using namespace duckdb;

static_assert(!std::is_copy_constructible<SearchBudget>::value && !std::is_copy_assignable<SearchBudget>::value,
              "Copying a query budget must not duplicate its remaining work allowance");
static_assert(!std::is_move_constructible<SearchBudget>::value && !std::is_move_assignable<SearchBudget>::value,
              "Moving a query budget must not invalidate scheduler references");
static_assert(!std::is_copy_constructible<SearchScheduler>::value && !std::is_copy_assignable<SearchScheduler>::value,
              "Copying a scheduler must not duplicate query tasks");
static_assert(!std::is_move_constructible<SearchScheduler>::value && !std::is_move_assignable<SearchScheduler>::value,
              "Moving a scheduler must not invalidate callback captures");

namespace {
struct SearchJobLifetime {
	explicit SearchJobLifetime(idx_t &destroyed) : destroyed(destroyed) {
	}
	~SearchJobLifetime() {
		destroyed++;
	}
	idx_t &destroyed;
};

class DependencySearchJob final : public SearchJob {
public:
	DependencySearchJob(SearchScheduler &scheduler, SearchTaskId &id, vector<idx_t> &order, idx_t &destroyed)
	    : scheduler(scheduler), id(id), order(order), destroyed(destroyed) {
	}
	~DependencySearchJob() override {
		destroyed++;
	}
	SearchJobResult Execute() override {
		if (!waiting) {
			waiting = true;
			auto child = ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 1, 0, 0}, [&]() {
				order.push_back(1);
				return true;
			});
			if (!scheduler.AddDependency(id, child)) {
				return SearchJobResult::YIELD;
			}
			return SearchJobResult::YIELD;
		}
		order.push_back(2);
		return SearchJobResult::COMPLETED;
	}

private:
	SearchScheduler &scheduler;
	SearchTaskId &id;
	vector<idx_t> &order;
	idx_t &destroyed;
	bool waiting = false;
};
} // namespace

TEST_CASE("CBO typed job retains its state while waiting and releases ownership once", "[cbo][cbo_job_lifetime]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 20);
	SearchTaskId parent;
	vector<idx_t> order;
	idx_t destroyed = 0;
	SearchScheduler scheduler(budget);
	parent = scheduler.ScheduleJob({SearchTaskType::OPTIMIZE, 0, 0, 0},
	                               make_uniq<DependencySearchJob>(scheduler, parent, order, destroyed));
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(order == vector<idx_t> {1, 2});
	REQUIRE(destroyed == 1);
	auto duplicate = scheduler.ScheduleJob({SearchTaskType::OPTIMIZE, 0, 0, 0},
	                                       make_uniq<DependencySearchJob>(scheduler, parent, order, destroyed));
	REQUIRE(duplicate == parent);
	REQUIRE(destroyed == 2);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(order == vector<idx_t> {1, 2});
	REQUIRE(destroyed == 2);
}

TEST_CASE("CBO scheduler releases completed job resources before waking parents", "[cbo][cbo_job_lifetime]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 20);
	idx_t destroyed = 0;
	idx_t observed = 0;
	SearchScheduler scheduler(budget);
	auto resource = make_shared_ptr<SearchJobLifetime>(destroyed);
	auto child = ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 0, 0, 0}, [resource]() { return true; });
	resource.reset();
	auto parent = ScheduleTaskForTest(scheduler, {SearchTaskType::IMPLEMENT, 0, 0, 0}, [&]() {
		observed = destroyed;
		return true;
	});
	REQUIRE(scheduler.AddDependency(parent, child));
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(observed == 1);
	REQUIRE(destroyed == 1);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(destroyed == 1);
}

TEST_CASE("CBO scheduler releases all job resources after execution failure", "[cbo][cbo_job_lifetime]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 20);
	idx_t destroyed = 0;
	SearchScheduler scheduler(budget);
	auto resource = make_shared_ptr<SearchJobLifetime>(destroyed);
	ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 0, 0, 0},
	                    [resource]() -> bool { throw InvalidInputException("job action failed"); });
	ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 1, 0, 0}, [resource]() { return true; });
	resource.reset();
	REQUIRE_THROWS_WITH(scheduler.ExecuteTasks(), Catch::Contains("job action failed"));
	REQUIRE(destroyed == 1);
	REQUIRE_THROWS_WITH(scheduler.ExecuteTasks(), Catch::Contains("failed"));
	REQUIRE(destroyed == 1);
}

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
	auto parent = ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 0, 0, 0}, [&]() {
		order.push_back(3);
		return true;
	});
	auto first = ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 1, 0, 0}, [&]() {
		order.push_back(1);
		return true;
	});
	auto second = ScheduleTaskForTest(scheduler, {SearchTaskType::IMPLEMENT, 2, 0, 0}, [&]() {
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

TEST_CASE("CBO skips unobserved progress and honors later subscriptions", "[cbo][cbo_scheduler][cbo_late_observer]") {
	const bool refine = GENERATE(false, true);
	CAPTURE(refine);
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 100);
	SearchScheduler scheduler(budget);
	SearchTaskId child, observer;
	idx_t notifications = 0;
	idx_t updates = 0;
	bool finished = false;
	bool completed = false;
	child = ScheduleTaskForTest(scheduler, {SearchTaskType::OPTIMIZE, 1, 0, 0}, [&]() {
		idx_t next = 0;
		if (!notifications) {
			auto before = budget.GetConsumedWork(SearchWork::DEPENDENCY);
			REQUIRE(scheduler.NotifyProgress(child, next));
			CHECK(next == 0);
			CHECK(budget.GetConsumedWork(SearchWork::DEPENDENCY) == before);
		} else if (notifications <= 2) {
			{
				SearchBudget::WorkScope limit(budget, idx_t(1), SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				if (!scheduler.NotifyProgress(child, next)) {
					CHECK(limit.IsSearchStopped());
				}
			}
			REQUIRE(scheduler.NotifyProgress(child, next));
		} else {
			finished = true;
			return true;
		}
		notifications++;
		return false;
	});
	auto ordinary = ScheduleTaskForTest(scheduler, {SearchTaskType::OPTIMIZE, 2, 0, 0}, [&]() {
		CHECK(finished);
		completed = true;
		return true;
	});
	REQUIRE(scheduler.AddDependency(ordinary, child));
	observer = ScheduleTaskForTest(scheduler, {SearchTaskType::OPTIMIZE, 3, 0, 0}, [&]() {
		if (finished) {
			return true;
		}
		if (notifications > 1) {
			updates++;
			if (refine && updates == 1) {
				auto other =
				    ScheduleTaskForTest(scheduler, {SearchTaskType::REFINE_INPUT, 4, 0, 0}, [&]() { return finished; });
				REQUIRE(scheduler.AddDependency(observer, other));
				return false;
			}
		}
		REQUIRE(scheduler.AddDependency(observer, child, true));
		return false;
	});
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(completed);
	CHECK(updates == (refine ? 1 : 2));
}

TEST_CASE("CBO scheduler coalesces work and revisits new revisions", "[cbo][cbo_scheduler]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 10);
	SearchScheduler scheduler(budget);
	idx_t calls = 0;
	auto task = ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 7, 2, 0}, [&]() {
		calls++;
		return true;
	});
	REQUIRE(ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 7, 2, 0}, [&]() {
		        calls += 100;
		        return true;
	        }) == task);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(calls == 1);
	REQUIRE(ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 7, 2, 1}, [&]() {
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
	parent = ScheduleTaskForTest(scheduler, {SearchTaskType::OPTIMIZE, 0, 0, 0}, [&]() {
		if (!expanded) {
			expanded = true;
			auto child = ScheduleTaskForTest(scheduler, {SearchTaskType::OPTIMIZE, 1, 0, 0}, [&]() {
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
	auto a = ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 0, 0, 0}, [&]() {
		order.push_back(2);
		return true;
	});
	auto b = ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 1, 0, 0}, [&]() {
		order.push_back(1);
		return true;
	});
	scheduler.AddDependency(a, b);
	REQUIRE_THROWS_WITH(scheduler.AddDependency(b, a), Catch::Contains("dependency would create a cycle"));
	REQUIRE_THROWS_WITH(scheduler.AddDependency(a, a), Catch::Contains("dependency would create a cycle"));
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(order == vector<int32_t> {1, 2});
}

TEST_CASE("CBO deep dependency checks resume without losing a cycle", "[cbo][cbo_scheduler][cbo_deep_resume]") {
	const bool cycle = GENERATE(false, true);
	CAPTURE(cycle);
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 10000);
	SearchScheduler scheduler(budget);
	vector<SearchTaskId> chain;
	for (idx_t i = 0; i < 33; i++) {
		chain.push_back(ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, i, 0, 0}, [] { return true; }));
		if (i) {
			REQUIRE(scheduler.AddDependency(chain[i - 1], chain[i]));
		}
	}
	auto parent =
	    cycle ? chain.back() : ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 33, 0, 0}, [] { return true; });
	auto before = budget.GetConsumedWork(SearchWork::DEPENDENCY);
	for (idx_t i = 0; i < 8; i++) {
		SearchBudget::WorkScope scope(budget, 4, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE_FALSE(scheduler.AddDependency(parent, chain.front()));
		REQUIRE(scope.IsSearchStopped());
	}
	{
		SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		if (cycle) {
			REQUIRE_THROWS_WITH(scheduler.AddDependency(parent, chain.front()),
			                    Catch::Contains("dependency would create a cycle"));
		} else {
			REQUIRE(scheduler.AddDependency(parent, chain.front()));
		}
	}
	CHECK(budget.GetConsumedWork(SearchWork::DEPENDENCY) - before == chain.size());
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
}

TEST_CASE("CBO interrupted cycle checks observe new paths through visited tasks",
          "[cbo][cbo_scheduler][cbo_deep_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 100);
	SearchScheduler scheduler(budget);
	auto add = [&](idx_t id) {
		return ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, id, 0, 0}, [] { return true; });
	};
	auto parent = add(1);
	auto source = add(2);
	auto branch = add(3);
	REQUIRE(scheduler.AddDependency(source, branch));
	{
		SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE_FALSE(scheduler.AddDependency(parent, source));
	}
	auto bridge = add(4);
	REQUIRE(scheduler.AddDependency(source, bridge));
	REQUIRE(scheduler.AddDependency(bridge, parent));
	REQUIRE_THROWS_WITH(scheduler.AddDependency(parent, source), Catch::Contains("dependency would create a cycle"));
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
}

TEST_CASE("CBO scheduler bounds cycle checks at completed dependencies", "[cbo][cbo_scheduler]") {
	const bool indirect = GENERATE(false, true);
	CAPTURE(indirect);
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 10000);
	SearchScheduler scheduler(budget);
	const auto completed = ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 0, 0, 0}, [] { return true; });
	for (idx_t i = 1; i <= 64; i++) {
		const auto child = ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, i, 0, 0}, [] { return true; });
		REQUIRE(scheduler.AddDependency(completed, child));
	}
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	vector<idx_t> order;
	const auto parent = ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 65, 0, 0}, [&] {
		order.push_back(1);
		return true;
	});
	const auto child = ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 66, 0, 0}, [&] {
		order.push_back(0);
		return true;
	});
	REQUIRE(scheduler.AddDependency(parent, child));
	if (indirect) {
		REQUIRE(scheduler.AddDependency(parent, completed));
		SearchBudget::WorkScope scope(budget, 2, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE_THROWS_WITH(scheduler.AddDependency(child, parent), Catch::Contains("dependency would create a cycle"));
	} else {
		SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(scheduler.AddDependency(parent, completed));
	}
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(order == vector<idx_t> {0, 1});
}

TEST_CASE("CBO scheduler bounds yielding tasks and does not reset the budget", "[cbo][cbo_scheduler]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 3);
	SearchScheduler scheduler(budget);
	idx_t calls = 0;
	ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 0, 0, 0}, [&]() {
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
	ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 0, 0, 0}, [&]() {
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
	ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 0, 0, 0},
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
	auto first = ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 0, 0, 0}, callback);
	REQUIRE(ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 0, 0, 0}, callback) == first);
	REQUIRE_THROWS_WITH(ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 1, 0, 0}, callback),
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
	auto parent = ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 0, 0, 0}, callback);
	auto child = ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 1, 0, 0}, callback);
	REQUIRE(scheduler.AddDependency(parent, child));
	REQUIRE(budget.GetConsumedWork() == 1);
	REQUIRE(budget.GetConsumedWork(SearchWork::DEPENDENCY) == 1);
	REQUIRE_FALSE(scheduler.AddDependency(child, parent));
	REQUIRE_FALSE(scheduler.AddDependency(child, parent));
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
	REQUIRE_FALSE(called);
}

TEST_CASE("CBO a stage work scope stops search without consuming the remaining query allowance",
          "[cbo][cbo_scheduler][cbo_a55_stage_budget]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 5);
	{
		SearchBudget::WorkScope stage(budget, idx_t(2), SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(budget.TryConsumeWork(SearchWork::MATCH));
		{
			SearchBudget::WorkScope rule(budget, idx_t(0));
			bool owned = false;
			try {
				budget.TryConsumeWork(SearchWork::GENERATE);
			} catch (const SearchBudget::WorkLimitReached &stop) {
				owned = rule.OwnsLimit(stop);
			}
			CHECK(owned);
			CHECK_FALSE(budget.IsExhausted());
		}
		REQUIRE(budget.TryConsumeWork(SearchWork::GENERATE));
		CHECK(budget.GetRemainingWork() == 0);
		CHECK_FALSE(budget.TryConsumeWork(SearchWork::INSERT));
		CHECK(stage.IsSearchStopped());
		CHECK(budget.IsExhausted());
		CHECK(budget.GetConsumedWork() == 2);
	}
	CHECK_FALSE(budget.IsExhausted());
	CHECK(budget.GetRemainingWork() == 3);
	for (idx_t i = 0; i < 3; i++) {
		REQUIRE(budget.TryConsumeWork(SearchWork::INSERT));
	}
	CHECK_FALSE(budget.TryConsumeWork(SearchWork::MATCH));
	CHECK(budget.IsExhausted());
	CHECK(budget.GetConsumedWork() == 5);
	SearchBudget empty(*con.context, 0);
	SearchBudget::WorkScope stage(empty, idx_t(0), SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
	CHECK_FALSE(empty.TryConsumeWork(SearchWork::MATCH));
	CHECK(empty.IsExhausted());
	CHECK_FALSE(stage.IsSearchStopped());
}

TEST_CASE("CBO timed work scopes restore one shared counter and preserve rule-owned limits",
          "[cbo][cbo_scheduler][cbo_a55_stage_time]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 5);
	{
		SearchBudget::WorkScope timed(budget, idx_t(0), SearchBudget::WorkScope::LimitMode::STOP_SEARCH, idx_t(0));
		CHECK_FALSE(budget.TryConsumeWork(SearchWork::MATCH));
		CHECK(timed.IsSearchStopped());
		CHECK(timed.IsTimedOut());
		CHECK(budget.IsExhausted());
		CHECK(budget.GetRemainingWork() == 0);
		CHECK(budget.GetConsumedWork() == 0);
	}
	CHECK_FALSE(budget.IsExhausted());
	CHECK(budget.GetRemainingWork() == 5);
	{
		SearchBudget::WorkScope timed(budget, nullopt, SearchBudget::WorkScope::LimitMode::STOP_SEARCH, idx_t(1));
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
		CHECK_FALSE(budget.TryConsumeWork(SearchWork::GENERATE));
		CHECK(timed.IsTimedOut());
		CHECK(budget.GetRemainingWork() == 0);
	}
	CHECK_FALSE(budget.IsExhausted());
	CHECK(budget.GetRemainingWork() == 5);
	{
		SearchBudget::WorkScope timed(budget, idx_t(2), SearchBudget::WorkScope::LimitMode::STOP_SEARCH, idx_t(100000));
		{
			SearchBudget::WorkScope rule(budget, idx_t(0));
			bool owned = false;
			try {
				budget.TryConsumeWork(SearchWork::GENERATE);
			} catch (const SearchBudget::WorkLimitReached &stop) {
				owned = rule.OwnsLimit(stop);
			}
			CHECK(owned);
			CHECK_FALSE(budget.IsExhausted());
		}
		CHECK(budget.TryConsumeWork(SearchWork::MATCH));
		CHECK(budget.TryConsumeWork(SearchWork::INSERT));
		CHECK_FALSE(budget.TryConsumeWork(SearchWork::MATCH));
		CHECK(timed.IsSearchStopped());
		CHECK_FALSE(timed.IsTimedOut());
	}
	CHECK(budget.GetRemainingWork() == 3);
	CHECK_FALSE(budget.IsExhausted());
	CHECK_THROWS_MATCHES(
	    (SearchBudget::WorkScope(budget, nullopt, SearchBudget::WorkScope::LimitMode::THROW, idx_t(0))), std::exception,
	    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("search stop mode")));
	for (idx_t i = 0; i < 3; i++) {
		CHECK(budget.TryConsumeWork(SearchWork::MATCH));
	}
	CHECK_FALSE(budget.TryConsumeWork(SearchWork::MATCH));
	CHECK(budget.IsExhausted());
	CHECK(budget.GetConsumedWork() == 5);
	SearchBudget empty(*con.context, 0);
	SearchBudget::WorkScope timed(empty, nullopt, SearchBudget::WorkScope::LimitMode::STOP_SEARCH, idx_t(0));
	CHECK_FALSE(empty.TryConsumeWork(SearchWork::MATCH));
	CHECK_FALSE(timed.IsSearchStopped());
	CHECK_FALSE(timed.IsTimedOut());
	CHECK(empty.IsExhausted());
	SearchBudget large(*con.context, 1);
	{
		SearchBudget::WorkScope far(large, nullopt, SearchBudget::WorkScope::LimitMode::STOP_SEARCH,
		                            DConstants::INVALID_INDEX);
		CHECK(large.TryConsumeWork(SearchWork::MATCH));
		CHECK_FALSE(far.IsTimedOut());
	}
	Connection cancelled(db);
	SearchBudget interrupted(*cancelled.context, 1);
	SearchBudget::WorkScope expired(interrupted, nullopt, SearchBudget::WorkScope::LimitMode::STOP_SEARCH, idx_t(0));
	cancelled.Interrupt();
	CHECK_THROWS_MATCHES(interrupted.TryConsumeWork(SearchWork::MATCH), std::exception,
	                     ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
	CHECK_FALSE(expired.IsSearchStopped());
	CHECK(interrupted.GetConsumedWork() == 0);
}

TEST_CASE("CBO single-unit stops preserve the current dispatch until a voluntary yield",
          "[cbo][cbo_scheduler][cbo_dispatch_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 6);
	SearchScheduler scheduler(budget);
	idx_t completed = 0;
	idx_t calls = 0;
	ScheduleTaskForTest(scheduler, {SearchTaskType::OPTIMIZE, 0, 0, 0}, [&]() {
		calls++;
		while (completed < 4) {
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			completed++;
			if (completed == 2) {
				return false;
			}
		}
		return true;
	});
	for (idx_t i = 0; i < 6; i++) {
		auto before = budget.GetConsumedWork();
		auto previous = calls;
		{
			SearchBudget::WorkScope empty(budget, 0, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
			CHECK(calls == previous);
			CHECK(empty.IsSearchStopped());
		}
		SearchBudget::WorkScope slice(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		auto status = scheduler.ExecuteTasks();
		CHECK(budget.GetConsumedWork() == before + 1);
		CHECK(status == (i == 5 ? SchedulerResult::COMPLETED : SchedulerResult::BUDGET_EXHAUSTED));
	}
	CHECK(completed == 4);
	CHECK(budget.GetConsumedWork(SearchWork::SCHEDULE) == 2);
	CHECK(budget.GetConsumedWork(SearchWork::GENERATE) == 4);
}

TEST_CASE("CBO scheduler observes deadlines after a callback without repeating its effects",
          "[cbo][cbo_scheduler][cbo_callback_deadline]") {
	const auto parents = GENERATE(idx_t(0), idx_t(128));
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 2 * parents + 1);
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 256, &events);
	unique_ptr<SearchBudget::WorkScope> deadline;
	idx_t calls = 0;
	vector<idx_t> order;
	for (idx_t i = 0; i < parents; i++) {
		ScheduleTaskForTest(scheduler, {SearchTaskType::OPTIMIZE, i, 0, 0}, [&, i]() {
			order.push_back(i);
			return true;
		});
	}
	auto child = ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 0, 0, 0}, [&]() {
		calls++;
		// Set an expired deadline after dispatch, independent of machine speed.
		deadline = make_uniq<SearchBudget::WorkScope>(budget, nullopt, SearchBudget::WorkScope::LimitMode::STOP_SEARCH,
		                                              idx_t(0));
		return true;
	});
	for (idx_t i = 0; i < parents; i++) {
		REQUIRE(scheduler.AddDependency(SearchTaskId(i), child));
	}
	CHECK(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
	REQUIRE(deadline);
	CHECK(deadline->IsTimedOut());
	CHECK(calls == 1);
	CHECK(order.empty());
	CHECK(budget.GetConsumedWork() == parents + 1);
	CHECK(std::none_of(events.begin(), events.end(),
	                   [](const SearchEvent &event) { return event.type == SearchEventType::RESUMED; }));
	deadline.reset();
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(calls == 1);
	REQUIRE(order.size() == parents);
	for (idx_t i = 0; i < parents; i++) {
		CHECK(order[i] == i);
	}
	CHECK(budget.GetConsumedWork() == 2 * parents + 1);
}

TEST_CASE("CBO scheduler propagates interruption during the last callback",
          "[cbo][cbo_scheduler][cbo_callback_deadline]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 1);
	SearchScheduler scheduler(budget);
	ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, 0, 0, 0}, [&]() {
		con.Interrupt();
		return true;
	});
	REQUIRE_THROWS_WITH(scheduler.ExecuteTasks(), Catch::Contains("Interrupted!"));
	CHECK(budget.GetConsumedWork() == 1);
}

TEST_CASE("CBO cycle checks resume at each edge of a wide shared dependency graph",
          "[cbo][cbo_scheduler][cbo_edge_resume]") {
	const auto cycle = GENERATE(false, true);
	const auto allowance = GENERATE(idx_t(1), idx_t(7), idx_t(1000));
	CAPTURE(cycle, allowance);
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 10000);
	SearchScheduler scheduler(budget);
	vector<idx_t> order;
	auto task = [&](idx_t id) {
		return ScheduleTaskForTest(scheduler, {SearchTaskType::EXPLORE, id, 0, 0}, [&, id]() {
			order.push_back(id);
			return true;
		});
	};
	auto root = task(0);
	auto leaf = task(1);
	auto target = task(2);
	const idx_t width = 64;
	vector<SearchTaskId> branches;
	for (idx_t i = 0; i < width; i++) {
		auto branch = task(3 + i);
		branches.push_back(branch);
		REQUIRE(scheduler.AddDependency(root, branch));
		REQUIRE(scheduler.AddDependency(branch, leaf));
		if (cycle && i + 1 == width) {
			REQUIRE(scheduler.AddDependency(branch, target));
		}
	}
	auto start = budget.GetConsumedWork(SearchWork::DEPENDENCY);
	for (auto branch : branches) {
		REQUIRE(scheduler.AddDependency(root, branch));
	}
	CHECK(budget.GetConsumedWork(SearchWork::DEPENDENCY) == start);
	const idx_t work = 1 + width * 2 + (cycle ? 1 : 0);
	for (idx_t used = 0; used < work; used += allowance) {
		SearchBudget::WorkScope slice(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		if (used + allowance < work) {
			REQUIRE_FALSE(scheduler.AddDependency(target, root));
			REQUIRE(slice.IsSearchStopped());
		} else if (cycle) {
			REQUIRE_THROWS_WITH(scheduler.AddDependency(target, root),
			                    Catch::Contains("dependency would create a cycle"));
		} else {
			REQUIRE(scheduler.AddDependency(target, root));
			REQUIRE(scheduler.AddDependency(target, root));
		}
		CHECK(budget.GetConsumedWork(SearchWork::DEPENDENCY) - start == MinValue(work, used + allowance));
	}
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(order.size() == width + 3);
	CHECK(order.back() == (cycle ? 0 : 2));
}

TEST_CASE("CBO child dispatch charges and publishes one fresh job per edge without replaying the parent",
          "[cbo][cbo_scheduler][cbo_child_dispatch]") {
	DuckDB db(nullptr);
	Connection con(db);
	const idx_t width = 64;
	SearchBudget budget(*con.context, 2 * width + 2);
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, width + 1, &events);
	vector<idx_t> order;
	SearchTaskId parent;
	idx_t calls = 0;
	idx_t created = 0;
	class Child final : public SearchJob {
	public:
		Child(vector<idx_t> &order, idx_t index) : order(order), index(index) {
		}
		SearchJobResult Execute() override {
			order.push_back(index);
			return SearchJobResult::COMPLETED;
		}

	private:
		vector<idx_t> &order;
		idx_t index;
	};
	parent = ScheduleTaskForTest(scheduler, {SearchTaskType::OPTIMIZE, 0, 0, 0}, [&]() {
		calls++;
		if (!order.empty()) {
			return true;
		}
		scheduler.ScheduleChildren(parent, width, [&](idx_t i) {
			CHECK(created == i);
			created++;
			return pair<SearchTaskKey, unique_ptr<SearchJob>>(
			    SearchTaskKey {SearchTaskType::OPTIMIZE_EXPRESSION, i, 0, 0}, make_uniq<Child>(order, i));
		});
		return false;
	});
	for (idx_t i = 0; i <= width; i++) {
		SearchBudget::WorkScope slice(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
		REQUIRE(calls == 1);
		REQUIRE(order.empty());
		REQUIRE(created == i);
		REQUIRE(budget.GetConsumedWork(SearchWork::DEPENDENCY) == i);
		REQUIRE(std::count_if(events.begin(), events.end(), [](const SearchEvent &event) {
			        return event.type == SearchEventType::CREATED;
		        }) == i + 1);
	}
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(calls == 2);
	REQUIRE(order.size() == width);
	for (idx_t i = 0; i < width; i++) {
		CHECK(order[i] == i);
	}
	CHECK(budget.GetConsumedWork() == 2 * width + 2);
}
