#pragma once

#include "duckdb/common/deque.hpp"
#include "duckdb/common/time_point.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/pair.hpp"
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
	class WorkScope;
	struct WorkLimitReached {
		const WorkScope &scope;
	};

	SearchBudget(ClientContext &context, idx_t optional_limit);
	SearchBudget(const SearchBudget &) = delete;
	SearchBudget &operator=(const SearchBudget &) = delete;
	SearchBudget(SearchBudget &&) = delete;
	SearchBudget &operator=(SearchBudget &&) = delete;
	bool TryConsumeWork(SearchWork kind);
	void RecordMandatoryWork();
	void CheckInterrupt() const;
	//! Poll cancellation and stage deadlines without charging already dispatched work.
	bool DeadlineReached();
	idx_t GetConsumedWork() const;
	idx_t GetRemainingWork() const;
	idx_t GetConsumedWork(SearchWork kind) const;
	idx_t GetMandatoryWorkCount() const;
	bool IsExhausted() const;
	bool HasLocalLimit() const;
	//! A throwing limit can finish a rule with an incomplete set of bindings.
	bool HasThrowingWorkLimit() const;

private:
	ClientContext &context;
	idx_t optional_limit;
	idx_t used = 0;
	idx_t mandatory_used = 0;
	bool exhausted = false;
	optional_ptr<WorkScope> work_scope;
	std::array<idx_t, static_cast<idx_t>(SearchWork::COUNT)> work = {};
};

//! A local stop reads the query's shared work counter without exhausting or resetting it.
class SearchBudget::WorkScope {
public:
	enum class LimitMode : uint8_t { THROW, STOP_SEARCH };
	WorkScope(SearchBudget &budget, optional<idx_t> limit, LimitMode mode = LimitMode::THROW,
	          optional<idx_t> time_limit_ms = nullopt);
	~WorkScope();
	WorkScope(const WorkScope &) = delete;
	WorkScope &operator=(const WorkScope &) = delete;
	WorkScope(WorkScope &&) = delete;
	WorkScope &operator=(WorkScope &&) = delete;
	bool OwnsLimit(const WorkLimitReached &stop) const;
	bool IsSearchStopped() const;
	bool IsTimedOut() const;

private:
	friend class SearchBudget;
	bool DeadlineReached();
	SearchBudget &budget;
	optional<idx_t> limit;
	LimitMode mode;
	enum class StopReason : uint8_t { NONE, WORK_LIMIT, TIME_LIMIT };
	StopReason stop_reason = StopReason::NONE;
	optional<idx_t> time_limit_ms;
	TimePoint start_time;
	idx_t start;
	optional_ptr<WorkScope> previous;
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
	MAIN,
	OPTIMIZE_EXPRESSION,
	REFINE_INPUT
};
enum class SchedulerResult : uint8_t { COMPLETED, BUDGET_EXHAUSTED };

struct ImplementationCounters {
	idx_t rules = 0;
	idx_t members = 0;
	idx_t outputs = 0;
	idx_t peak_batch = 0;
	idx_t peak_groups = 0;
};

struct SearchTaskProfile {
	ImplementationCounters seeds, implementations;
	static constexpr idx_t TYPE_COUNT = static_cast<idx_t>(SearchTaskType::REFINE_INPUT) + 1;
	std::array<idx_t, TYPE_COUNT> calls {};
	std::array<idx_t, TYPE_COUNT> elapsed_ns {};
	vector<idx_t> transform_calls;
	vector<idx_t> transform_elapsed_ns;
};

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
	//! An interrupted dependency list may finish scheduling before its first child runs.
	virtual bool CanResumeScheduling() const {
		return false;
	}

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

enum class SearchEventType : uint8_t { CREATED, STARTED, WAITING, RESUMED, YIELDED, COMPLETED, STATE };

struct SearchEvent {
	SearchEventType type;
	SearchTaskId task;
	SearchTaskKey key;
	SearchTaskId dependency;
	idx_t stage = 0;
	idx_t state = 0;
};

class SearchScheduler {
public:
	explicit SearchScheduler(SearchBudget &budget, idx_t maximum_tasks = 100000,
	                         optional_ptr<vector<SearchEvent>> events = nullptr, idx_t stage = 0,
	                         optional_ptr<SearchTaskProfile> profile = nullptr);
	~SearchScheduler();
	SearchScheduler(const SearchScheduler &) = delete;
	SearchScheduler &operator=(const SearchScheduler &) = delete;
	SearchScheduler(SearchScheduler &&) = delete;
	SearchScheduler &operator=(SearchScheduler &&) = delete;
	//! Own the action until completion; retain only its identity for subsequent waiters.
	SearchTaskId ScheduleJob(SearchTaskKey key, unique_ptr<SearchJob> job,
	                         optional<SearchTaskKey> pending_key = nullopt);
	//! Yield after registering a batch. The scheduler creates each fresh child after charging its edge.
	using ChildFactory = std::function<pair<SearchTaskKey, unique_ptr<SearchJob>>(idx_t)>;
	void ScheduleChildren(SearchTaskId parent, idx_t count, ChildFactory create);
	//! Stop sharing a pending job when its original dependencies change.
	void ReleasePendingJob(SearchTaskId task);
	//! False means dependency validation exhausted the budget without registering the edge.
	bool AddDependency(SearchTaskId parent, SearchTaskId dependency);
	//! Suspend until the sole outstanding dependency improves or finishes. The edge stays live until completion.
	void AwaitProgress(SearchTaskId parent);
	//! Resume interested waiters, charging each visit once across budget stops.
	bool NotifyProgress(SearchTaskId dependency, idx_t &next);
	SchedulerResult ExecuteTasks();
	void RecordState(SearchTaskId task, idx_t state);

private:
	struct Task;
	struct DependencyTraversal;
	struct ChildBatch;
	void RecordEvent(SearchEventType type, SearchTaskId task, SearchTaskId dependency = SearchTaskId(),
	                 idx_t state = 0);
	enum class DependencyCheck : uint8_t { ACYCLIC, CYCLE, BUDGET_EXHAUSTED };
	Task &GetTask(SearchTaskId id);
	void EnqueueReadyTask(SearchTaskId id, bool progress = false);
	void LinkDependency(SearchTaskId parent, SearchTaskId dependency);
	DependencyCheck CheckDependencyCycle(SearchTaskId from, SearchTaskId target);

private:
	SearchBudget &budget;
	optional_ptr<vector<SearchEvent>> events;
	optional_ptr<SearchTaskProfile> profile;
	idx_t stage;
	idx_t maximum_tasks;
	idx_t completed = 0;
	idx_t next_waiter = 0;
	bool failed = false;
	bool running = false;
	vector<unique_ptr<Task>> tasks;
	unordered_map<SearchTaskKey, SearchTaskId, SearchTaskKeyHash> task_index;
	unordered_map<SearchTaskKey, SearchTaskId, SearchTaskKeyHash> pending_job_index;
	deque<SearchTaskId> ready;
	unique_ptr<DependencyTraversal> traversal;
	unique_ptr<ChildBatch> batch;
};

} // namespace duckdb
