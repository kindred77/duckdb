#include "base_maintenance.hpp"
#include "native_resources.h"
#include "storage_reservation.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/logging/logger.hpp"

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <thread>

namespace duckdb {
namespace rocks_storage {
namespace {
struct MaintenanceEntry {
	MaintenanceEntry(BufferManager &manager, shared_ptr<StorageDomain> domain)
	    : control(manager, 65536), domain(std::move(domain)) {
	}
	StorageReservation control;
	shared_ptr<StorageDomain> domain;
	std::stop_source stop;
	std::optional<PendingBaseCandidate> after;
	string last_error;
	bool busy = false;
};
} // namespace

struct BaseMaintenance::State {
	struct Work final : Task {
		Work(State &owner, std::shared_ptr<MaintenanceEntry> entry) : owner(owner), entry(std::move(entry)) {
		}
		TaskExecutionResult Execute(TaskExecutionMode) override {
			bool more = false;
			try {
				more = owner.Run(*entry);
			} catch (const std::exception &ex) {
				owner.Report(*entry, ex.what());
			} catch (...) {
				owner.Report(*entry, "Unknown Rocks Base maintenance failure");
			}
			owner.Complete(*entry, more);
			return TaskExecutionResult::TASK_FINISHED;
		}
		string TaskType() const override {
			return "RocksBaseMaintenance";
		}
		State &owner;
		std::shared_ptr<MaintenanceEntry> entry;
	};

	State(DatabaseInstance &db, std::shared_ptr<migration::NativeResources> native)
	    : db(db), manager(BufferManager::GetBufferManager(db)), control(manager, 65536), native(std::move(native)),
	      scheduler(TaskScheduler::GetScheduler(db)), producer(scheduler.CreateProducer()) {
		if (!this->native) {
			throw InvalidInputException("Base maintenance requires native resources");
		}
		thread = std::thread([this] { Loop(); });
	}
	~State() {
		{
			std::lock_guard<std::mutex> guard(mutex);
			stopping = true;
			for (const auto &entry : entries) {
				entry->stop.request_stop();
			}
		}
		changed.notify_all();
		if (thread.joinable()) {
			thread.join();
		}
		std::unique_lock<std::mutex> guard(mutex);
		while (busy) {
			guard.unlock();
			Assist();
			guard.lock();
			changed.wait_for(guard, std::chrono::milliseconds(10), [&] { return !busy; });
		}
	}
	void Assist() {
		shared_ptr<Task> work;
		if (scheduler.GetTaskFromProducer(*producer, work)) {
			work->Execute(TaskExecutionMode::PROCESS_ALL);
		}
	}
	void Complete(MaintenanceEntry &entry, bool more) {
		std::lock_guard<std::mutex> guard(mutex);
		entry.busy = false;
		busy = false;
		wake = more || next != 0;
		changed.notify_all();
	}
	void Report(MaintenanceEntry &entry, const char *message) noexcept {
		if (entry.stop.stop_requested()) {
			return;
		}
		try {
			string error(message, MinValue<idx_t>(std::strlen(message), 1024));
			if (entry.last_error != error) {
				entry.last_error = std::move(error);
				DUCKDB_LOG_ERROR(db, "Rocks Base maintenance: %s", entry.last_error);
			}
		} catch (...) {
		}
	}
	bool Run(MaintenanceEntry &entry) {
		if (entry.stop.stop_requested() || entry.domain->NeedsRecovery()) {
			return false;
		}
		auto lease = native->TryAcquireMerge();
		if (!lease) {
			return false;
		}
		for (uint32_t examined = 0; examined < 64 && !entry.stop.stop_requested(); ++examined) {
			std::optional<PendingBaseCandidate> candidate;
			{
				auto view = entry.domain->CaptureSnapshot();
				ReadRequestOptions reads {65536, entry.stop.get_token()};
				auto cursor = entry.after ? view->OpenPendingBaseScanAfter(*entry.after, reads)
				                          : view->OpenPendingBaseScan(reads);
				candidate = cursor->Next();
			}
			if (!candidate) {
				entry.after.reset();
				return false;
			}
			entry.after = candidate;
			auto transaction = entry.domain->Begin();
			transaction->BeginStatement();
			CompactionOptions limits;
			limits.max_groups = 64;
			limits.after_group_id = uint32_t(candidate->row_group_id - 1);
			limits.stop_token = entry.stop.get_token();
			const auto stats = transaction->StageDueBaseFlush(candidate->table_id, candidate->tablet_id, limits);
			entry.after->row_group_id = MaxValue(candidate->row_group_id, RowGroupId(stats.next_group_id));
			transaction->FinishStatement();
			if (!transaction->HasWrites()) {
				transaction->FinishRead();
				continue;
			}
			auto prepared = transaction->PrepareCommit();
			const auto outcome = transaction->Commit(*prepared);
			if (outcome.state == CommitState::COMMITTED) {
				entry.last_error.clear();
				return true;
			}
			if (outcome.state == CommitState::REJECTED) {
				transaction->Rollback();
				return false;
			}
			const auto message =
			    StringUtil::Format("Commit outcome UNKNOWN (transaction_id=%llu, table_id=%llu, tablet_id=%llu); "
			                       "reopen the catalog and resolve its receipt before retrying",
			                       outcome.transaction_id, candidate->table_id, candidate->tablet_id);
			Report(entry, message.c_str());
			return false;
		}
		return !entry.stop.stop_requested();
	}
	void Loop() noexcept {
		while (true) {
			std::shared_ptr<MaintenanceEntry> entry;
			try {
				std::unique_lock<std::mutex> guard(mutex);
				changed.wait_for(guard, std::chrono::seconds(1), [&] { return stopping || wake; });
				if (stopping) {
					return;
				}
				wake = false;
				if (busy || entries.empty()) {
					continue;
				}
				if (next >= entries.size()) {
					next = 0;
				}
				entry = entries[next++];
				if (next == entries.size()) {
					next = 0;
				}
				auto work = make_shared_ptr<Work>(*this, entry);
				entry->busy = true;
				busy = true;
				guard.unlock();
				scheduler.ScheduleTask(*producer, std::move(work), TaskSchedulerType::ASYNC);
				// Only help this producer; progress does not depend on query or async worker counts.
				Assist();
			} catch (const std::exception &ex) {
				if (entry) {
					Report(*entry, ex.what());
					Complete(*entry, false);
				}
			}
		}
	}
	void GrowEntries() {
		if (entries.size() < entries.capacity()) {
			return;
		}
		const auto previous = control.bytes;
		const auto capacity = MaxValue<idx_t>(1, entries.capacity() * 2);
		if (capacity < entries.capacity() || capacity > (UINT64_MAX - 65536) / sizeof(entries[0]) / 2) {
			throw OutOfMemoryException("Base maintenance registration capacity exceeded");
		}
		control.Resize(65536 + capacity * sizeof(entries[0]) * 2);
		try {
			entries.reserve(capacity);
		} catch (...) {
			control.Resize(previous);
			throw;
		}
		control.Resize(65536 + entries.capacity() * sizeof(entries[0]));
	}
	void Remove(const std::shared_ptr<MaintenanceEntry> &entry) {
		entry->stop.request_stop();
		std::unique_lock<std::mutex> guard(mutex);
		for (auto it = entries.begin(); it != entries.end(); ++it) {
			if (*it == entry) {
				entries.erase(it);
				break;
			}
		}
		if (next >= entries.size()) {
			next = 0;
		}
		wake = true;
		changed.notify_all();
		while (entry->busy) {
			guard.unlock();
			Assist();
			guard.lock();
			changed.wait_for(guard, std::chrono::milliseconds(10), [&] { return !entry->busy; });
		}
		entry->domain.reset();
	}

	DatabaseInstance &db;
	BufferManager &manager;
	StorageReservation control;
	std::shared_ptr<migration::NativeResources> native;
	TaskScheduler &scheduler;
	unique_ptr<ProducerToken> producer;
	std::mutex mutex;
	std::condition_variable changed;
	std::vector<std::shared_ptr<MaintenanceEntry>> entries;
	idx_t next = 0;
	bool wake = false, stopping = false, busy = false;
	std::thread thread;
};

struct BaseMaintenanceRegistration::State {
	std::shared_ptr<BaseMaintenance> owner;
	std::shared_ptr<MaintenanceEntry> entry;
};

BaseMaintenance::BaseMaintenance(DatabaseInstance &db, std::shared_ptr<migration::NativeResources> native)
    : state(new State(db, std::move(native))) {
}
BaseMaintenance::~BaseMaintenance() = default;
std::unique_ptr<BaseMaintenanceRegistration> BaseMaintenance::Register(shared_ptr<StorageDomain> domain) {
	if (!domain || domain->Options().read_only) {
		throw InvalidInputException("Base maintenance requires a writable storage domain");
	}
	auto entry = std::make_shared<MaintenanceEntry>(state->manager, std::move(domain));
	auto registration = std::unique_ptr<BaseMaintenanceRegistration>(
	    new BaseMaintenanceRegistration(std::make_unique<BaseMaintenanceRegistration::State>(
	        BaseMaintenanceRegistration::State {shared_from_this(), entry})));
	{
		std::lock_guard<std::mutex> guard(state->mutex);
		state->GrowEntries();
		state->entries.push_back(entry);
		state->wake = true;
	}
	state->changed.notify_all();
	return registration;
}
BaseMaintenanceRegistration::BaseMaintenanceRegistration(std::unique_ptr<State> state) : state(std::move(state)) {
}
BaseMaintenanceRegistration::~BaseMaintenanceRegistration() {
	state->owner->state->Remove(state->entry);
}

} // namespace rocks_storage
} // namespace duckdb
