#pragma once

#include "duckdb/common/deque.hpp"
#include "duckdb/common/typed_index.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/vector.hpp"

#include <array>
#include <functional>

namespace duckdb {

class ClientContext;

enum class SearchWork : uint8_t { MATCH, GENERATE, INSERT, CONTEXT, DEPENDENCY, SCHEDULE, COUNT };

class SearchBudget {
public:
	SearchBudget(ClientContext &context, idx_t optional_limit);
	SearchBudget(const SearchBudget &) = delete;
	SearchBudget &operator=(const SearchBudget &) = delete;
	SearchBudget(SearchBudget &&) = delete;
	SearchBudget &operator=(SearchBudget &&) = delete;
	bool TryConsumeWork(SearchWork kind);
	void RecordMandatoryWork();
	void CheckInterrupt() const;
	idx_t GetConsumedWork() const;
	idx_t GetConsumedWork(SearchWork kind) const;
	idx_t GetMandatoryWorkCount() const;
	bool IsExhausted() const;

private:
	ClientContext &context;
	idx_t optional_limit;
	idx_t used = 0;
	idx_t mandatory_used = 0;
	bool exhausted = false;
	std::array<idx_t, static_cast<idx_t>(SearchWork::COUNT)> work = {};
};

enum class SearchTaskType : uint8_t {
	EXPLORE,
	IMPLEMENT,
	OPTIMIZE,
	ENFORCE,
	EXTRACT,
	EXPLORE_GROUP,
	EXPLORE_EXPRESSION,
	TRANSFORM,
	IMPLEMENT_GROUP,
	IMPLEMENT_EXPRESSION,
	IMPLEMENT_TRANSFORM,
	MAIN
};
enum class SchedulerResult : uint8_t { COMPLETED, BUDGET_EXHAUSTED };

enum class SearchJobResult : uint8_t { YIELD, COMPLETED };

struct SearchTaskId : public TypedIndex<SearchTaskId> {
	using TypedIndex::TypedIndex;
};

class SearchJob {
public:
	virtual ~SearchJob() = default;
	SearchJob(const SearchJob &) = delete;
	SearchJob &operator=(const SearchJob &) = delete;
	SearchJob(SearchJob &&) = delete;
	SearchJob &operator=(SearchJob &&) = delete;
	//! Preserve the job's state while yielding to dependencies or the shared budget.
	virtual SearchJobResult Execute() = 0;

protected:
	SearchJob() = default;
	SearchTaskId GetTaskId() const {
		return task;
	}

private:
	friend class SearchScheduler;
	SearchTaskId task;
};

struct SearchTaskKey {
	SearchTaskType type;
	idx_t object;
	idx_t request;
	idx_t revision;

	bool operator==(const SearchTaskKey &other) const;
};

struct SearchTaskKeyHash {
	idx_t operator()(const SearchTaskKey &key) const;
};

class SearchScheduler {
public:
	explicit SearchScheduler(SearchBudget &budget, idx_t maximum_tasks = 100000);
	~SearchScheduler();
	SearchScheduler(const SearchScheduler &) = delete;
	SearchScheduler &operator=(const SearchScheduler &) = delete;
	SearchScheduler(SearchScheduler &&) = delete;
	SearchScheduler &operator=(SearchScheduler &&) = delete;
	//! Own the action until completion; retain only its identity for subsequent waiters.
	SearchTaskId ScheduleJob(SearchTaskKey key, unique_ptr<SearchJob> job);
	//! A callback returns false to yield or wait for newly registered dependencies.
	SearchTaskId ScheduleTask(SearchTaskKey key, std::function<bool()> callback);
	//! False means dependency validation exhausted the budget without registering the edge.
	bool AddDependency(SearchTaskId parent, SearchTaskId dependency);
	SchedulerResult ExecuteTasks();

private:
	struct Task;
	enum class DependencyCheck : uint8_t { ACYCLIC, CYCLE, BUDGET_EXHAUSTED };
	Task &GetTask(SearchTaskId id);
	void EnqueueReadyTask(SearchTaskId id);
	DependencyCheck CheckDependencyCycle(SearchTaskId from, SearchTaskId target);

private:
	SearchBudget &budget;
	idx_t maximum_tasks;
	idx_t completed = 0;
	bool failed = false;
	bool running = false;
	vector<unique_ptr<Task>> tasks;
	unordered_map<SearchTaskKey, SearchTaskId, SearchTaskKeyHash> task_index;
	deque<SearchTaskId> ready;
};

} // namespace duckdb
