#include "duckdb/optimizer/cbo/search_scheduler.hpp"

#include "duckdb/common/types/hash.hpp"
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
	vector<SearchTaskId> waiters;
	idx_t pending = 0;
	idx_t reserved_edges = 0;
	bool complete = false;
	bool queued = false;
	bool running = false;
};

struct SearchScheduler::DependencyTraversal {
	SearchTaskId from;
	SearchTaskId target;
	vector<SearchTaskId> stack;
	vector<bool> visited;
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

void SearchScheduler::EnqueueReadyTask(SearchTaskId id) {
	auto &task = GetTask(id);
	if (!task.complete && !task.queued && !task.running && !task.pending) {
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
		current_check.from = from;
		current_check.target = target;
		current_check.stack.push_back(from);
		current_check.visited.resize(tasks.size(), false);
		current_check.visited[from.index] = true;
	}
	auto &stack = current_check.stack;
	auto &visited = current_check.visited;
	while (!stack.empty()) {
		if (!budget.TryConsumeWork(SearchWork::DEPENDENCY)) {
			traversal = make_uniq<DependencyTraversal>(std::move(current_check));
			return DependencyCheck::BUDGET_EXHAUSTED;
		}
		auto current = stack.back();
		stack.pop_back();
		if (current == target) {
			return DependencyCheck::CYCLE;
		}
		const auto &task = GetTask(current);
		// Completed prerequisites cannot lead to an active target.
		if (active_target && !task.pending) {
			continue;
		}
		for (auto dependency : task.dependencies) {
			if (visited[dependency.index] || (active_target && GetTask(dependency).complete)) {
				continue;
			}
			visited[dependency.index] = true;
			stack.push_back(dependency);
		}
	}
	return DependencyCheck::ACYCLIC;
}

bool SearchScheduler::ScheduleChildren(SearchTaskId parent_id,
                                       vector<pair<SearchTaskKey, unique_ptr<SearchJob>>> &children) {
	auto &parent = GetTask(parent_id);
	if (!parent.running || parent.reserved_edges > children.size()) {
		throw InternalException("Invalid CBO child task batch");
	}
	// Fresh tasks have no outgoing edges. Charge the same one visit per edge as CheckDependencyCycle.
	while (parent.reserved_edges < children.size()) {
		if (!budget.TryConsumeWork(SearchWork::DEPENDENCY)) {
			return false;
		}
		parent.reserved_edges++;
	}
	for (auto &child : children) {
		auto next = tasks.size();
		auto id = ScheduleJob(child.first, std::move(child.second));
		if (id.index != next) {
			throw InternalException("Duplicate CBO child task key");
		}
		LinkDependency(parent_id, id);
	}
	parent.reserved_edges = 0;
	children.clear();
	return true;
}

bool SearchScheduler::AddDependency(SearchTaskId parent_id, SearchTaskId dependency_id) {
	budget.CheckInterrupt();
	auto &parent = GetTask(parent_id);
	if (std::find(parent.dependencies.begin(), parent.dependencies.end(), dependency_id) != parent.dependencies.end()) {
		return true;
	}
	auto check = CheckDependencyCycle(dependency_id, parent_id);
	if (check == DependencyCheck::BUDGET_EXHAUSTED) {
		return false;
	}
	if (check == DependencyCheck::CYCLE) {
		throw InvalidInputException("CBO task dependency would create a cycle");
	}
	LinkDependency(parent_id, dependency_id);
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
	parent.dependencies.push_back(dependency_id);
	if (!dependency.complete) {
		dependency.waiters.push_back(parent_id);
		parent.pending++;
		parent.waiting = true;
		RecordEvent(SearchEventType::WAITING, parent_id, dependency_id);
	}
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
			if (task.complete || task.pending) {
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
						EnqueueReadyTask(waiter);
					}
					next_waiter = 0;
				}
				ready.pop_front();
				task.queued = false;
				continue;
			}
			if (!budget.TryConsumeWork(SearchWork::SCHEDULE)) {
				running = false;
				return SchedulerResult::BUDGET_EXHAUSTED;
			}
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
			// A budget stop interrupts the current turn. Only a voluntary yield moves it to the back.
			if (budget.IsExhausted()) {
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
				ready.pop_front();
				task.queued = false;
				RecordEvent(SearchEventType::YIELDED, id);
				EnqueueReadyTask(id);
			}
		}
		if (completed != tasks.size()) {
			throw InternalException("CBO scheduler has unresolved tasks without runnable work");
		}
	} catch (...) {
		failed = true;
		running = false;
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
