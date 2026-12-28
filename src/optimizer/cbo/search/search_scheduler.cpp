#include "duckdb/optimizer/cbo/search/search_scheduler.hpp"

#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/main/client_context.hpp"

namespace duckdb {

SearchBudget::SearchBudget(ClientContext &context_p, idx_t optional_limit_p)
    : context(context_p), optional_limit(optional_limit_p) {
}

SearchBudget::WorkScope::WorkScope(SearchBudget &budget_p, optional<idx_t> limit_p, LimitMode mode_p,
                                   optional<idx_t> time_limit_ms_p)
    : budget(budget_p), limit(limit_p), mode(mode_p), time_limit_ms(time_limit_ms_p), start(budget.used),
      previous(budget.work_scope) {
	if (time_limit_ms) {
		if (mode != LimitMode::STOP_SEARCH) {
			throw InvalidInputException("CBO timed work scope requires search stop mode");
		}
		start_time = TimePoint::Tick();
	}
	budget.work_scope = *this;
}

SearchBudget::WorkScope::~WorkScope() {
	D_ASSERT(budget.work_scope.get() == this);
	budget.work_scope = previous;
}

bool SearchBudget::WorkScope::OwnsLimit(const WorkLimitReached &stop) const {
	return &stop.scope == this;
}

bool SearchBudget::WorkScope::IsSearchStopped() const {
	return stop_reason != StopReason::NONE;
}

bool SearchBudget::WorkScope::IsTimedOut() const {
	return stop_reason == StopReason::TIME_LIMIT;
}

void SearchBudget::CheckInterrupt() const {
	context.InterruptCheck();
}

bool SearchBudget::WorkScope::DeadlineReached() {
	if (time_limit_ms && idx_t(start_time.ElapsedMillis()) >= *time_limit_ms) {
		stop_reason = StopReason::TIME_LIMIT;
		return true;
	}
	return false;
}

bool SearchBudget::DeadlineReached() {
	CheckInterrupt();
	for (auto scope = work_scope; scope; scope = scope->previous) {
		if (scope->DeadlineReached()) {
			return true;
		}
	}
	return false;
}

bool SearchBudget::TryConsumeWork(SearchWork kind) {
	CheckInterrupt();
	if (kind >= SearchWork::COUNT) {
		throw InternalException("Invalid CBO search work kind");
	}
	if (used >= optional_limit) {
		exhausted = true;
		return false;
	}
	for (auto scope = work_scope; scope; scope = scope->previous) {
		if (scope->DeadlineReached()) {
			return false;
		}
		if (scope->limit && used - scope->start >= *scope->limit) {
			if (scope->mode == WorkScope::LimitMode::STOP_SEARCH) {
				scope->stop_reason = WorkScope::StopReason::WORK_LIMIT;
				return false;
			}
			throw WorkLimitReached {*scope};
		}
	}
	used++;
	work[static_cast<idx_t>(kind)]++;
	return true;
}

void SearchBudget::RecordMandatoryWork() {
	CheckInterrupt();
	if (mandatory_used == DConstants::INVALID_INDEX) {
		throw InternalException("CBO mandatory work counter overflow");
	}
	mandatory_used++;
}

idx_t SearchBudget::GetConsumedWork() const {
	return used;
}

idx_t SearchBudget::GetRemainingWork() const {
	auto remaining = optional_limit - used;
	for (auto scope = work_scope; scope; scope = scope->previous) {
		if (scope->IsSearchStopped()) {
			return 0;
		}
		if (scope->mode == WorkScope::LimitMode::STOP_SEARCH && scope->limit) {
			auto consumed = used - scope->start;
			auto local = consumed >= *scope->limit ? idx_t(0) : *scope->limit - consumed;
			remaining = MinValue(remaining, local);
		}
	}
	return remaining;
}

bool SearchBudget::HasLocalLimit() const {
	for (auto scope = work_scope; scope; scope = scope->previous) {
		if (scope->limit || scope->time_limit_ms) {
			return true;
		}
	}
	return false;
}

bool SearchBudget::HasThrowingWorkLimit() const {
	for (auto scope = work_scope; scope; scope = scope->previous) {
		if (scope->mode == WorkScope::LimitMode::THROW && scope->limit) {
			return true;
		}
	}
	return false;
}

idx_t SearchBudget::GetConsumedWork(SearchWork kind) const {
	if (kind >= SearchWork::COUNT) {
		throw InternalException("Invalid CBO search work kind");
	}
	return work[static_cast<idx_t>(kind)];
}

idx_t SearchBudget::GetMandatoryWorkCount() const {
	return mandatory_used;
}

bool SearchBudget::IsExhausted() const {
	if (exhausted) {
		return true;
	}
	for (auto scope = work_scope; scope; scope = scope->previous) {
		if (scope->IsSearchStopped()) {
			return true;
		}
	}
	return false;
}

bool SearchTaskKey::operator==(const SearchTaskKey &other) const {
	return type == other.type && object == other.object && request == other.request && revision == other.revision;
}

idx_t SearchTaskKeyHash::operator()(const SearchTaskKey &key) const {
	auto hash = CombineHash(static_cast<hash_t>(key.type), key.object);
	return CombineHash(CombineHash(hash, key.request), key.revision);
}

struct SearchScheduler::Task {
	SearchTaskKey key;
	optional<SearchTaskKey> pending_key;
	bool waiting = false;
	unique_ptr<SearchJob> job;
	vector<SearchTaskId> dependencies;
	unique_ptr<unordered_set<idx_t>> dependency_index;

	bool HasDependency(SearchTaskId id) const {
		if (dependency_index) {
			return dependency_index->count(id.index) != 0;
		}
		return std::find(dependencies.begin(), dependencies.end(), id) != dependencies.end();
	}

	void AppendDependency(SearchTaskId id) {
		// Avoid a separate index for small child lists.
		if (!dependency_index && dependencies.size() == 8) {
			dependency_index = make_uniq<unordered_set<idx_t>>();
			for (auto child : dependencies) {
				dependency_index->insert(child.index);
			}
		}
		if (dependency_index) {
			dependency_index->insert(id.index);
		}
		dependencies.push_back(id);
	}
	vector<SearchTaskId> waiters;
	idx_t pending = 0;
	bool complete = false;
	bool queued = false;
	bool resume_dispatch = false;
	bool running = false;
	bool observing = false;
	bool has_observers = false;
};

struct SearchScheduler::ChildBatch {
	SearchTaskId parent;
	idx_t count;
	idx_t next = 0;
	ChildFactory create;
};

struct SearchScheduler::DependencyTraversal {
	SearchTaskId from;
	SearchTaskId target;
	vector<SearchTaskId> pending;
	unordered_set<idx_t> visited;
	idx_t task = 0;
	idx_t edge = 0;
};

SearchScheduler::SearchScheduler(SearchBudget &budget_p, idx_t maximum_tasks_p,
                                 optional_ptr<vector<SearchEvent>> events, idx_t stage,
                                 optional_ptr<SearchTaskProfile> profile)
    : budget(budget_p), events(events), profile(profile), stage(stage), maximum_tasks(maximum_tasks_p) {
	if (!maximum_tasks) {
		throw InvalidInputException("CBO task limit must be positive");
	}
}

SearchScheduler::~SearchScheduler() = default;

SearchScheduler::Task &SearchScheduler::GetTask(SearchTaskId id) {
	if (!id.IsValid() || id.index >= tasks.size()) {
		throw InternalException("Task ID does not belong to this CBO scheduler");
	}
	return *tasks[id.index];
}

void SearchScheduler::EnqueueReadyTask(SearchTaskId id, bool progress) {
	auto &task = GetTask(id);
	if (!task.complete && !task.queued && !task.running && (!task.pending || (progress && task.observing))) {
		ready.push_back(id);
		task.queued = true;
		if (task.waiting) {
			task.waiting = false;
			RecordEvent(SearchEventType::RESUMED, id);
		}
	}
}

SearchTaskId SearchScheduler::ScheduleJob(SearchTaskKey key, unique_ptr<SearchJob> job,
                                          optional<SearchTaskKey> pending_key) {
	budget.CheckInterrupt();
	if (failed) {
		throw InternalException("Cannot extend a failed CBO scheduler");
	}
	auto existing = task_index.find(key);
	if (existing != task_index.end()) {
		return existing->second;
	}
	if (pending_key) {
		auto pending = pending_job_index.find(*pending_key);
		if (pending != pending_job_index.end()) {
			return pending->second;
		}
	}
	if (!job) {
		throw InternalException("CBO task has no job");
	}
	if (tasks.size() >= maximum_tasks) {
		throw InvalidInputException("CBO task limit exceeded");
	}
	auto task = make_uniq<Task>();
	task->key = key;
	task->pending_key = pending_key;
	task->job = std::move(job);
	auto id = SearchTaskId(tasks.size());
	task->job->task = id;
	tasks.push_back(std::move(task));
	task_index.emplace(key, id);
	if (pending_key) {
		pending_job_index.emplace(*pending_key, id);
	}
	RecordEvent(SearchEventType::CREATED, id);
	EnqueueReadyTask(id);
	return id;
}

void SearchScheduler::ReleasePendingJob(SearchTaskId id) {
	auto &task = GetTask(id);
	if (task.pending_key) {
		pending_job_index.erase(*task.pending_key);
		task.pending_key.reset();
	}
}

SearchScheduler::DependencyCheck SearchScheduler::CheckDependencyCycle(SearchTaskId from, SearchTaskId target) {
	auto previous = std::move(traversal);
	const bool active_target = !GetTask(target).complete;
	const auto &source = GetTask(from);
	if (from == target || source.dependencies.empty() || (active_target && !source.pending)) {
		if (!budget.TryConsumeWork(SearchWork::DEPENDENCY)) {
			return DependencyCheck::BUDGET_EXHAUSTED;
		}
		return from == target ? DependencyCheck::CYCLE : DependencyCheck::ACYCLIC;
	}

	DependencyTraversal current_check;
	if (previous && previous->from == from && previous->target == target) {
		current_check = std::move(*previous);
	} else {
		if (!budget.TryConsumeWork(SearchWork::DEPENDENCY)) {
			return DependencyCheck::BUDGET_EXHAUSTED;
		}
		current_check.from = from;
		current_check.target = target;
		current_check.pending.push_back(from);
		current_check.visited.insert(from.index);
	}
	// Charge every edge, including repeated paths to a shared prerequisite.
	while (current_check.task < current_check.pending.size()) {
		const auto &task = GetTask(current_check.pending[current_check.task]);
		while (current_check.edge < task.dependencies.size()) {
			if (!budget.TryConsumeWork(SearchWork::DEPENDENCY)) {
				traversal = make_uniq<DependencyTraversal>(std::move(current_check));
				return DependencyCheck::BUDGET_EXHAUSTED;
			}
			auto dependency = task.dependencies[current_check.edge++];
			if (dependency == target) {
				return DependencyCheck::CYCLE;
			}
			const auto &child = GetTask(dependency);
			// A task without pending prerequisites cannot reach an active target.
			if (child.dependencies.empty() || (active_target && !child.pending)) {
				continue;
			}
			if (current_check.visited.insert(dependency.index).second) {
				current_check.pending.push_back(dependency);
			}
		}
		current_check.task++;
		current_check.edge = 0;
	}
	return DependencyCheck::ACYCLIC;
}

void SearchScheduler::ScheduleChildren(SearchTaskId parent_id, idx_t count, ChildFactory create) {
	auto &parent = GetTask(parent_id);
	if (!parent.running || batch || !count || !create) {
		throw InternalException("Invalid CBO child task batch");
	}
	if (count > maximum_tasks - tasks.size()) {
		throw InvalidInputException("CBO task limit exceeded");
	}
	batch = make_uniq<ChildBatch>();
	batch->parent = parent_id;
	batch->count = count;
	batch->create = std::move(create);
}

bool SearchScheduler::AddDependency(SearchTaskId parent_id, SearchTaskId dependency_id, bool observe_progress) {
	budget.CheckInterrupt();
	auto &parent = GetTask(parent_id);
	if (!parent.HasDependency(dependency_id)) {
		auto check = CheckDependencyCycle(dependency_id, parent_id);
		if (check == DependencyCheck::BUDGET_EXHAUSTED) {
			return false;
		}
		if (check == DependencyCheck::CYCLE) {
			throw InvalidInputException("CBO task dependency would create a cycle");
		}
		LinkDependency(parent_id, dependency_id);
	}
	if (observe_progress) {
		auto &dependency = GetTask(dependency_id);
		if (!parent.running || parent.pending != 1 || dependency.complete) {
			throw InternalException("CBO progress requires one outstanding dependency");
		}
		dependency.has_observers = true;
		parent.observing = true;
		parent.waiting = true;
	}
	return true;
}

void SearchScheduler::LinkDependency(SearchTaskId parent_id, SearchTaskId dependency_id) {
	auto &parent = GetTask(parent_id);
	auto &dependency = GetTask(dependency_id);
	if (parent.complete || failed) {
		throw InternalException("Cannot change dependencies of a completed or failed CBO task");
	}
	// Even a previously visited task may now reach the target.
	traversal.reset();
	parent.AppendDependency(dependency_id);
	if (!dependency.complete) {
		dependency.waiters.push_back(parent_id);
		parent.pending++;
		// Progress from the first child cannot satisfy another dependency.
		parent.observing = false;
		parent.waiting = true;
		RecordEvent(SearchEventType::WAITING, parent_id, dependency_id);
	}
}

bool SearchScheduler::NotifyProgress(SearchTaskId dependency, idx_t &next) {
	auto &task = GetTask(dependency);
	if (!task.has_observers) {
		return true;
	}
	auto &waiters = task.waiters;
	for (; next < waiters.size(); next++) {
		if (!budget.TryConsumeWork(SearchWork::DEPENDENCY)) {
			return false;
		}
		EnqueueReadyTask(waiters[next], true);
	}
	return true;
}

SchedulerResult SearchScheduler::ExecuteTasks() {
	if (failed || running) {
		throw InternalException("Cannot resume a failed or running CBO scheduler");
	}
	budget.CheckInterrupt();
	if (budget.IsExhausted() && completed != tasks.size()) {
		return SchedulerResult::BUDGET_EXHAUSTED;
	}
	running = true;
	try {
		while (!ready.empty()) {
			auto id = ready.front();
			auto &task = GetTask(id);
			if (batch) {
				// Keep the parent at the front until its whole batch is linked.
				D_ASSERT(batch->parent == id);
				while (batch->next < batch->count) {
					if (!budget.TryConsumeWork(SearchWork::DEPENDENCY)) {
						running = false;
						return SchedulerResult::BUDGET_EXHAUSTED;
					}
					auto child = batch->create(batch->next);
					auto next = tasks.size();
					auto child_id = ScheduleJob(child.first, std::move(child.second));
					if (child_id.index != next) {
						throw InternalException("Duplicate CBO child task key");
					}
					LinkDependency(id, child_id);
					batch->next++;
				}
				batch.reset();
				RecordEvent(SearchEventType::YIELDED, id);
				ready.pop_front();
				task.queued = false;
				continue;
			}
			// A progress notification permits work on a finished selection while the dependency stays open.
			if (task.complete || (task.pending && !(task.observing && !task.waiting) &&
			                      !(task.resume_dispatch && task.job->CanResumeScheduling()))) {
				task.resume_dispatch = false;
				if (budget.DeadlineReached()) {
					running = false;
					return SchedulerResult::BUDGET_EXHAUSTED;
				}
				if (task.complete) {
					while (next_waiter < task.waiters.size()) {
						if (next_waiter && budget.DeadlineReached()) {
							running = false;
							return SchedulerResult::BUDGET_EXHAUSTED;
						}
						auto waiter = task.waiters[next_waiter++];
						auto &parent = GetTask(waiter);
						D_ASSERT(parent.pending);
						parent.pending--;
						parent.observing = false;
						EnqueueReadyTask(waiter);
					}
					next_waiter = 0;
				}
				ready.pop_front();
				task.queued = false;
				continue;
			}
			// A stopped job still owns the front of the queue. Do not charge its dispatch twice.
			if (task.resume_dispatch && budget.GetRemainingWork()) {
				if (budget.DeadlineReached()) {
					running = false;
					return SchedulerResult::BUDGET_EXHAUSTED;
				}
			} else if (!budget.TryConsumeWork(SearchWork::SCHEDULE)) {
				running = false;
				return SchedulerResult::BUDGET_EXHAUSTED;
			}
			task.resume_dispatch = false;
			task.running = true;
			RecordEvent(SearchEventType::STARTED, id);
			TimePoint started;
			if (profile) {
				started = TimePoint::Tick();
			}
			auto result = task.job->Execute();
			if (profile) {
				const auto index = static_cast<idx_t>(task.key.type);
				const auto elapsed = started.ElapsedNanos();
				profile->calls[index]++;
				profile->elapsed_ns[index] += elapsed;
				if (task.key.type == SearchTaskType::TRANSFORM && task.key.request < profile->transform_calls.size()) {
					profile->transform_calls[task.key.request]++;
					profile->transform_elapsed_ns[task.key.request] += elapsed;
				}
			}
			task.running = false;
			if (batch) {
				if (result != SearchJobResult::YIELD || budget.IsExhausted()) {
					throw InternalException("CBO parent must yield after registering a child batch");
				}
				continue;
			}
			// A budget stop interrupts the current turn. Only a voluntary yield moves it to the back.
			if (budget.IsExhausted()) {
				task.resume_dispatch = result == SearchJobResult::YIELD;
				running = false;
				return SchedulerResult::BUDGET_EXHAUSTED;
			}
			if (result == SearchJobResult::COMPLETED) {
				if (task.pending) {
					throw InternalException("CBO task completed with unresolved dependencies");
				}
				traversal.reset();
				task.complete = true;
				ReleasePendingJob(id);
				RecordEvent(SearchEventType::COMPLETED, id);
				task.job.reset();
				completed++;
				// Leave the completed task at the front until all waiters have been notified.
			} else {
				RecordEvent(SearchEventType::YIELDED, id);
				if (task.waiting) {
					ready.pop_front();
					task.queued = false;
					if (!task.pending) {
						EnqueueReadyTask(id);
					}
				} else if (ready.size() > 1) {
					ready.pop_front();
					ready.push_back(id);
				}
			}
		}
		if (completed != tasks.size()) {
			throw InternalException("CBO scheduler has unresolved tasks without runnable work");
		}
	} catch (...) {
		failed = true;
		running = false;
		batch.reset();
		for (auto &task : tasks) {
			task->running = false;
			task->job.reset();
		}
		ready.clear();
		throw;
	}
	running = false;
	return SchedulerResult::COMPLETED;
}

void SearchScheduler::RecordEvent(SearchEventType type, SearchTaskId task, SearchTaskId dependency, idx_t state) {
	if (events) {
		events->push_back({type, task, GetTask(task).key, dependency, stage, state});
	}
}

void SearchScheduler::RecordState(SearchTaskId task, idx_t state) {
	RecordEvent(SearchEventType::STATE, task, SearchTaskId(), state);
}

} // namespace duckdb
