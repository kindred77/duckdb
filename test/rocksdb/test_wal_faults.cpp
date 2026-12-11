#include "storage_test_helpers.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/rocksdb/native_delta_options.hpp"
#include "duckdb/rocksdb/rocks_transaction_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "rocksdb/file_system.h"
#include "../../extension/rocksdb/storage/base_maintenance.hpp"
#include "../../extension/rocksdb/storage/host_native_resources.hpp"
#include "duckdb/main/config.hpp"
#include <chrono>
#include <thread>
#include <condition_variable>
#include <mutex>

#include <atomic>
#include <memory>

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

namespace {
enum class FaultMode : uint8_t { NONE, BEFORE_APPEND, AFTER_DURABLE_SYNC, PAUSE_BEFORE_APPEND };
struct WalFault {
	std::atomic<FaultMode> mode {FaultMode::NONE};
	std::atomic<uint64_t> blocked_appends {0};
	std::atomic<uint64_t> durable_sync_errors {0};
	std::mutex pause_mutex;
	std::condition_variable pause_changed;
	bool paused = false, released = false;
	void Release() {
		std::lock_guard<std::mutex> guard(pause_mutex);
		released = true;
		pause_changed.notify_all();
	}
};

class FaultWalFile final : public rocksdb::FSWritableFileWrapper {
public:
	FaultWalFile(std::unique_ptr<rocksdb::FSWritableFile> file, std::shared_ptr<WalFault> fault)
	    : FSWritableFileWrapper(file.get()), owner(std::move(file)), fault(std::move(fault)) {
	}
	rocksdb::IOStatus Append(const rocksdb::Slice &data, const rocksdb::IOOptions &options,
	                         rocksdb::IODebugContext *debug) override {
		if (BlockAppend()) {
			return rocksdb::IOStatus::IOError("Injected WAL append failure before underlying write");
		}
		return target()->Append(data, options, debug);
	}
	rocksdb::IOStatus Append(const rocksdb::Slice &data, const rocksdb::IOOptions &options,
	                         const rocksdb::DataVerificationInfo &verification,
	                         rocksdb::IODebugContext *debug) override {
		if (BlockAppend()) {
			return rocksdb::IOStatus::IOError("Injected verified WAL append failure before underlying write");
		}
		return target()->Append(data, options, verification, debug);
	}
	rocksdb::IOStatus Sync(const rocksdb::IOOptions &options, rocksdb::IODebugContext *debug) override {
		return AfterSync(target()->Sync(options, debug));
	}
	rocksdb::IOStatus Fsync(const rocksdb::IOOptions &options, rocksdb::IODebugContext *debug) override {
		return AfterSync(target()->Fsync(options, debug));
	}

private:
	bool BlockAppend() {
		if (fault->mode.load() == FaultMode::PAUSE_BEFORE_APPEND) {
			std::unique_lock<std::mutex> guard(fault->pause_mutex);
			fault->paused = true;
			fault->pause_changed.notify_all();
			fault->pause_changed.wait(guard, [&] { return fault->released; });
			return false;
		}
		if (fault->mode.load() != FaultMode::BEFORE_APPEND) {
			return false;
		}
		++fault->blocked_appends;
		return true;
	}
	rocksdb::IOStatus AfterSync(rocksdb::IOStatus status) {
		if (status.ok() && fault->mode.load() == FaultMode::AFTER_DURABLE_SYNC) {
			++fault->durable_sync_errors;
			return rocksdb::IOStatus::IOError("Injected error after successful underlying WAL sync");
		}
		return status;
	}
	std::unique_ptr<rocksdb::FSWritableFile> owner;
	std::shared_ptr<WalFault> fault;
};

class FaultWalFileSystem final : public rocksdb::FileSystemWrapper {
public:
	explicit FaultWalFileSystem(std::shared_ptr<WalFault> fault)
	    : FileSystemWrapper(rocksdb::Env::Default()->GetFileSystem()), fault(std::move(fault)) {
	}
	const char *Name() const override {
		return "StorageWalFaultFileSystem";
	}
	rocksdb::IOStatus NewWritableFile(const std::string &path, const rocksdb::FileOptions &options,
	                                  std::unique_ptr<rocksdb::FSWritableFile> *result,
	                                  rocksdb::IODebugContext *debug) override {
		return Wrap(path, result, target()->NewWritableFile(path, options, result, debug));
	}
	rocksdb::IOStatus ReopenWritableFile(const std::string &path, const rocksdb::FileOptions &options,
	                                     std::unique_ptr<rocksdb::FSWritableFile> *result,
	                                     rocksdb::IODebugContext *debug) override {
		return Wrap(path, result, target()->ReopenWritableFile(path, options, result, debug));
	}
	rocksdb::IOStatus ReuseWritableFile(const std::string &path, const std::string &old_path,
	                                    const rocksdb::FileOptions &options,
	                                    std::unique_ptr<rocksdb::FSWritableFile> *result,
	                                    rocksdb::IODebugContext *debug) override {
		return Wrap(path, result, target()->ReuseWritableFile(path, old_path, options, result, debug));
	}

private:
	rocksdb::IOStatus Wrap(const std::string &path, std::unique_ptr<rocksdb::FSWritableFile> *result,
	                       rocksdb::IOStatus status) {
		if (status.ok() && path.ends_with(".log")) {
			*result = std::make_unique<FaultWalFile>(std::move(*result), fault);
		}
		return status;
	}
	std::shared_ptr<WalFault> fault;
};

NativeDeltaOptions Environment(const std::shared_ptr<WalFault> &fault) {
	auto fs = std::make_shared<FaultWalFileSystem>(fault);
	return {std::shared_ptr<rocksdb::Env>(rocksdb::NewCompositeEnv(fs))};
}

void SaveProof(FileSystem &fs, const string &name, const WalFault &fault, CommitOutcome outcome) {
	string bytes = "transaction_id,recovered_state,commit_version,blocked_appends,durable_sync_errors\n";
	bytes += std::to_string(outcome.transaction_id) + "," + std::to_string(uint32_t(outcome.state)) + "," +
	         std::to_string(outcome.commit_version) + "," + std::to_string(fault.blocked_appends.load()) + "," +
	         std::to_string(fault.durable_sync_errors.load()) + "\n";
	auto file = fs.OpenFile(TestCreatePath(name), FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE |
	                                                  FileFlags::FILE_FLAGS_EXCLUSIVE_CREATE);
	fs.Write(*file, bytes.data(), bytes.size(), 0);
	file->Sync();
}
} // namespace

TEST_CASE("DROP WAL faults recover range tombstones and table retirement atomically",
          "[rocks_drop_reclamation][rocks_wal_fault]") {
	for (auto mode : {FaultMode::BEFORE_APPEND, FaultMode::AFTER_DURABLE_SYNC}) {
		DuckDB db(nullptr);
		auto &fs = FileSystem::GetFileSystem(*db.instance);
		auto &manager = BufferManager::GetBufferManager(*db.instance);
		auto fault = std::make_shared<WalFault>();
		const auto native = Environment(fault);
		const auto root = TestCreatePath(mode == FaultMode::BEFORE_APPEND ? "drop-wal-before" : "drop-wal-after");
		TableId table;
		CommitOutcome uncertain;
		BaseFileRef file;
		{
			StorageDomain domain(fs, manager, root, 1, {}, native);
			table = Seed(domain);
			{
				auto insert = domain.Begin();
				insert->BeginStatement();
				DataChunk input;
				Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
				insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
				insert->FinishStatement();
				REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
			}
			FlushBase(domain, table);
			file = domain.CaptureSnapshot()->BaseFiles(table, 1)[0];
			auto old = domain.CaptureSnapshot();
			auto dropping = domain.Begin();
			dropping->BeginStatement();
			DataChunk extra;
			Rows(extra, manager.GetBufferAllocator(), {{3, 30}});
			dropping->Stage(table, 1, MutationKind::INSERT, extra, BOTH);
			dropping->FinishStatement();
			REQUIRE(dropping->BaseFiles(table, 1, 2).empty());
			auto private_view = make_uniq<StorageSnapshot>(*dropping);
			dropping->BeginStatement();
			dropping->DropTable(table);
			dropping->FinishStatement();
			auto prepared = dropping->PrepareCommit();
			fault->mode = mode;
			uncertain = dropping->Commit(*prepared);
			REQUIRE(uncertain.state == CommitState::UNKNOWN);
			REQUIRE(domain.NeedsRecovery());
			REQUIRE(old->Read(table, 1, 1, 0, 2, BOTH).data.size() == 2);
			REQUIRE(private_view->Read(table, 1, 1, 0, 2, BOTH).data.size() == 2);
			REQUIRE(private_view->Read(table, 1, 2, 0, 1, BOTH).data.size() == 1);
		}
		fault->mode = FaultMode::NONE;
		StorageDomain reopened(fs, manager, root, 1, {}, native);
		const auto outcome = reopened.ResolveCommit(uncertain.transaction_id);
		if (mode == FaultMode::BEFORE_APPEND) {
			REQUIRE(fault->blocked_appends.load() > 0);
			REQUIRE(outcome.state == CommitState::REJECTED);
			REQUIRE(reopened.CaptureSnapshot()->Read(table, 1, 1, 0, 2, BOTH).data.size() == 2);
			REQUIRE(reopened.Reclaim() == 0);
			REQUIRE(fs.FileExists(fs.JoinPath(root, file.relative_locator)));
		} else {
			REQUIRE(fault->durable_sync_errors.load() > 0);
			REQUIRE(outcome.state == CommitState::COMMITTED);
			REQUIRE(reopened.CaptureSnapshot()->Tables().empty());
			REQUIRE(reopened.Reclaim() == 1);
			REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, file.relative_locator)));
		}
	}
}

TEST_CASE("Dropped manifest queue conversion recovers from uncertain WAL cleanup",
          "[rocks_drop_reclamation][rocks_wal_fault]") {
	for (auto mode : {FaultMode::BEFORE_APPEND, FaultMode::AFTER_DURABLE_SYNC}) {
		DuckDB db(nullptr);
		auto &fs = FileSystem::GetFileSystem(*db.instance);
		auto &manager = BufferManager::GetBufferManager(*db.instance);
		auto fault = std::make_shared<WalFault>();
		const auto native = Environment(fault);
		const auto root = TestCreatePath(mode == FaultMode::BEFORE_APPEND ? "drop-queue-before" : "drop-queue-after");
		BaseFileRef file;
		{
			StorageDomain domain(fs, manager, root, 1, {}, native);
			const auto table = Seed(domain);
			{
				auto insert = domain.Begin();
				insert->BeginStatement();
				DataChunk input;
				Rows(input, manager.GetBufferAllocator(), {{1, 10}});
				insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
				insert->FinishStatement();
				REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
			}
			FlushBase(domain, table);
			file = domain.CaptureSnapshot()->BaseFiles(table, 1)[0];
			{
				auto dropping = domain.Begin();
				dropping->BeginStatement();
				dropping->DropTable(table);
				dropping->FinishStatement();
				REQUIRE(Commit(*dropping).state == CommitState::COMMITTED);
			}
			fault->mode = mode;
			REQUIRE_THROWS(domain.Reclaim());
			REQUIRE(domain.NeedsRecovery());
			REQUIRE(fs.FileExists(fs.JoinPath(root, file.relative_locator)));
		}
		fault->mode = FaultMode::NONE;
		StorageDomain reopened(fs, manager, root, 1, {}, native);
		REQUIRE(reopened.CaptureSnapshot()->Tables().empty());
		REQUIRE(reopened.Reclaim() == 1);
		REQUIRE(reopened.Reclaim() == 0);
		REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, file.relative_locator)));
		REQUIRE((mode == FaultMode::BEFORE_APPEND ? fault->blocked_appends.load() : fault->durable_sync_errors.load()) >
		        0);
	}
}

TEST_CASE("Compaction and relocation WAL faults preserve their distinct source semantics",
          "[rocks_compaction][rocks_wal_fault][rocks_base_relocation_wal][rocks_compaction_selection_wal]") {
	bool relocate = false, packed = false, multiple = false, selected = false;
	SECTION("row rewrite absorbs the Delta") {
	}
	SECTION("row rewrite packs multiple complete RGs") {
		packed = true;
	}
	SECTION("row rewrite merges external and pending input RGs") {
		multiple = true;
	}
	SECTION("original bounded selection publishes a row rewrite") {
		selected = true;
	}
	SECTION("pure relocation keeps the Delta") {
		relocate = true;
	}
	for (auto mode : {FaultMode::BEFORE_APPEND, FaultMode::AFTER_DURABLE_SYNC}) {
		DuckDB db(nullptr);
		auto &fs = FileSystem::GetFileSystem(*db.instance);
		auto &manager = BufferManager::GetBufferManager(*db.instance);
		auto &allocator = manager.GetBufferAllocator();
		auto fault = std::make_shared<WalFault>();
		const auto native = Environment(fault);
		const auto root = TestCreatePath(string(relocate   ? "relocate-wal-"
		                                        : selected ? "selected-compact-wal-"
		                                        : packed   ? "packed-compact-wal-"
		                                                   : "compact-wal-") +
		                                 (mode == FaultMode::BEFORE_APPEND ? "before" : "after"));
		StorageOptions options;
		options.rowgroup_max_rows = multiple ? 4 : packed ? 1 : 65536;
		TableId table;
		CommitOutcome uncertain;
		BaseFileRef file, old_file;
		uint64_t old_commit_ms;
		{
			StorageDomain domain(fs, manager, root, 1, options, native);
			table = Seed(domain);
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk input;
			Rows(input, allocator, {{1, 10}, {2, std::nullopt}});
			insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
			FlushBase(domain, table);
			if (multiple) {
				auto second = domain.Begin();
				second->BeginStatement();
				DataChunk rows;
				Rows(rows, allocator, {{3, 30}, {4, 40}});
				second->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
				second->FinishStatement();
				REQUIRE(Commit(*second).state == CommitState::COMMITTED);
			}
			old_file = domain.CaptureSnapshot()->BaseFiles(table, 1)[0];
			const auto state = domain.CaptureSnapshot()->GetBaseFileState(old_file, 1);
			REQUIRE(state->level == BaseFileLevel::L0);
			old_commit_ms = state->commit_ms;
			const auto target = *domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
			auto update = domain.Begin();
			update->BeginStatement();
			DataChunk value;
			value.Initialize(allocator, {LogicalType::BIGINT});
			FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(100);
			update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
			update->FinishStatement();
			REQUIRE(Commit(*update).state == CommitState::COMMITTED);
			auto maintenance = domain.Begin();
			maintenance->BeginStatement();
			if (relocate) {
				const std::array<RowGroupId, 1> selected {1};
				maintenance->StageBaseRelocation(table, 1, selected);
			} else {
				CompactionOptions limits {CompactionMode::kRewriteRows};
				limits.rewrite_batch_rows = packed ? 1 : 1024;
				if (selected) {
					const auto result = maintenance->StageNextCompaction(table, 1, limits);
					REQUIRE(result.row_rewrites == 1);
					REQUIRE(result.next_group_id == 1);
				} else if (multiple) {
					limits.max_groups = 2;
					const std::array<RowGroupId, 2> inputs {1, 2};
					maintenance->StageCompaction(table, 1, inputs, limits);
				} else {
					maintenance->StageCompaction(table, 1, 1, limits);
				}
			}
			maintenance->FinishStatement();
			const auto output = *maintenance->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
			file = maintenance->BaseFiles(table, 1, output.location.row_group_id).back();
			auto prepared = maintenance->PrepareCommit();
			fault->mode = mode;
			uncertain = maintenance->Commit(*prepared);
			REQUIRE(uncertain.state == CommitState::UNKNOWN);
			REQUIRE(domain.NeedsRecovery());
			REQUIRE_THROWS(domain.CaptureSnapshot());
		}
		fault->mode = FaultMode::NONE;
		StorageDomain reopened(fs, manager, root, 1, options, native);
		const auto outcome = reopened.ResolveCommit(uncertain.transaction_id);
		auto snapshot = reopened.CaptureSnapshot();
		const auto current_group = snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id;
		const bool installed_packed = packed && mode == FaultMode::AFTER_DURABLE_SYNC;
		auto result = snapshot->Read(table, 1, current_group, 0, installed_packed ? 1 : 2, BOTH);
		REQUIRE(result.data.size() == (installed_packed ? 1 : 2));
		REQUIRE(result.data.data[1].Values<int64_t>()[0].GetValue() == 100);
		const auto second = snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(2)))->location;
		auto second_result = snapshot->Read(table, 1, second.row_group_id, second.ordinal, 1, BOTH);
		REQUIRE(second_result.data.GetValue(1, 0).IsNull());
		if (installed_packed) {
			REQUIRE(second.row_group_id != current_group);
			REQUIRE(snapshot->BaseFiles(table, 1, second.row_group_id).at(0) == file);
			REQUIRE(snapshot->GetBaseFileState(file, 1)->references == 2);
		}
		if (multiple) {
			for (int64_t key : {3, 4}) {
				const auto location = snapshot->Lookup(table, 1, EncodePrimaryKey(key))->location;
				REQUIRE(snapshot->Read(table, 1, location.row_group_id, location.ordinal, 1, BOTH)
				            .data.GetValue(1, 0)
				            .GetValue<int64_t>() == key * 10);
				REQUIRE(location.row_group_id == (mode == FaultMode::AFTER_DURABLE_SYNC ? current_group : 2));
			}
			REQUIRE((snapshot->GetPendingBaseBytes() == 0) == (mode == FaultMode::AFTER_DURABLE_SYNC));
		}
		const auto previous = snapshot->GetBaseFileState(old_file, 1);
		REQUIRE(previous->commit_ms == old_commit_ms);
		REQUIRE(previous->level == BaseFileLevel::L0);
		if (mode == FaultMode::BEFORE_APPEND) {
			REQUIRE(fault->blocked_appends.load() > 0);
			REQUIRE(outcome.state == CommitState::REJECTED);
			REQUIRE(previous->references == 1);
			REQUIRE_FALSE(snapshot->GetBaseFileState(file, 1));
			REQUIRE(snapshot->BaseFiles(table, 1, current_group).size() == 1);
			REQUIRE(snapshot->BaseFiles(table, 1, current_group)[0] == old_file);
			REQUIRE(result.metrics.delta_records > 0);
			REQUIRE(reopened.Reclaim() == 0);
			REQUIRE(fs.FileExists(fs.JoinPath(root, old_file.relative_locator)));
		} else {
			REQUIRE(fault->durable_sync_errors.load() > 0);
			REQUIRE(outcome.state == CommitState::COMMITTED);
			REQUIRE(previous->references == 0);
			const auto installed = snapshot->GetBaseFileState(file, 1);
			REQUIRE(installed->level == BaseFileLevel::L1);
			REQUIRE(installed->commit_ms > 0);
			REQUIRE(snapshot->BaseFiles(table, 1, current_group).size() == 1);
			REQUIRE(snapshot->BaseFiles(table, 1, current_group)[0] == file);
			REQUIRE((result.metrics.delta_records > 0) == relocate);
			REQUIRE((current_group == 1) == relocate);
			REQUIRE(reopened.Reclaim() == 1);
			REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, old_file.relative_locator)));
		}
		REQUIRE(fs.FileExists(fs.JoinPath(root, file.relative_locator)));
	}
}

TEST_CASE("Reclamation WAL cleanup failures replay without losing the live Base",
          "[rocks_reclamation][rocks_wal_fault]") {
	for (auto mode : {FaultMode::BEFORE_APPEND, FaultMode::AFTER_DURABLE_SYNC}) {
		DuckDB db(nullptr);
		auto &fs = FileSystem::GetFileSystem(*db.instance);
		auto &manager = BufferManager::GetBufferManager(*db.instance);
		auto fault = std::make_shared<WalFault>();
		const auto native = Environment(fault);
		const auto root = TestCreatePath(mode == FaultMode::BEFORE_APPEND ? "gc-wal-before" : "gc-wal-after");
		TableId table;
		BaseFileRef old_file, live_file;
		{
			StorageDomain domain(fs, manager, root, 1, {}, native);
			table = Seed(domain);
			{
				auto insert = domain.Begin();
				insert->BeginStatement();
				DataChunk input;
				Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
				insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
				insert->FinishStatement();
				REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
			}
			FlushBase(domain, table);
			old_file = domain.CaptureSnapshot()->BaseFiles(table, 1)[0];
			{
				auto maintenance = domain.Begin();
				maintenance->BeginStatement();
				maintenance->StageCompaction(table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows});
				maintenance->FinishStatement();
				REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
			}
			auto view = domain.CaptureSnapshot();
			const auto group = view->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id;
			live_file = view->BaseFiles(table, 1, group)[0];
			fault->mode = mode;
			REQUIRE_THROWS(domain.Reclaim());
			REQUIRE(domain.NeedsRecovery());
			REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, old_file.relative_locator)));
			REQUIRE(fs.FileExists(fs.JoinPath(root, live_file.relative_locator)));
		}
		fault->mode = FaultMode::NONE;
		StorageDomain reopened(fs, manager, root, 1, {}, native);
		REQUIRE(reopened.Reclaim() == (mode == FaultMode::BEFORE_APPEND ? 1 : 0));
		REQUIRE(reopened.Reclaim() == 0);
		auto view = reopened.CaptureSnapshot();
		const auto group = view->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id;
		auto result = view->Read(table, 1, group, 0, 2, BOTH);
		REQUIRE(result.data.data[1].Values<int64_t>()[1].GetValue() == 20);
	}
}

TEST_CASE("Storage actual WAL faults fence uncertain commits and reopen atomic pending Base Delta catalog receipts",
          "[rocks_wal_fault][rocks_snapshot]") {
	for (const auto mode : {FaultMode::BEFORE_APPEND, FaultMode::AFTER_DURABLE_SYNC}) {
		DuckDB db(nullptr);
		auto &fs = FileSystem::GetFileSystem(*db.instance);
		auto &manager = BufferManager::GetBufferManager(*db.instance);
		auto fault = std::make_shared<WalFault>();
		const auto options = Environment(fault);
		const auto name = mode == FaultMode::BEFORE_APPEND ? "wal-before" : "wal-after";
		const auto root = TestCreatePath(name);
		TableId table;
		CommitOutcome uncertain;
		{
			StorageDomain domain(fs, manager, root, 1, {}, options);
			table = Seed(domain, true);
			auto old = domain.CaptureSnapshot();
			auto transaction = domain.Begin();
			transaction->BeginStatement();
			DataChunk base;
			Rows(base, manager.GetBufferAllocator(), {{1, 10}, {2, std::nullopt}});
			transaction->Stage(table, 1, MutationKind::INSERT, base, BOTH);
			DataChunk delta;
			Rows(delta, manager.GetBufferAllocator(), {{3, 30}});
			transaction->Stage(table, 2, MutationKind::INSERT, delta, BOTH);
			transaction->SetCatalogRecord(table, string("atomic catalog payload"));
			transaction->SetCatalogName(0, "FaultTable", table);
			transaction->FinishStatement();
			REQUIRE(transaction->BaseFiles(table, 1).empty());
			auto prepared = transaction->PrepareCommit();
			fault->mode = mode;
			uncertain = transaction->Commit(*prepared);
			REQUIRE(uncertain.state == CommitState::UNKNOWN);
			REQUIRE(uncertain.transaction_id == prepared->TransactionId());
			REQUIRE(uncertain.commit_version == 0);
			REQUIRE(domain.NeedsRecovery());
			REQUIRE_THROWS(domain.CaptureSnapshot());
			REQUIRE_THROWS(domain.Begin());
			REQUIRE_THROWS(transaction->Commit(*prepared));
			const auto receipt = domain.ResolveCommit(uncertain.transaction_id);
			REQUIRE((receipt.state == CommitState::UNKNOWN || receipt.state == CommitState::COMMITTED));
			REQUIRE(old->RowGroups(table, 1).empty());
			REQUIRE_FALSE(old->CatalogRecord(table).has_value());
			REQUIRE_FALSE(old->CatalogName(0, "faulttable").has_value());
			transaction->Rollback();
		}
		// Keep the fault armed through Close: a failed buffered append must not be retried successfully on shutdown.
		fault->mode = FaultMode::NONE;
		StorageDomain reopened(fs, manager, root, 1, {}, options);
		const auto recovered = reopened.ResolveCommit(uncertain.transaction_id);
		auto snapshot = reopened.CaptureSnapshot();
		if (mode == FaultMode::BEFORE_APPEND) {
			REQUIRE(fault->blocked_appends.load() > 0);
			REQUIRE(recovered.state == CommitState::REJECTED);
			REQUIRE(snapshot->RowGroups(table, 1).empty());
			REQUIRE(snapshot->RowGroups(table, 2).empty());
			REQUIRE_FALSE(snapshot->CatalogRecord(table).has_value());
			REQUIRE_FALSE(snapshot->CatalogName(0, "faulttable").has_value());
		} else {
			REQUIRE(fault->durable_sync_errors.load() > 0);
			REQUIRE(recovered.state == CommitState::COMMITTED);
			REQUIRE(recovered.commit_version > 0);
			REQUIRE(snapshot->CatalogRecord(table) == string("atomic catalog payload"));
			REQUIRE(snapshot->CatalogName(0, "FAULTTABLE") == table);
			REQUIRE(snapshot->RowGroup(table, 1).row_count == 2);
			REQUIRE(snapshot->RowGroup(table, 2).row_count == 1);
			auto base = snapshot->Read(table, 1, 1, 0, 2, BOTH);
			REQUIRE(base.data.GetValue(1, 0).GetValue<int64_t>() == 10);
			REQUIRE(base.data.GetValue(1, 1).IsNull());
			REQUIRE(snapshot->Read(table, 2, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 30);
			REQUIRE(snapshot->BaseFiles(table, 1).empty());
		}
		SaveProof(fs, string(name) + "-proof.csv", *fault, recovered);
	}
}

TEST_CASE("Rocks native manager reports the actual uncertain WAL commit with a stable recoverable transaction ID",
          "[rocks_wal_fault][rocks_native_transaction]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &memory = BufferManager::GetBufferManager(*db.instance);
	auto fault = std::make_shared<WalFault>();
	const auto options = Environment(fault);
	const auto root = TestCreatePath("wal-native-manager");
	uint64_t id;
	{
		Connection connection(db);
		connection.BeginTransaction();
		auto &context = *connection.context;
		auto attached = DatabaseManager::Get(context).GetDatabase(context, "memory");
		REQUIRE(attached);
		auto domain = make_shared_ptr<StorageDomain>(fs, memory, root, 1, StorageOptions {}, options);
		RocksTransactionManager manager(*attached, domain);
		auto &transaction =
		    manager.StartTransaction(context.GetContext(), MetaTransaction::Get(context)).Cast<RocksTransaction>();
		transaction.SetReadWrite();
		transaction.Storage().BeginStatement();
		transaction.Storage().SetCatalogRecord(7, string("committed despite sync error"));
		transaction.Storage().FinishStatement();
		id = transaction.Storage().TransactionId();
		fault->mode = FaultMode::AFTER_DURABLE_SYNC;
		const auto result = manager.CommitTransaction(context, transaction);
		REQUIRE(result.HasError());
		REQUIRE(result.ExtraInfo().at("commit_state") == "UNKNOWN");
		REQUIRE(result.ExtraInfo().at("transaction_id") == std::to_string(id));
		REQUIRE(manager.ActiveTransactionCount() == 0);
		REQUIRE(domain->NeedsRecovery());
	}
	fault->mode = FaultMode::NONE;
	StorageDomain reopened(fs, memory, root, 1, {}, options);
	const auto recovered = reopened.ResolveCommit(id);
	REQUIRE(fault->durable_sync_errors.load() > 0);
	REQUIRE(recovered.state == CommitState::COMMITTED);
	REQUIRE(reopened.CaptureSnapshot()->CatalogRecord(7) == string("committed despite sync error"));
	SaveProof(fs, "wal-native-proof.csv", *fault, recovered);
}

TEST_CASE("Background Base UNKNOWN stops sending writes until the original domain is reopened",
          "[rocks_base_background_unknown]") {
	FaultMode mode = FaultMode::BEFORE_APPEND;
	SECTION("before underlying WAL append") {
	}
	SECTION("after durable underlying WAL sync") {
		mode = FaultMode::AFTER_DURABLE_SYNC;
	}
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB db(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto fault = std::make_shared<WalFault>();
	auto native = domain_detail::CreateHostNativeResources(manager);
	REQUIRE(native->SetEnvironmentBeforeOpen(Environment(fault).env).ok());
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.base_storage.flush_wait_ms = 1;
	const auto root = TestCreatePath("base-background-unknown-" + std::to_string(uint32_t(mode)));
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	const auto table = Seed(*domain);
	{
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	fault->mode = mode;
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(domain);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
	while (!domain->NeedsRecovery() && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(domain->NeedsRecovery());
	const auto attempts = domain->Metrics().write_attempts;
	std::this_thread::sleep_for(std::chrono::milliseconds(1200));
	REQUIRE(domain->Metrics().write_attempts == attempts);
	registration.reset();
	runtime.reset();
	domain.reset();
	fault->mode = FaultMode::NONE;
	domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	REQUIRE_FALSE(domain->NeedsRecovery());
	{
		auto view = domain->CaptureSnapshot();
		REQUIRE(view->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
		REQUIRE(view->GetPendingBaseStats(table, 1, 1).source_count == (mode == FaultMode::AFTER_DURABLE_SYNC ? 0 : 1));
		REQUIRE(view->BaseFiles(table, 1, 1).empty() == (mode == FaultMode::BEFORE_APPEND));
		REQUIRE(view->GetPendingBaseBytes() == view->GetPendingBaseStats(table, 1, 1).bytes);
		REQUIRE(view->GetPendingBaseBytes(table, 1) == view->GetPendingBaseBytes());
	}
}

TEST_CASE("Background fragmented Base UNKNOWN stops sending writes until the original domain is reopened",
          "[rocks_base_fragment_background_unknown][rocks_l0_background_unknown]") {
	const auto automatic_l0 = GENERATE(false, true);
	FaultMode mode = FaultMode::BEFORE_APPEND;
	SECTION("before underlying WAL append") {
	}
	SECTION("after durable underlying WAL sync") {
		mode = FaultMode::AFTER_DURABLE_SYNC;
	}
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB db(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto fault = std::make_shared<WalFault>();
	auto native = domain_detail::CreateHostNativeResources(manager);
	REQUIRE(native->SetEnvironmentBeforeOpen(Environment(fault).env).ok());
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	options.base_storage.fragmentation_min_bytes = 1;
	if (automatic_l0) {
		options.base_storage.l0_merge_min_bytes = 1;
	}
	const auto root = TestCreatePath("base-fragment-background-unknown-" + std::to_string(uint32_t(mode)) + "-" +
	                                 std::to_string(automatic_l0));
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	const auto table = Seed(*domain);
	for (int64_t key = 1; key <= 3; ++key) {
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{key, key * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		if (automatic_l0) {
			FlushBase(*domain, table, 1, RowGroupId(key));
		}
	}
	if (!automatic_l0) {
		FlushBase(*domain, table);
	}
	const auto source = domain->CaptureSnapshot()->BaseFiles(table, 1, 3).at(0);
	const auto location = domain->CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(3)))->location;
	if (!automatic_l0) {
		auto move = domain->Begin();
		move->BeginStatement();
		const std::array<RowGroupId, 2> groups {1, 2};
		CompactionOptions limits;
		limits.max_groups = 2;
		move->StageBaseRelocation(table, 1, groups, limits);
		move->FinishStatement();
		REQUIRE(Commit(*move).state == CommitState::COMMITTED);
	}
	fault->mode = mode;
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(domain);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
	while (!domain->NeedsRecovery() && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(domain->NeedsRecovery());
	const auto attempts = domain->Metrics().write_attempts;
	std::this_thread::sleep_for(std::chrono::milliseconds(1200));
	REQUIRE(domain->Metrics().write_attempts == attempts);
	registration.reset();
	runtime.reset();
	domain.reset();
	fault->mode = FaultMode::NONE;
	domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	REQUIRE_FALSE(domain->NeedsRecovery());
	{
		auto view = domain->CaptureSnapshot();
		REQUIRE(view->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
		REQUIRE(view->GetPendingBaseBytes() == 0);
		if (automatic_l0) {
			REQUIRE(view->GetL0BaseFileUsage(table, 1).files == (mode == FaultMode::BEFORE_APPEND ? 3 : 0));
		}
		const auto current = view->BaseFiles(table, 1, 3).at(0);
		REQUIRE((current == source) == (mode == FaultMode::BEFORE_APPEND));
		REQUIRE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(3)))->location == location);
		REQUIRE(view->Read(table, 1, 3, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 30);
		REQUIRE(view->GetBaseFileState(source, 1)->references == (mode == FaultMode::BEFORE_APPEND ? 1 : 0));
		if (mode == FaultMode::AFTER_DURABLE_SYNC) {
			REQUIRE(view->GetBaseFileState(current, 1)->level == BaseFileLevel::L1);
		}
	}
}

TEST_CASE("Unregister waits for an already submitted background commit and retains its merge lease",
          "[rocks_base_background_close]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB db(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto fault = std::make_shared<WalFault>();
	auto native = domain_detail::CreateHostNativeResources(manager);
	REQUIRE(native->SetEnvironmentBeforeOpen(Environment(fault).env).ok());
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.base_storage.flush_wait_ms = 1;
	auto domain = make_shared_ptr<StorageDomain>(FileSystem::GetFileSystem(*db.instance), manager,
	                                             TestCreatePath("base-background-close"), 1, options, backend);
	const auto table = Seed(*domain);
	{
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	struct ReleaseOnExit {
		std::shared_ptr<WalFault> fault;
		~ReleaseOnExit() {
			fault->Release();
		}
	};
	fault->mode = FaultMode::PAUSE_BEFORE_APPEND;
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(domain);
	ReleaseOnExit release {fault};
	bool entered;
	{
		std::unique_lock<std::mutex> guard(fault->pause_mutex);
		entered = fault->pause_changed.wait_for(guard, std::chrono::seconds(8), [&] { return fault->paused; });
	}
	if (!entered) {
		fault->Release();
		registration.reset();
		FAIL("Background commit did not enter the WAL append gate");
	}
	std::atomic<bool> closing_started {false}, unregistered {false};
	struct ClosingThread {
		std::thread thread;
		std::shared_ptr<WalFault> fault;
		~ClosingThread() {
			fault->Release();
			if (thread.joinable()) {
				thread.join();
			}
		}
	} closing {std::thread([&] {
		           closing_started = true;
		           registration.reset();
		           unregistered = true;
	           }),
	           fault};
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
	while (!closing_started && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	const auto waited = !unregistered.load();
	const auto held = native->stats().active_merges;
	fault->Release();
	closing.thread.join();
	REQUIRE(closing_started);
	REQUIRE(waited);
	REQUIRE(held == 1);
	REQUIRE(unregistered);
	runtime.reset();
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE_FALSE(domain->NeedsRecovery());
	auto view = domain->CaptureSnapshot();
	REQUIRE_FALSE(view->BaseFiles(table, 1, 1).empty());
	REQUIRE(view->GetPendingBaseStats(table, 1, 1).source_count == 0);
	REQUIRE(view->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
}

TEST_CASE("Pending hard wait is woken by original UNKNOWN and never submits its own WAL batch",
          "[rocks_pending_pressure_hard_wal][rocks_wal_fault]") {
	for (auto mode : {FaultMode::BEFORE_APPEND, FaultMode::AFTER_DURABLE_SYNC}) {
		DuckDB db(nullptr);
		auto &manager = BufferManager::GetBufferManager(*db.instance);
		auto &fs = FileSystem::GetFileSystem(*db.instance);
		auto fault = std::make_shared<WalFault>();
		migration::NativeResourceOptions resources;
		resources.pending_tablet_soft_bytes = 438;
		resources.pending_tablet_hard_bytes = 584;
		resources.pending_tablet_resume_bytes = 146;
		auto native = domain_detail::CreateHostNativeResources(manager, resources);
		REQUIRE(native->SetEnvironmentBeforeOpen(Environment(fault).env).ok());
		NativeDeltaOptions backend;
		backend.native_resources = native;
		StorageOptions options;
		options.rowgroup_max_rows = 1;
		const auto root = TestCreatePath("pending-hard-wal-" + std::to_string(uint32_t(mode)));
		auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
		const auto table = Seed(*domain);
		auto stage = [&](int64_t key) {
			auto insert = domain->Begin();
			insert->BeginStatement();
			DataChunk row;
			Rows(row, manager.GetBufferAllocator(), {{key, key * 10}});
			insert->Stage(table, 1, MutationKind::INSERT, row, BOTH);
			insert->FinishStatement();
			return insert;
		};
		for (int64_t key : {1, 2, 3}) {
			auto insert = stage(key);
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		auto insert = stage(4);
		auto prepared = insert->PrepareCommit();
		std::stop_source stop;
		std::mutex lock;
		std::condition_variable changed;
		idx_t checks = 0;
		bool done = false;
		std::exception_ptr error;
		std::thread writer([&] {
			try {
				insert->Commit(*prepared, stop.get_token(), [&] {
					std::lock_guard<std::mutex> guard(lock);
					++checks;
					changed.notify_all();
				});
			} catch (...) {
				error = std::current_exception();
			}
			std::lock_guard<std::mutex> guard(lock);
			done = true;
			changed.notify_all();
		});
		struct Join {
			std::thread &writer;
			std::stop_source &stop;
			~Join() {
				stop.request_stop();
				if (writer.joinable()) {
					writer.join();
				}
			}
		} join {writer, stop};
		{
			std::unique_lock<std::mutex> guard(lock);
			REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done || checks >= 2; }));
			REQUIRE_FALSE(done);
		}
		auto flush = domain->Begin();
		flush->BeginStatement();
		flush->StageBaseFlush(table, 1, 1);
		flush->FinishStatement();
		auto flushing = flush->PrepareCommit();
		const auto attempts = domain->Metrics().write_attempts;
		fault->mode = mode;
		REQUIRE(flush->Commit(*flushing).state == CommitState::UNKNOWN);
		{
			std::unique_lock<std::mutex> guard(lock);
			REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done; }));
		}
		writer.join();
		REQUIRE(error);
		REQUIRE_THROWS_MATCHES(std::rethrow_exception(error), std::exception,
		                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("requires recovery")));
		REQUIRE(domain->Metrics().write_attempts == attempts + 1);
		prepared.reset();
		insert->Rollback();
		insert.reset();
		flushing.reset();
		flush.reset();
		domain.reset();
		fault->mode = FaultMode::NONE;
		domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
		REQUIRE_FALSE(domain->NeedsRecovery());
		auto view = domain->CaptureSnapshot();
		REQUIRE(view->GetPendingBaseBytes(table, 1) == (mode == FaultMode::BEFORE_APPEND ? 438 : 292));
		REQUIRE_FALSE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(4))));
		REQUIRE(view->Read(table, 1, 3, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 30);
	}
}
