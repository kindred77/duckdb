#include "base_maintenance.hpp"
#include "native_resources.h"
#include "node_base_policy.hpp"
#include "storage_reservation.hpp"
#include "sparse_delete_waits.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception/transaction_exception.hpp"
#include <array>
#include <map>
#include <set>

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <thread>

namespace duckdb {
namespace rocks_storage {
namespace {
using MaintenanceScope = std::pair<TableId, TabletId>;
struct DebtControl {
	explicit DebtControl(BufferManager &manager) : memory(manager, sizeof(DebtControl) + 1024) {
	}
	void Fail(ExceptionType type, const char *message) noexcept {
		error_type = type;
		const auto bytes = MinValue<idx_t>(std::strlen(message), error.size() - 1);
		std::memcpy(error.data(), message, bytes);
		error[bytes] = 0;
	}
	StorageReservation memory;
	CompactionOptions initial, slice;
	CompactionStats stats;
	std::stop_source stop;
	std::array<char, 1025> error {};
	ExceptionType error_type = ExceptionType::INVALID;
	idx_t stop_waiters = 0;
	bool enabled = true, pending = false, rerun = false;
};

struct MaintenanceEntry {
	MaintenanceEntry(BufferManager &manager, shared_ptr<StorageDomain> domain)
	    : control(manager, 65536 + sizeof(SparseDeleteWaits)), domain(std::move(domain)),
	      read_only(this->domain->Options().read_only) {
	}
	StorageReservation control;
	shared_ptr<StorageDomain> domain;
	std::stop_source stop;
	std::optional<PendingBaseCandidate> after;
	ObjectId after_file = 0;
	std::optional<RowGroupCompactionCandidate> after_debt;
	uint32_t debt_through_group = 0;
	SparseDeleteWaits waits;
	SparseDeleteWaits::Time retry_at = SparseDeleteWaits::Time::max();
	SparseDeleteWaits::Time next_check = SparseDeleteWaits::Time::max();
	bool check_due = false;
	bool delta_pressure = false;
	uint8_t phase = 0;
	uint8_t progress_followups = 0;
	TableId after_l0_table = 0;
	TabletId after_l0_tablet = 0;
	string last_error;
	std::map<MaintenanceScope, std::shared_ptr<DebtControl>> debt_controls;
	std::set<MaintenanceScope> requests;
	MaintenanceScope after_request {}, after_control {};
	std::optional<MaintenanceScope> running_debt;
	std::stop_source debt_stop;
	bool explicit_turn = false;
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
			auto &logger = Logger::Get(owner.db);
			const bool trace = logger.ShouldLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG);
			const auto phase = entry->phase;
			const auto started = trace ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
			try {
				more = owner.Run(*entry);
			} catch (const std::exception &ex) {
				owner.Report(*entry, ex.what());
			} catch (...) {
				owner.Report(*entry, "Unknown Rocks Base maintenance failure");
			}
			if (trace) {
				try {
					const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
					                         std::chrono::steady_clock::now() - started)
					                         .count();
					logger.WriteLog(
					    DefaultLogType::NAME, LogLevel::LOG_DEBUG,
					    "Rocks Base turn start_us=%lld phase=%u next=%u requested=%u extra_files=%u more=%u "
					    "wall_us=%lld",
					    std::chrono::duration_cast<std::chrono::microseconds>(started.time_since_epoch()).count(),
					    uint32_t(phase), uint32_t(entry->phase), uint32_t(entry->explicit_turn),
					    uint32_t(entry->extra_file_pass), uint32_t(more), elapsed);
				} catch (...) {
				}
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
		entry.next_check =
		    entry.check_due ? SparseDeleteWaits::Time::max() : std::min(entry.retry_at, entry.waits.NextWake());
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
	std::shared_ptr<DebtControl> Control(MaintenanceEntry &entry, MaintenanceScope scope) {
		const auto found = entry.debt_controls.find(scope);
		if (found != entry.debt_controls.end()) {
			return found->second;
		}
		const auto bytes = sizeof(DebtControl) + 1024;
		if (entry.debt_controls.size() >= entry.domain->Options().max_metadata_bytes / bytes) {
			throw InvalidInputException("Explicit maintenance controls exceed metadata budget");
		}
		auto control = std::make_shared<DebtControl>(manager);
		entry.debt_controls.emplace(scope, control);
		return control;
	}
	void CheckScope(MaintenanceEntry &entry, MaintenanceScope scope) {
		const auto definition = entry.domain->CaptureSnapshot()->Table(scope.first).definition;
		if (std::find(definition.tablets.begin(), definition.tablets.end(), scope.second) == definition.tablets.end()) {
			throw InvalidInputException("Unknown storage tablet for explicit maintenance");
		}
	}
	struct DebtTurn {
		DebtTurn(State &owner, MaintenanceEntry &entry, MaintenanceScope scope) : owner(owner), entry(entry) {
			std::lock_guard<std::mutex> guard(owner.mutex);
			const auto control = entry.debt_controls.find(scope);
			if (control != entry.debt_controls.end() && (!control->second->enabled || control->second->pending)) {
				return;
			}
			entry.debt_stop = std::stop_source();
			entry.running_debt = scope;
			active = true;
		}
		~DebtTurn() {
			if (active) {
				std::lock_guard<std::mutex> guard(owner.mutex);
				entry.running_debt.reset();
				owner.changed.notify_all();
			}
		}
		State &owner;
		MaintenanceEntry &entry;
		bool active = false;
	};
	std::optional<bool> RunRequested(MaintenanceEntry &entry) {
		MaintenanceScope scope;
		std::shared_ptr<DebtControl> control;
		CompactionOptions limits;
		CompactionStats total, result;
		{
			std::lock_guard<std::mutex> guard(mutex);
			if (entry.requests.empty()) {
				return std::nullopt;
			}
			auto next_request = entry.requests.upper_bound(entry.after_request);
			if (next_request == entry.requests.end()) {
				next_request = entry.requests.begin();
			}
			scope = *next_request;
			entry.after_request = scope;
			control = entry.debt_controls.at(scope);
			limits = control->slice;
			total = control->stats;
			entry.debt_stop = control->stop;
			entry.running_debt = scope;
		}
		struct Signal {
			std::stop_source &stop;
			void operator()() const noexcept {
				stop.request_stop();
			}
		};
		ExceptionType error_type = ExceptionType::INVALID;
		std::array<char, 1025> error {};
		try {
			std::stop_callback shutdown(entry.stop.get_token(), Signal {control->stop});
			std::stop_callback external(limits.stop_token, Signal {control->stop});
			limits.stop_token = control->stop.get_token();
			if (limits.stop_token.stop_requested()) {
				throw InterruptException("Explicit maintenance cancelled");
			}
			limits.max_groups = 1;
			auto transaction = entry.domain->BeginMaintenance(scope.first, scope.second, limits.stop_token);
			transaction->BeginStatement();
			result = transaction->StageNextCompaction(scope.first, scope.second, limits);
			CommitOutcome outcome {CommitState::REJECTED, 0, 0};
			const auto published = Publish(entry, *transaction, scope.first, scope.second, &outcome);
			if (published && !*published) {
				if (outcome.state == CommitState::UNKNOWN) {
					throw TransactionException(
					    "Explicit maintenance commit UNKNOWN (transaction_id=%llu); reopen and resolve its receipt",
					    outcome.transaction_id);
				}
				if (limits.stop_token.stop_requested()) {
					throw InterruptException("Explicit maintenance cancelled before publication");
				}
				throw TransactionException("Explicit maintenance publication rejected");
			}
			for (auto member :
			     {&CompactionStats::groups_compacted, &CompactionStats::groups_retired, &CompactionStats::column_folds,
			      &CompactionStats::row_rewrites, &CompactionStats::input_rows, &CompactionStats::output_rows,
			      &CompactionStats::groups_examined, &CompactionStats::input_bytes}) {
				if (UINT64_MAX - total.*member < result.*member) {
					throw OutOfRangeException("Explicit maintenance statistics overflow");
				}
				total.*member += result.*member;
			}
			total.next_group_id = result.next_group_id;
			total.through_group_id = result.through_group_id;
			total.has_more = result.has_more;
		} catch (const std::exception &ex) {
			error_type = ExceptionType::IO;
			try {
				ErrorData parsed(ex);
				error_type = parsed.Type();
				const auto bytes = MinValue<idx_t>(parsed.RawMessage().size(), error.size() - 1);
				std::memcpy(error.data(), parsed.RawMessage().data(), bytes);
			} catch (...) {
				std::memcpy(error.data(), "Explicit maintenance failed", 27);
			}
		} catch (...) {
			error_type = ExceptionType::IO;
			std::memcpy(error.data(), "Unknown explicit maintenance failure", 36);
		}
		std::lock_guard<std::mutex> guard(mutex);
		entry.running_debt.reset();
		control->stats = total;
		if (error_type != ExceptionType::INVALID) {
			control->Fail(error_type, error.data());
		} else if (control->stop.stop_requested() && result.has_more) {
			control->Fail(ExceptionType::INTERRUPT, "Explicit maintenance cancelled");
		} else if (result.has_more) {
			control->slice.after_group_id = result.next_group_id;
			control->slice.through_group_id = result.through_group_id;
			changed.notify_all();
			return true;
		} else if (control->rerun && !control->stop.stop_requested()) {
			control->rerun = false;
			control->slice = control->initial;
			changed.notify_all();
			return true;
		}
		control->pending = false;
		entry.requests.erase(scope);
		changed.notify_all();
		return true;
	}
	bool Run(MaintenanceEntry &entry) {
		if (entry.read_only || entry.stop.stop_requested() || entry.domain->NeedsRecovery()) {
			std::lock_guard<std::mutex> guard(mutex);
			for (const auto &scope : entry.requests) {
				auto &control = *entry.debt_controls.at(scope);
				control.pending = false;
				control.Fail(entry.stop.stop_requested() ? ExceptionType::INTERRUPT : ExceptionType::TRANSACTION,
				             "Explicit maintenance stopped or requires recovery");
			}
			entry.requests.clear();
			changed.notify_all();
			return false;
		}
		if (!entry.explicit_turn) {
			if (const auto requested = RunRequested(entry)) {
				entry.explicit_turn = true;
				return *requested;
			}
		}
		entry.explicit_turn = false;
		auto continue_progress = [&](bool more) {
			const bool followup = entry.progress_followups != 0;
			if (followup) {
				--entry.progress_followups;
			}
			return more || followup || entry.check_due;
		};
		if (entry.file_pressure && !entry.extra_file_pass) {
			entry.extra_file_pass = true;
			return continue_progress(RunFiles(entry));
		}
		entry.extra_file_pass = false;
		const auto phase = entry.phase;
		entry.phase = (phase + 1) % 4;
		// Coalesce rejected writes and only advance through this rotation's debt check.
		if (entry.domain->TakeDeltaPressure()) {
			entry.delta_pressure = true;
			entry.waits.Expire(SparseDeleteWaits::Time::max());
			entry.progress_followups = MaxValue<uint8_t>(entry.progress_followups, 3 - phase);
		}
		return continue_progress(phase == 0   ? RunPending(entry)
		                         : phase == 1 ? RunFiles(entry)
		                         : phase == 2 ? RunL0(entry)
		                                      : RunDebt(entry));
	}
	std::optional<bool> Publish(MaintenanceEntry &entry, StorageTransaction &transaction, TableId table,
	                            TabletId tablet, optional_ptr<CommitOutcome> outcome_result = nullptr) {
		transaction.FinishStatement();
		if (!transaction.HasWrites()) {
			transaction.FinishRead();
			return std::nullopt;
		}
		auto prepared = transaction.PrepareCommit();
		const auto outcome = transaction.Commit(*prepared);
		try {
			DUCKDB_LOG_DEBUG(db, "Rocks Base publish table=%llu tablet=%llu state=%u transaction=%llu", table, tablet,
			                 uint32_t(outcome.state), outcome.transaction_id);
		} catch (...) {
		}
		if (outcome_result) {
			*outcome_result = outcome;
		}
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
	bool TableExists(MaintenanceEntry &entry, TableId table) {
		return entry.domain->HasTable(table);
	}
	void RetireDroppedControls(MaintenanceEntry &entry) {
		for (idx_t examined = 0; examined < 64; ++examined) {
			MaintenanceScope scope;
			std::shared_ptr<DebtControl> control;
			{
				std::lock_guard<std::mutex> guard(mutex);
				const auto next_control = entry.debt_controls.upper_bound(entry.after_control);
				if (next_control == entry.debt_controls.end()) {
					entry.after_control = {};
					return;
				}
				scope = next_control->first;
				entry.after_control = scope;
				control = next_control->second;
				if (control->pending || control->stop_waiters || entry.running_debt == scope) {
					continue;
				}
			}
			if (TableExists(entry, scope.first)) {
				continue;
			}
			std::lock_guard<std::mutex> guard(mutex);
			const auto found = entry.debt_controls.find(scope);
			if (found != entry.debt_controls.end() && found->second == control && !control->pending &&
			    !control->stop_waiters && entry.running_debt != scope) {
				entry.debt_controls.erase(found);
			}
		}
	}
	bool RunFiles(MaintenanceEntry &entry) {
		RetireDroppedControls(entry);
		const auto reclaimed = entry.domain->Reclaim(1);
		if (reclaimed) {
			// Finish the existing phase rotation before waiting after reclamation.
			entry.progress_followups = 4;
		}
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
				return reclaimed > 0;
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
		entry.check_due = false;
		entry.retry_at = SparseDeleteWaits::Time::max();
		entry.waits.Expire(SparseDeleteWaits::Clock::now());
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
				entry.delta_pressure = false;
				entry.after_debt.reset();
				return entry.waits.EndPass();
			}
			if (!remaining) {
				return true;
			}
			const auto previous = entry.after_debt;
			entry.after_debt = candidate;
			if (candidate->row_group_id > entry.debt_through_group) {
				entry.after_debt->row_group_id = UINT32_MAX - 1;
				continue;
			}
			DebtTurn turn(*this, entry, {candidate->table_id, candidate->tablet_id});
			if (!turn.active) {
				continue;
			}
			struct Signal {
				std::stop_source &stop;
				void operator()() const noexcept {
					stop.request_stop();
				}
			};
			std::stop_callback shutdown(entry.stop.get_token(), Signal {entry.debt_stop});
			limits.stop_token = entry.debt_stop.get_token();
			limits.after_group_id = uint32_t(candidate->row_group_id - 1);
			limits.through_group_id = uint32_t(candidate->row_group_id);
			limits.max_input_bytes = remaining;
			try {
				auto transaction =
				    entry.domain->BeginMaintenance(candidate->table_id, candidate->tablet_id, limits.stop_token);
				transaction->BeginStatement();
				const bool pressure =
				    entry.delta_pressure || entry.file_pressure || NodePendingPressure(entry) ||
				    entry.domain->HasPendingWritePressure(candidate->table_id, candidate->tablet_id) ||
				    entry.domain->HasBaseFilePressure(candidate->table_id, candidate->tablet_id);
				entry.waits.BeginCandidate(candidate->table_id, SparseDeleteWaits::Clock::now());
				const auto result = transaction->StageNextCompactionInternal(candidate->table_id, candidate->tablet_id,
				                                                             limits, pressure ? nullptr : &entry.waits);
				if (entry.waits.RetryAt() != SparseDeleteWaits::Time::max()) {
					entry.after_debt = previous;
					entry.retry_at = entry.waits.RetryAt();
					return false;
				}
				try {
					DUCKDB_LOG_DEBUG(db,
					                 "Rocks Base debt table=%llu tablet=%llu group=%llu compacted=%llu folds=%llu "
					                 "rewrites=%llu input_bytes=%llu",
					                 candidate->table_id, candidate->tablet_id, candidate->row_group_id,
					                 result.groups_compacted, result.column_folds, result.row_rewrites,
					                 result.input_bytes);
				} catch (...) {
				}
				remaining -= result.input_bytes;
				if (const auto published = Publish(entry, *transaction, candidate->table_id, candidate->tablet_id)) {
					if (*published) {
						entry.waits.Published(*candidate);
						if (result.row_rewrites == 1 && transaction->MaintenanceContended()) {
							entry.waits.ContendedRewrite(candidate->table_id, SparseDeleteWaits::Clock::now());
						}
						entry.progress_followups = 4;
					}
					return *published;
				}
			} catch (...) {
				if (limits.stop_token.stop_requested() && !entry.domain->NeedsRecovery()) {
					return true;
				}
				throw;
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
				} else if (busy) {
					changed.wait(guard, [&] { return stopping || !busy; });
					if (!stopping) {
						continue;
					}
				} else {
					auto until = SparseDeleteWaits::Clock::now() + std::chrono::seconds(1);
					if (!wake) {
						for (const auto &item : entries) {
							until = std::min(until, item->next_check);
						}
					}
					changed.wait_until(guard, until, [&] { return stopping || (!busy && wake); });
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
				if (entry->next_check <= SparseDeleteWaits::Clock::now()) {
					entry->check_due = true;
				}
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
void BaseMaintenanceRegistration::ScheduleMaintenance(TableId table, TabletId tablet,
                                                      const CompactionOptions &options) {
	auto &owner = *state->owner->state;
	auto &entry = *state->entry;
	if (entry.read_only || !options.max_groups || !options.max_groups_examined || !options.max_input_bytes ||
	    !options.max_write_batch_bytes || options.max_workspace_bytes <= 65536 || !options.max_output_bytes ||
	    !options.rewrite_batch_rows ||
	    (options.mode != CompactionMode::kAutomatic && options.mode != CompactionMode::kRewriteRows)) {
		throw InvalidInputException("Invalid explicit maintenance limits or read-only domain");
	}
	owner.CheckScope(entry, {table, tablet});
	std::lock_guard<std::mutex> guard(owner.mutex);
	auto control = owner.Control(entry, {table, tablet});
	if (control->stop_waiters || entry.stop.stop_requested()) {
		throw TransactionException("Explicit maintenance is stopping");
	}
	if (control->pending) {
		control->rerun = true;
		control->enabled = true;
	} else {
		std::stop_source fresh;
		entry.requests.insert({table, tablet});
		control->stop = std::move(fresh);
		control->initial = control->slice = options;
		control->stats = {};
		control->error_type = ExceptionType::INVALID;
		control->rerun = false;
		control->enabled = true;
		control->pending = true;
	}
	owner.wake = true;
	owner.changed.notify_all();
}
CompactionStats BaseMaintenanceRegistration::WaitForMaintenance(TableId table, TabletId tablet) {
	auto &owner = *state->owner->state;
	auto &entry = *state->entry;
	std::unique_lock<std::mutex> guard(owner.mutex);
	const auto found = entry.debt_controls.find({table, tablet});
	if (found == entry.debt_controls.end()) {
		guard.unlock();
		owner.CheckScope(entry, {table, tablet});
		return {};
	}
	const auto control = found->second;
	while (control->pending) {
		guard.unlock();
		owner.Assist();
		guard.lock();
		owner.changed.wait_for(guard, std::chrono::milliseconds(10), [&] { return !control->pending; });
	}
	if (control->error_type != ExceptionType::INVALID) {
		ErrorData(control->error_type, control->error.data()).Throw();
	}
	return control->stats;
}
std::chrono::steady_clock::time_point BaseMaintenanceRegistration::NextRewriteCheck() const {
	std::lock_guard<std::mutex> guard(state->owner->state->mutex);
	return state->entry->next_check;
}
void BaseMaintenanceRegistration::StopMaintenance(TableId table, TabletId tablet) {
	auto &owner = *state->owner->state;
	auto &entry = *state->entry;
	std::unique_lock<std::mutex> guard(owner.mutex);
	const MaintenanceScope scope {table, tablet};
	if (!entry.debt_controls.count(scope)) {
		guard.unlock();
		if (!owner.TableExists(entry, table)) {
			return;
		}
		owner.CheckScope(entry, scope);
		guard.lock();
	}
	const auto control = owner.Control(entry, scope);
	control->enabled = false;
	control->rerun = false;
	++control->stop_waiters;
	control->stop.request_stop();
	if (entry.running_debt == scope) {
		entry.debt_stop.request_stop();
	} else if (control->pending) {
		control->pending = false;
		entry.requests.erase(scope);
		control->Fail(ExceptionType::INTERRUPT, "Explicit maintenance cancelled before execution");
	}
	while (entry.running_debt == scope) {
		guard.unlock();
		owner.Assist();
		guard.lock();
		owner.changed.wait_for(guard, std::chrono::milliseconds(10), [&] { return entry.running_debt != scope; });
	}
	--control->stop_waiters;
	owner.changed.notify_all();
}
BaseMaintenanceRegistration::~BaseMaintenanceRegistration() {
	state->owner->state->Remove(state->entry);
}

} // namespace rocks_storage
} // namespace duckdb
