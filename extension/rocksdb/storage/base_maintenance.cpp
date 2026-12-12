#include "base_maintenance.hpp"
#include "native_resources.h"
#include "node_base_policy.hpp"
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
	    : control(manager, 65536), domain(std::move(domain)), read_only(this->domain->Options().read_only) {
	}
	StorageReservation control;
	shared_ptr<StorageDomain> domain;
	std::stop_source stop;
	std::optional<PendingBaseCandidate> after;
	ObjectId after_file = 0;
	std::optional<RowGroupCompactionCandidate> after_debt;
	uint32_t debt_through_group = 0;
	uint8_t phase = 0;
	TableId after_l0_table = 0;
	TabletId after_l0_tablet = 0;
	string last_error;
	bool busy = false;
	bool file_pressure = false, file_pressure_seen = false, extra_file_pass = false;
	const bool read_only;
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
	void Start() {
		if (!thread.joinable()) {
			thread = std::thread([this] { Loop(); });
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
		wake = wake || more || next != 0;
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
	bool NodePendingPressure(MaintenanceEntry &entry) {
		return native->MemoryPressure(manager.GetUsedMemory(), manager.GetMaxMemory()) ||
		       native->PendingNodeStalled() || native->pending_node_bytes() >= native->pending_node_soft_bytes() ||
		       entry.domain->HasDiskWritePressure();
	}
	bool Run(MaintenanceEntry &entry) {
		if (entry.read_only || entry.stop.stop_requested() || entry.domain->NeedsRecovery()) {
			return false;
		}
		if (entry.file_pressure && !entry.extra_file_pass) {
			entry.extra_file_pass = true;
			return RunFiles(entry);
		}
		entry.extra_file_pass = false;
		const auto phase = entry.phase;
		entry.phase = (phase + 1) % 4;
		return phase == 0   ? RunPending(entry)
		       : phase == 1 ? RunFiles(entry)
		       : phase == 2 ? RunL0(entry)
		                    : RunDebt(entry);
	}
	std::optional<bool> Publish(MaintenanceEntry &entry, StorageTransaction &transaction, TableId table,
	                            TabletId tablet) {
		transaction.FinishStatement();
		if (!transaction.HasWrites()) {
			transaction.FinishRead();
			return std::nullopt;
		}
		auto prepared = transaction.PrepareCommit();
		const auto outcome = transaction.Commit(*prepared);
		if (outcome.state == CommitState::COMMITTED) {
			entry.last_error.clear();
			return true;
		}
		if (outcome.state == CommitState::REJECTED) {
			transaction.Rollback();
			return false;
		}
		const auto message =
		    StringUtil::Format("Commit outcome UNKNOWN (transaction_id=%llu, table_id=%llu, tablet_id=%llu); "
		                       "reopen the catalog and resolve its receipt before retrying",
		                       outcome.transaction_id, table, tablet);
		Report(entry, message.c_str());
		return false;
	}
	bool RunFiles(MaintenanceEntry &entry) {
		entry.domain->Reclaim(1);
		CompactionOptions limits;
		const auto policy = domain_detail::ReadNodeBaseConfiguration(DBConfig::GetConfig(db));
		limits.max_groups = policy.maintenance_max_groups;
		limits.max_file_groups_examined = policy.maintenance_max_file_groups;
		limits.stop_token = entry.stop.get_token();
		uint64_t remaining = limits.max_input_bytes;
		for (uint32_t examined = 0; examined < 64 && !entry.stop.stop_requested(); ++examined) {
			std::optional<BaseFileState> file;
			{
				auto view = entry.domain->CaptureSnapshot();
				auto cursor = view->OpenBaseFileScan({65536, entry.stop.get_token()}, entry.after_file);
				file = cursor->Next();
			}
			if (!file) {
				entry.after_file = 0;
				entry.file_pressure = entry.file_pressure_seen;
				entry.file_pressure_seen = false;
				return false;
			}
			entry.after_file = file->reference.object_id;
			entry.file_pressure_seen =
			    entry.file_pressure_seen || entry.domain->HasBaseFilePressure(file->reference.table_id, file->tablet);
			entry.file_pressure = entry.file_pressure_seen;
			if (!file->references) {
				continue;
			}
			if (!remaining) {
				return true;
			}
			limits.max_input_bytes = remaining;
			auto transaction =
			    entry.domain->BeginMaintenance(file->reference.table_id, file->tablet, entry.stop.get_token());
			transaction->BeginStatement();
			auto result = transaction->StageFragmentedBaseRelocation(file->reference, file->tablet, limits);
			if (!result.row_groups && file->level == BaseFileLevel::L1 && result.input_bytes < remaining) {
				transaction->FinishStatement();
				transaction->FinishRead();
				transaction =
				    entry.domain->BeginMaintenance(file->reference.table_id, file->tablet, entry.stop.get_token());
				transaction->BeginStatement();
				auto aggregation = limits;
				aggregation.max_input_bytes -= result.input_bytes;
				auto merged = transaction->StageDueBaseRelocation(file->reference.table_id, file->tablet, aggregation,
				                                                  BaseFileLevel::L1, file->reference.object_id - 1);
				merged.input_bytes += result.input_bytes;
				result = merged;
			}
			remaining -= result.input_bytes;
			if (const auto published = Publish(entry, *transaction, file->reference.table_id, file->tablet)) {
				return *published;
			}
		}
		return !entry.stop.stop_requested();
	}
	bool RunL0(MaintenanceEntry &entry) {
		CompactionOptions limits;
		limits.max_groups = 128;
		limits.stop_token = entry.stop.get_token();
		uint64_t remaining = limits.max_input_bytes;
		for (uint32_t examined = 0; examined < 64 && !entry.stop.stop_requested(); ++examined) {
			std::optional<L0BaseCompactionCandidate> candidate;
			{
				auto view = entry.domain->CaptureSnapshot();
				auto cursor = view->OpenL0BaseCompactionScan({65536, entry.stop.get_token()}, entry.after_l0_table,
				                                             entry.after_l0_tablet);
				candidate = cursor->Next();
			}
			if (!candidate) {
				entry.after_l0_table = 0;
				entry.after_l0_tablet = 0;
				return false;
			}
			entry.after_l0_table = candidate->table_id;
			entry.after_l0_tablet = candidate->tablet_id;
			if (!remaining) {
				return true;
			}
			limits.max_input_bytes = remaining;
			auto transaction =
			    entry.domain->BeginMaintenance(candidate->table_id, candidate->tablet_id, entry.stop.get_token());
			transaction->BeginStatement();
			const auto result = transaction->StageDueBaseRelocation(candidate->table_id, candidate->tablet_id, limits);
			remaining -= result.input_bytes;
			if (const auto published = Publish(entry, *transaction, candidate->table_id, candidate->tablet_id)) {
				return *published;
			}
		}
		return !entry.stop.stop_requested();
	}
	bool RunDebt(MaintenanceEntry &entry) {
		CompactionOptions limits;
		limits.max_groups = 1;
		limits.max_groups_examined = 1;
		limits.stop_token = entry.stop.get_token();
		uint64_t remaining = limits.max_input_bytes;
		for (uint32_t examined = 0; examined < 64 && !entry.stop.stop_requested(); ++examined) {
			std::optional<RowGroupCompactionCandidate> candidate;
			{
				auto view = entry.domain->CaptureSnapshot();
				auto cursor = view->OpenRowGroupCompactionScan({65536, entry.stop.get_token()}, entry.after_debt);
				candidate = cursor->Next();
				if (candidate && (!entry.after_debt || candidate->table_id != entry.after_debt->table_id ||
				                  candidate->tablet_id != entry.after_debt->tablet_id)) {
					entry.debt_through_group =
					    view->TabletHead(candidate->table_id, candidate->tablet_id).next_group_id - 1;
				}
			}
			if (!candidate) {
				entry.after_debt.reset();
				return false;
			}
			if (!remaining) {
				return true;
			}
			entry.after_debt = candidate;
			if (candidate->row_group_id > entry.debt_through_group) {
				entry.after_debt->row_group_id = UINT32_MAX - 1;
				continue;
			}
			limits.after_group_id = uint32_t(candidate->row_group_id - 1);
			limits.through_group_id = uint32_t(candidate->row_group_id);
			limits.max_input_bytes = remaining;
			auto transaction =
			    entry.domain->BeginMaintenance(candidate->table_id, candidate->tablet_id, entry.stop.get_token());
			transaction->BeginStatement();
			const auto result = transaction->StageNextCompaction(candidate->table_id, candidate->tablet_id, limits);
			remaining -= result.input_bytes;
			if (const auto published = Publish(entry, *transaction, candidate->table_id, candidate->tablet_id)) {
				return *published;
			}
		}
		return !entry.stop.stop_requested();
	}
	bool RunPending(MaintenanceEntry &entry) {
		const bool node_pressure = NodePendingPressure(entry);
		for (uint32_t examined = 0; examined < 64 && !entry.stop.stop_requested(); ++examined) {
			std::optional<PendingBaseCandidate> candidate;
			bool pressure = node_pressure;
			{
				auto view = entry.domain->CaptureSnapshot();
				ReadRequestOptions reads {65536, entry.stop.get_token()};
				auto cursor = entry.after ? view->OpenPendingBaseScanAfter(*entry.after, reads)
				                          : view->OpenPendingBaseScan(reads);
				candidate = cursor->Next();
				if (candidate && !pressure) {
					pressure = view->GetPendingBaseBytes(candidate->table_id, candidate->tablet_id) >=
					               native->pending_tablet_soft_bytes() ||
					           entry.domain->HasPendingWritePressure(candidate->table_id, candidate->tablet_id);
				}
			}
			if (!candidate) {
				entry.after.reset();
				return false;
			}
			entry.after = candidate;
			auto transaction =
			    entry.domain->BeginMaintenance(candidate->table_id, candidate->tablet_id, entry.stop.get_token());
			transaction->BeginStatement();
			CompactionOptions limits;
			limits.max_groups = 64;
			limits.after_group_id = uint32_t(candidate->row_group_id - 1);
			limits.stop_token = entry.stop.get_token();
			const auto stats =
			    pressure ? transaction->StageBaseFlush(candidate->table_id, candidate->tablet_id, limits, true)
			             : transaction->StageDueBaseFlush(candidate->table_id, candidate->tablet_id, limits);
			entry.after->row_group_id = MaxValue(candidate->row_group_id, RowGroupId(stats.next_group_id));
			if (const auto published = Publish(entry, *transaction, candidate->table_id, candidate->tablet_id)) {
				return *published;
			}
		}
		return !entry.stop.stop_requested();
	}
	void Loop() noexcept {
		while (true) {
			std::shared_ptr<MaintenanceEntry> entry;
			try {
				std::unique_lock<std::mutex> guard(mutex);
				if (!writable_domains) {
					changed.wait(guard, [&] { return stopping || writable_domains; });
				} else {
					changed.wait_for(guard, std::chrono::seconds(1), [&] { return stopping || (!busy && wake); });
				}
				if (stopping) {
					return;
				}
				if (busy) {
					continue;
				}
				wake = false;
				if (entries.empty() || !writable_domains) {
					continue;
				}
				do {
					if (next >= entries.size()) {
						next = 0;
					}
					entry = entries[next++];
					if (next == entries.size()) {
						next = 0;
					}
				} while (entry->read_only);
				while (next && entries[next]->read_only) {
					if (++next == entries.size()) {
						next = 0;
					}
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
				if (!entry->read_only) {
					--writable_domains;
				}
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
	idx_t next = 0, writable_domains = 0;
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
	if (!domain) {
		throw InvalidInputException("Base maintenance requires a storage domain");
	}
	auto entry = std::make_shared<MaintenanceEntry>(state->manager, std::move(domain));
	auto registration = std::unique_ptr<BaseMaintenanceRegistration>(
	    new BaseMaintenanceRegistration(std::make_unique<BaseMaintenanceRegistration::State>(
	        BaseMaintenanceRegistration::State {shared_from_this(), entry})));
	{
		std::lock_guard<std::mutex> guard(state->mutex);
		state->GrowEntries();
		state->entries.push_back(entry);
		if (!entry->read_only) {
			++state->writable_domains;
			state->Start();
		}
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
