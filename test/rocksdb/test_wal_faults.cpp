#include "storage_test_helpers.hpp"
#include "bitmap_merge_test_helpers.hpp"
#include "../../extension/rocksdb/storage/bitmap_codec.h"
#include "bound_file_system.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/rocksdb/native_delta_options.hpp"
#include "duckdb/rocksdb/rocks_transaction_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "rocksdb/file_system.h"
#include "../../extension/rocksdb/storage/base_maintenance.hpp"
#include "../../extension/rocksdb/storage/host_native_resources.hpp"
#include "../../extension/rocksdb/storage/manifest_retirement.hpp"
#include "../../extension/rocksdb/storage/storage_domain_internal.hpp"
#include "duckdb/main/config.hpp"
#include <chrono>
#include <thread>
#include <condition_variable>
#include <mutex>

#include <atomic>
#include <memory>
#include <functional>
#include <future>

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

namespace {
enum class FaultMode : uint8_t {
	NONE,
	BEFORE_APPEND,
	AFTER_DURABLE_SYNC,
	PAUSE_BEFORE_APPEND,
	PAUSE_AFTER_DURABLE_SYNC,
	PAUSE_BEFORE_BASE_FILE_SYNC,
	PAUSE_AFTER_BASE_FILE_SYNC,
	PAUSE_AFTER_BASE_DIRECTORY_SYNC,
	PAUSE_AFTER_BASE_CATALOG_SYNC,
	PAUSE_BEFORE_BASE_REMOVE,
	PAUSE_AFTER_BASE_REMOVE,
	PAUSE_BEFORE_BASE_HEADER_SYNC,
	PAUSE_AFTER_BASE_HEADER_SYNC,
	PAUSE_BEFORE_BASE_PAYLOAD_WRITE,
	PAUSE_AFTER_BASE_PAYLOAD_WRITE,
	PAUSE_BEFORE_BASE_READ
};
struct WalFault {
	std::atomic<FaultMode> mode {FaultMode::NONE};
	std::atomic<uint64_t> successful_syncs_to_pass {0};
	std::atomic<uint64_t> blocked_appends {0};
	std::atomic<uint64_t> durable_sync_errors {0};
	std::mutex pause_mutex;
	std::condition_variable pause_changed;
	bool paused = false, released = false;
	std::function<void(FaultMode)> checkpoint;
	void Pause(FaultMode point) {
		std::unique_lock<std::mutex> guard(pause_mutex);
		paused = true;
		if (checkpoint) {
			checkpoint(point);
		}
		pause_changed.notify_all();
		pause_changed.wait(guard, [&] { return released; });
	}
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
		if (fault->successful_syncs_to_pass.load()) {
			return false;
		}

		if (fault->mode.load() == FaultMode::PAUSE_BEFORE_APPEND) {
			fault->Pause(FaultMode::PAUSE_BEFORE_APPEND);
			return false;
		}
		if (fault->mode.load() != FaultMode::BEFORE_APPEND) {
			return false;
		}
		++fault->blocked_appends;
		return true;
	}
	rocksdb::IOStatus AfterSync(rocksdb::IOStatus status) {
		auto pass = fault->successful_syncs_to_pass.load();
		while (status.ok() && pass) {
			if (fault->successful_syncs_to_pass.compare_exchange_weak(pass, pass - 1)) {
				return status;
			}
		}
		if (status.ok() && fault->mode.load() == FaultMode::PAUSE_AFTER_DURABLE_SYNC) {
			fault->Pause(FaultMode::PAUSE_AFTER_DURABLE_SYNC);
		}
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
			REQUIRE(reopened.Reclaim() == 1);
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
		REQUIRE(fs.FileExists(fs.JoinPath(root, file.relative_locator)) == (mode == FaultMode::AFTER_DURABLE_SYNC));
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

TEST_CASE("Background pending and debt Base UNKNOWN stops sending writes until the original domain is reopened",
          "[rocks_base_background_unknown][rocks_debt_background_unknown]") {
	const auto debt = GENERATE(false, true);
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
	const auto root =
	    TestCreatePath("base-background-unknown-" + std::to_string(uint32_t(mode)) + "-" + std::to_string(debt));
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
	if (debt) {
		FlushBase(*domain, table);
		auto update = domain->Begin();
		update->BeginStatement();
		const auto target = domain->CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).value();
		DataChunk values;
		values.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
		FlatVector::Writer<int64_t>(values.data[0], 1).WriteValue(777);
		update->Stage(table, 1, MutationKind::UPDATE, values, VALUE_ONLY, {&target, 1});
		update->FinishStatement();
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	}
	fault->successful_syncs_to_pass = 1;
	fault->mode = mode;
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(domain);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
	while (!domain->NeedsRecovery() && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(domain->NeedsRecovery());
	REQUIRE(fault->successful_syncs_to_pass.load() == 0);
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
		auto row = view->Read(table, 1, 1, 0, 1, BOTH);
		REQUIRE(row.data.GetValue(1, 0).GetValue<int64_t>() == (debt ? 777 : 10));
		if (debt) {
			REQUIRE(view->GetPendingBaseStats(table, 1, 1).source_count == 0);
			REQUIRE_FALSE(view->BaseFiles(table, 1, 1).empty());
			REQUIRE((row.metrics.delta_records > 0) == (mode == FaultMode::BEFORE_APPEND));
		} else {
			REQUIRE(view->GetPendingBaseStats(table, 1, 1).source_count ==
			        (mode == FaultMode::AFTER_DURABLE_SYNC ? 0 : 1));
			REQUIRE(view->BaseFiles(table, 1, 1).empty() == (mode == FaultMode::BEFORE_APPEND));
		}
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
	fault->successful_syncs_to_pass = 1;
	fault->mode = mode;
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(domain);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
	while (!domain->NeedsRecovery() && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(domain->NeedsRecovery());
	REQUIRE(fault->successful_syncs_to_pass.load() == 0);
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

TEST_CASE("Unregister waits for an already submitted background commit and retains its write admission",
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
	fault->successful_syncs_to_pass = 1;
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
	const auto write_charge = native->stats().write_headroom_in_use_bytes;
	fault->Release();
	closing.thread.join();
	REQUIRE(closing_started);
	REQUIRE(waited);
	REQUIRE(held == 0);
	REQUIRE(write_charge > 0);
	REQUIRE(unregistered);
	runtime.reset();
	REQUIRE(fault->successful_syncs_to_pass.load() == 0);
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

namespace {
void WriteWalProcessProof(FileSystem &fs, const string &path, string bytes) {
	auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE |
	                                  FileFlags::FILE_FLAGS_EXCLUSIVE_CREATE);
	fs.Write(*file, bytes.data(), bytes.size(), 0);
	file->Sync();
}
string ReadWalProcessProof(FileSystem &fs, const string &path) {
	auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	const auto size = file->GetFileSize();
	REQUIRE(size > 0);
	REQUIRE(size <= 65536);
	string bytes(idx_t(size), '\0');
	fs.Read(*file, bytes.data(), bytes.size(), 0);
	return bytes;
}
struct WalProcessFixture {
	TableId table;
	ObjectId record;
	uint64_t pending_before = 0, pending_group = 0;
	std::optional<BaseFileRef> old_file;
};
void StageWalProcessMutation(StorageTransaction &transaction, BufferManager &manager, TableId table, ObjectId record,
                             bool update_catalog) {
	const auto first = transaction.Lookup(table, 1, EncodePrimaryKey(int64_t(1))).value();
	const auto second = transaction.Lookup(table, 1, EncodePrimaryKey(int64_t(2))).value();
	DataChunk value;
	value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
	FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(100);
	transaction.Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&first, 1});
	DataChunk empty;
	transaction.Stage(table, 1, MutationKind::DELETE, empty, {}, {&second, 1});
	DataChunk row;
	Rows(row, manager.GetBufferAllocator(), {{3, 30}});
	transaction.Stage(table, 1, MutationKind::INSERT, row, BOTH);
	if (update_catalog) {
		transaction.SetCatalogRecord(record, string("candidate"));
	}
}
WalProcessFixture SeedWalProcess(StorageDomain &domain, BufferManager &manager, const string &operation) {
	WalProcessFixture result;
	{
		auto initial = domain.Begin();
		initial->BeginStatement();
		result.table = initial->CreateTable(Definition());
		result.record = initial->AllocateObjectId();
		initial->SetCatalogRecord(result.record, string("baseline"));
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		initial->Stage(result.table, 1, MutationKind::INSERT, input, BOTH);
		initial->FinishStatement();
		REQUIRE(Commit(*initial).state == CommitState::COMMITTED);
	}
	if (operation != "flush") {
		FlushBase(domain, result.table);
		result.old_file = domain.CaptureSnapshot()->BaseFiles(result.table, 1, 1).at(0);
	}
	if (operation != "mutation") {
		auto change = domain.Begin();
		change->BeginStatement();
		StageWalProcessMutation(*change, manager, result.table, result.record, false);
		change->FinishStatement();
		REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	}
	auto view = domain.CaptureSnapshot();
	result.pending_before = view->GetPendingBaseBytes(result.table, 1);
	result.pending_group = view->GetPendingBaseStats(result.table, 1, 1).bytes;
	return result;
}
int64_t WalProcessValue(const StorageSnapshot &view, TableId table, int64_t key) {
	const auto target = view.Lookup(table, 1, EncodePrimaryKey(key));
	REQUIRE(target);
	auto row = view.Read(table, 1, target->location.row_group_id, target->location.ordinal, 1, BOTH);
	REQUIRE(row.data.size() == 1);
	return row.data.GetValue(1, 0).GetValue<int64_t>();
}
void VerifyPublicationProcess(FileSystem &fs, BufferManager &manager, const string &root, const string &proof,
                              const string &verified, const string &operation, const string &phase) {
	const auto lines = StringUtil::Split(ReadWalProcessProof(fs, proof), '\n');
	REQUIRE(lines.size() >= 3);
	REQUIRE(lines[2] == "paused");
	const auto fields = StringUtil::Split(lines[1], ',');
	REQUIRE(fields.size() == 8);
	REQUIRE(fields[6] == phase);
	REQUIRE(fields[7] == operation);
	const auto transaction = std::stoull(fields[0]), table = std::stoull(fields[1]), record = std::stoull(fields[2]);
	const auto pending_before = std::stoull(fields[3]), pending_group = std::stoull(fields[4]);
	const auto output_group = std::stoull(fields[5]);
	const bool pressure = operation == "pressure";
	const bool flush = operation == "flush" || pressure;
	NativeDeltaOptions backend;
	unique_ptr<StorageDomain> other;
	TableId other_table = 0;
	uint64_t other_pending = 0;
	if (pressure) {
		const auto extra_lines = StringUtil::Split(ReadWalProcessProof(fs, proof + ".pressure.csv"), '\n');
		REQUIRE(extra_lines.size() >= 2);
		const auto extra = StringUtil::Split(extra_lines[1], ',');
		REQUIRE(extra.size() == 11);
		other_table = std::stoull(extra[0]);
		other_pending = std::stoull(extra[2]);
		migration::NativeResourceOptions limits;
		limits.pending_node_soft_bytes = 292;
		limits.pending_node_hard_bytes = 584;
		limits.pending_node_resume_bytes = 146;
		backend.native_resources = domain_detail::CreateHostNativeResources(manager, limits);
		other = make_uniq<StorageDomain>(fs, manager, root + ".other", 2, StorageOptions {}, backend);
		REQUIRE(other->ResolveCommit(std::stoull(extra[1])).state == CommitState::REJECTED);
		auto view = other->CaptureSnapshot();
		REQUIRE(view->GetPendingBaseBytes() == other_pending);
		REQUIRE(WalProcessValue(*view, other_table, 10) == 100);
		REQUIRE_FALSE(view->Lookup(other_table, 1, EncodePrimaryKey(int64_t(11))));
	}
	const bool reclaim = operation == "reclaim" || operation == "gc";
	const bool cleanup_installed = reclaim && phase == "after_sync";
	const bool installed = reclaim || phase == "after_sync";
	uint64_t pending = 0;
	idx_t reclaimed = 0;
	bool orphan_remains = false;
	{
		StorageDomain domain(fs, manager, root, 1, {}, backend);
		const auto outcome = domain.ResolveCommit(transaction);
		REQUIRE(outcome.state == (installed ? CommitState::COMMITTED : CommitState::REJECTED));
		REQUIRE((outcome.commit_version > 0) == installed);
		auto view = domain.CaptureSnapshot();
		const bool changed = installed || operation != "mutation";
		REQUIRE(WalProcessValue(*view, table, 1) == (changed ? 100 : 10));
		REQUIRE(bool(view->Lookup(table, 1, EncodePrimaryKey(int64_t(2)))) == !changed);
		REQUIRE(bool(view->Lookup(table, 1, EncodePrimaryKey(int64_t(3)))) == changed);
		if (changed) {
			REQUIRE(WalProcessValue(*view, table, 3) == 30);
		}
		REQUIRE(view->CatalogRecord(record) ==
		        std::optional<string>(operation == "mutation" && installed ? "candidate" : "baseline"));
		pending = view->GetPendingBaseBytes(table, 1);
		if (operation == "mutation") {
			REQUIRE((pending > pending_before) == installed);
		} else {
			REQUIRE(pending == pending_before - (flush && installed ? pending_group : 0));
		}
		const auto target = view->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).value();
		REQUIRE(target.location.row_group_id == ((operation == "rewrite" || reclaim) && installed ? output_group : 1));
		auto visible = view->Read(table, 1, target.location.row_group_id, 0,
		                          view->RowGroup(table, 1, target.location.row_group_id).row_count, BOTH);
		REQUIRE(visible.data.size() == (changed ? 1 : 2));
		if (operation != "mutation") {
			REQUIRE((visible.metrics.delta_records > 0) == !((operation == "rewrite" || reclaim) && installed));
		}
		std::optional<BaseFileRef> output;
		if (operation != "mutation") {
			output = DecodeBaseFileRef(ReadWalProcessProof(fs, proof + ".output.ref"));
			REQUIRE(fs.FileExists(fs.JoinPath(root, output->relative_locator)));
			const auto state = view->GetBaseFileState(*output, 1);
			REQUIRE(bool(state) == installed);
			if (state) {
				REQUIRE(state->references == 1);
			}
		}
		std::optional<BaseFileRef> old;
		if (!flush) {
			old = DecodeBaseFileRef(ReadWalProcessProof(fs, proof + ".old.ref"));
			const auto state = view->GetBaseFileState(*old, 1);
			REQUIRE(bool(state) == !cleanup_installed);
			if (state) {
				REQUIRE(state->references == ((operation == "rewrite" || reclaim) && installed ? 0 : 1));
			}
			if (reclaim) {
				REQUIRE(fs.FileExists(fs.JoinPath(root, old->relative_locator)) ==
				        (operation == "gc" && phase == "before_remove"));
			}
		}
		visible = {};
		view.reset();
		reclaimed = domain.Reclaim();
		if (reclaim) {
			REQUIRE(reclaimed == (cleanup_installed ? 0 : 1));
			REQUIRE(domain.Reclaim() == 0);
			REQUIRE_FALSE(domain.CaptureSnapshot()->GetBaseFileState(*old, 1));
		}
		if (!reclaim) {
			const bool removed_output = output && !installed;
			REQUIRE(reclaimed == (removed_output || (operation == "rewrite" && installed) ? 1 : 0));
			REQUIRE(domain.Reclaim() == 0);
			if (removed_output) {
				REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, output->relative_locator)));
			}
		}
		if (old) {
			REQUIRE(fs.FileExists(fs.JoinPath(root, old->relative_locator)) ==
			        !((operation == "rewrite" || reclaim) && installed));
		}
		if (output && installed) {
			REQUIRE(fs.FileExists(fs.JoinPath(root, output->relative_locator)));
		}
		orphan_remains = output && !installed && fs.FileExists(fs.JoinPath(root, output->relative_locator));
		REQUIRE_FALSE(orphan_remains);
		REQUIRE(WalProcessValue(*domain.CaptureSnapshot(), table, 1) == (changed ? 100 : 10));
		REQUIRE_FALSE(domain.NeedsRecovery());
		if (pressure) {
			auto native = backend.native_resources;
			REQUIRE(native->pending_node_bytes() == pending + other_pending);
			auto drain = domain.Begin();
			drain->BeginStatement();
			CompactionOptions drain_limits;
			drain_limits.max_groups = 64;
			drain->StageBaseFlush(table, 1, drain_limits, true);
			drain->FinishStatement();
			REQUIRE(Commit(*drain).state == CommitState::COMMITTED);
			drain.reset();
			REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == 0);
			REQUIRE(native->pending_node_bytes() == other_pending);
			auto retry = other->Begin();
			retry->BeginStatement();
			DataChunk row;
			Rows(row, manager.GetBufferAllocator(), {{11, 110}});
			retry->Stage(other_table, 1, MutationKind::INSERT, row, BOTH);
			retry->FinishStatement();
			REQUIRE(Commit(*retry).state == CommitState::COMMITTED);
			retry.reset();
			REQUIRE(WalProcessValue(*other->CaptureSnapshot(), other_table, 11) == 110);
			REQUIRE(other->CaptureSnapshot()->GetPendingBaseBytes() == other_pending * 2);
			REQUIRE(native->pending_node_bytes() == other_pending * 2);
			auto current = domain.CaptureSnapshot();
			REQUIRE(WalProcessValue(*current, table, 1) == 100);
			REQUIRE(WalProcessValue(*current, table, 3) == 30);
			REQUIRE_FALSE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
			REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id == 1);
			string paths;
			auto files = current->OpenBaseFileScan();
			while (const auto file = files->Next()) {
				REQUIRE(file->references > 0);
				paths += file->reference.relative_locator + "\n";
			}
			WriteWalProcessProof(fs, proof + ".live.paths", paths);
			WriteWalProcessProof(fs, proof + ".pressure.verified.csv",
			                     "other_receipt,first_pending,other_pending,node_pending,retry_receipt\nREJECTED,0," +
			                         std::to_string(other_pending * 2) + "," +
			                         std::to_string(native->pending_node_bytes()) + ",COMMITTED\n");
		}
	}
	if (pressure) {
		other.reset();
		REQUIRE(backend.native_resources->pending_node_bytes() == 0);
		REQUIRE(backend.native_resources->stats().active_iterators == 0);
		REQUIRE(backend.native_resources->stats().write_headroom_in_use_bytes == 0);
	}
	WriteWalProcessProof(fs, verified,
	                     string("status,receipt,pending_bytes,reclaimed,orphan_remains\nverified,") +
	                         (installed ? "COMMITTED" : "REJECTED") + "," + std::to_string(pending) + "," +
	                         std::to_string(reclaimed) + "," + std::to_string(orphan_remains) + "\n");
}
} // namespace

TEST_CASE("Rocks WAL process checkpoints preserve atomic recovery", "[rocks_wal_process_checkpoint][rocks_wal_fault]") {
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	const auto action = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_ACTION");
	const auto phase = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_PHASE");
	const auto operation = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_OPERATION");
	const auto root = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_ROOT");
	const auto proof = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_PROOF");
	const auto verified = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_VERIFIED");
	if (!action.empty()) {
		REQUIRE((phase == "before_append" || phase == "after_sync"));
		REQUIRE((operation == "mutation" || operation == "flush" || operation == "rewrite" || operation == "reclaim"));
		REQUIRE_FALSE(root.empty());
		REQUIRE_FALSE(proof.empty());
		if (action == "verify") {
			REQUIRE_FALSE(verified.empty());
			VerifyPublicationProcess(fs, manager, root, proof, verified, operation, phase);
			return;
		}
		REQUIRE(action == "write");
		REQUIRE_FALSE(fs.DirectoryExists(root));
		auto fault = std::make_shared<WalFault>();
		StorageOptions options;
		options.rowgroup_max_rows = 2;
		StorageDomain domain(fs, manager, root, 1, options, Environment(fault));
		const auto initial = SeedWalProcess(domain, manager, operation);
		auto candidate = domain.Begin();
		candidate->BeginStatement();
		if (operation == "mutation") {
			StageWalProcessMutation(*candidate, manager, initial.table, initial.record, true);
		} else if (operation == "flush") {
			candidate->StageBaseFlush(initial.table, 1, RowGroupId(1));
		} else {
			REQUIRE(candidate->StageNextCompaction(initial.table, 1).row_rewrites == 1);
		}
		candidate->FinishStatement();
		const auto output_group =
		    candidate->Lookup(initial.table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id;
		std::optional<BaseFileRef> output;
		if (operation != "mutation") {
			output = candidate->BaseFiles(initial.table, 1, output_group).back();
		}
		auto prepared = candidate->PrepareCommit();
		const auto transaction_id = prepared->TransactionId();
		if (operation == "reclaim") {
			REQUIRE(candidate->Commit(*prepared).state == CommitState::COMMITTED);
			prepared.reset();
			candidate.reset();
		}
		const auto point =
		    phase == "before_append" ? FaultMode::PAUSE_BEFORE_APPEND : FaultMode::PAUSE_AFTER_DURABLE_SYNC;
		fault->checkpoint = [&](FaultMode observed) {
			if (observed != point) {
				throw InternalException("Unexpected WAL checkpoint");
			}
			if (operation == "reclaim") {
				if (fs.FileExists(fs.JoinPath(root, initial.old_file->relative_locator)) ||
				    !fs.FileExists(fs.JoinPath(root, output->relative_locator))) {
					throw InternalException("GC WAL checkpoint requires deleted retired Base and retained live Base");
				}
			}
			if (initial.old_file) {
				WriteWalProcessProof(fs, proof + ".old.ref", EncodeBaseFileRef(*initial.old_file));
				WriteWalProcessProof(fs, proof + ".old.path", initial.old_file->relative_locator);
			}
			if (output) {
				WriteWalProcessProof(fs, proof + ".output.ref", EncodeBaseFileRef(*output));
				WriteWalProcessProof(fs, proof + ".output.path", output->relative_locator);
			}
			WriteWalProcessProof(
			    fs, proof,
			    "transaction_id,table_id,catalog_object,pending_before,pending_group,output_group,phase,operation\n" +
			        std::to_string(transaction_id) + "," + std::to_string(initial.table) + "," +
			        std::to_string(initial.record) + "," + std::to_string(initial.pending_before) + "," +
			        std::to_string(initial.pending_group) + "," + std::to_string(output_group) + "," + phase + "," +
			        operation + "\npaused\n");
		};
		fault->mode = point;
		if (operation == "reclaim") {
			domain.Reclaim();
		} else {
			candidate->Commit(*prepared);
		}
		FAIL("External WAL process checkpoint returned without termination");
	}
	REQUIRE(phase.empty());
	REQUIRE(operation.empty());
	REQUIRE(root.empty());
	REQUIRE(proof.empty());
	for (const auto point : {FaultMode::PAUSE_BEFORE_APPEND, FaultMode::PAUSE_AFTER_DURABLE_SYNC}) {
		auto fault = std::make_shared<WalFault>();
		std::atomic<uint32_t> checkpoints {0};
		fault->checkpoint = [&](FaultMode) {
			++checkpoints;
		};
		StorageOptions options;
		options.rowgroup_max_rows = 2;
		StorageDomain domain(fs, manager, TestCreatePath("wal-process-control-" + std::to_string(uint32_t(point))), 1,
		                     options, Environment(fault));
		const auto initial = SeedWalProcess(domain, manager, "mutation");
		auto candidate = domain.Begin();
		candidate->BeginStatement();
		StageWalProcessMutation(*candidate, manager, initial.table, initial.record, true);
		candidate->FinishStatement();
		auto prepared = candidate->PrepareCommit();
		fault->mode = point;
		std::exception_ptr error;
		CommitOutcome outcome {};
		std::thread writer([&] {
			try {
				outcome = candidate->Commit(*prepared);
			} catch (...) {
				error = std::current_exception();
			}
		});
		struct Join {
			std::thread &writer;
			std::shared_ptr<WalFault> fault;
			~Join() {
				fault->Release();
				if (writer.joinable()) {
					writer.join();
				}
			}
		} join {writer, fault};
		bool reached;
		{
			std::unique_lock<std::mutex> guard(fault->pause_mutex);
			reached = fault->pause_changed.wait_for(guard, std::chrono::seconds(2), [&] { return fault->paused; });
		}
		fault->Release();
		writer.join();
		fault->mode = FaultMode::NONE;
		if (error) {
			std::rethrow_exception(error);
		}
		REQUIRE(reached);
		REQUIRE(checkpoints.load() > 0);
		REQUIRE(outcome.state == CommitState::COMMITTED);
		REQUIRE(WalProcessValue(*domain.CaptureSnapshot(), initial.table, 1) == 100);
		REQUIRE_FALSE(domain.NeedsRecovery());
	}
}

TEST_CASE("Cross domain hard wait survives maintenance publication process checkpoints",
          "[rocks_pressure_process_checkpoint][rocks_wal_fault]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB host(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	const auto action = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_ACTION");
	const auto phase = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_PHASE");
	const auto root = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_ROOT");
	const auto proof = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_PROOF");
	const auto verified = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_VERIFIED");
	if (!action.empty()) {
		REQUIRE(FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_OPERATION") == "pressure");
		REQUIRE((phase == "before_append" || phase == "after_sync"));
		REQUIRE_FALSE(root.empty());
		REQUIRE_FALSE(proof.empty());
		if (action == "verify") {
			REQUIRE_FALSE(verified.empty());
			VerifyPublicationProcess(fs, manager, root, proof, verified, "pressure", phase);
			return;
		}
		REQUIRE(action == "write");
	} else {
		REQUIRE(phase.empty());
		REQUIRE(root.empty());
		REQUIRE(proof.empty());
	}
	const auto phases = action.empty() ? vector<string> {"before_append", "after_sync"} : vector<string> {phase};
	for (const auto &point_name : phases) {
		const auto path = action.empty() ? TestCreatePath("pressure-process-" + point_name) : root;
		REQUIRE_FALSE(fs.DirectoryExists(path));
		auto fault = std::make_shared<WalFault>();
		migration::NativeResourceOptions limits;
		limits.pending_node_soft_bytes = 292;
		limits.pending_node_hard_bytes = 584;
		limits.pending_node_resume_bytes = 146;
		auto native = domain_detail::CreateHostNativeResources(manager, limits);
		REQUIRE(native->SetEnvironmentBeforeOpen(Environment(fault).env).ok());
		NativeDeltaOptions backend;
		backend.native_resources = native;
		StorageOptions options;
		options.rowgroup_max_rows = 2;
		StorageDomain first(fs, manager, path, 1, options, backend);
		const auto initial = SeedWalProcess(first, manager, "flush");
		StorageDomain other(fs, manager, path + ".other", 2, options, backend);
		const auto other_table = Seed(other);
		{
			auto seed = other.Begin();
			seed->BeginStatement();
			DataChunk row;
			Rows(row, manager.GetBufferAllocator(), {{10, 100}});
			seed->Stage(other_table, 1, MutationKind::INSERT, row, BOTH);
			seed->FinishStatement();
			REQUIRE(Commit(*seed).state == CommitState::COMMITTED);
		}
		auto old = first.CaptureSnapshot(), other_old = other.CaptureSnapshot();
		const auto other_pending = other_old->GetPendingBaseBytes();
		const auto node_before = native->pending_node_bytes();
		REQUIRE(node_before == initial.pending_before + other_pending);
		auto growing = other.Begin();
		growing->BeginStatement();
		DataChunk row;
		Rows(row, manager.GetBufferAllocator(), {{11, 110}});
		growing->Stage(other_table, 1, MutationKind::INSERT, row, BOTH);
		growing->FinishStatement();
		auto waiting = growing->PrepareCommit();
		const auto other_transaction = waiting->TransactionId();
		const auto attempts = other.Metrics().write_attempts;
		std::stop_source stop;
		std::mutex mutex;
		std::condition_variable changed;
		idx_t checks = 0;
		bool done = false;
		std::exception_ptr waiting_error;
		std::thread writer([&] {
			try {
				growing->Commit(*waiting, stop.get_token(), [&] {
					std::lock_guard<std::mutex> guard(mutex);
					++checks;
					changed.notify_all();
				});
			} catch (...) {
				waiting_error = std::current_exception();
			}
			std::lock_guard<std::mutex> guard(mutex);
			done = true;
			changed.notify_all();
		});
		struct JoinWaiting {
			std::thread &writer;
			std::stop_source &stop;
			~JoinWaiting() {
				stop.request_stop();
				if (writer.joinable()) {
					writer.join();
				}
			}
		} join_waiting {writer, stop};
		{
			std::unique_lock<std::mutex> guard(mutex);
			REQUIRE(changed.wait_for(guard, std::chrono::seconds(3), [&] { return done || checks >= 3; }));
			REQUIRE_FALSE(done);
		}
		REQUIRE(native->PendingNodeStalled());
		REQUIRE(other.Metrics().write_attempts == attempts);
		auto candidate = first.Begin();
		candidate->BeginStatement();
		candidate->StageBaseFlush(initial.table, 1, RowGroupId(1));
		candidate->FinishStatement();
		const auto output = candidate->BaseFiles(initial.table, 1, 1).back();
		auto prepared = candidate->PrepareCommit();
		const auto transaction = prepared->TransactionId();
		const auto point =
		    point_name == "before_append" ? FaultMode::PAUSE_BEFORE_APPEND : FaultMode::PAUSE_AFTER_DURABLE_SYNC;
		std::atomic<idx_t> checkpoints {0};
		fault->checkpoint = [&](FaultMode observed) {
			if (observed != point) {
				throw InternalException("Unexpected pressure WAL checkpoint");
			}
			++checkpoints;
			idx_t before, paused_checks;
			{
				std::unique_lock<std::mutex> guard(mutex);
				before = checks;
				if (!changed.wait_for(guard, std::chrono::seconds(3), [&] { return done || checks >= before + 2; }) ||
				    done) {
					throw InternalException("Other domain must retain its hard wait across the WAL pause");
				}
				paused_checks = checks;
			}
			const auto current_attempts = other.Metrics().write_attempts;
			const auto held = native->stats().write_headroom_in_use_bytes;
			if (current_attempts != attempts || native->pending_node_bytes() != node_before || !held ||
			    WalProcessValue(*old, initial.table, 1) != 100 || WalProcessValue(*other_old, other_table, 10) != 100 ||
			    old->Lookup(initial.table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id != 1 ||
			    old->Lookup(initial.table, 1, EncodePrimaryKey(int64_t(1)))->location.ordinal != 0 ||
			    old->GetPendingBaseBytes() != initial.pending_before ||
			    other_old->Lookup(other_table, 1, EncodePrimaryKey(int64_t(11)))) {
				throw InternalException(
				    "Pressure checkpoint lost original snapshots, pending charges or write admission");
			}
			if (!action.empty()) {
				WriteWalProcessProof(fs, proof + ".output.ref", EncodeBaseFileRef(output));
				WriteWalProcessProof(fs, proof + ".output.path", output.relative_locator);
				WriteWalProcessProof(
				    fs, proof + ".pressure.csv",
				    "other_table,other_transaction,other_pending,node_before,node_paused,checks_before,checks_paused,"
				    "attempts_before,attempts_paused,write_headroom,old_views_valid\n" +
				        std::to_string(other_table) + "," + std::to_string(other_transaction) + "," +
				        std::to_string(other_pending) + "," + std::to_string(node_before) + "," +
				        std::to_string(native->pending_node_bytes()) + "," + std::to_string(before) + "," +
				        std::to_string(paused_checks) + "," + std::to_string(attempts) + "," +
				        std::to_string(current_attempts) + "," + std::to_string(held) + ",1\n");
				WriteWalProcessProof(fs, proof,
				                     "transaction_id,table_id,catalog_object,pending_before,pending_group,output_group,"
				                     "phase,operation\n" +
				                         std::to_string(transaction) + "," + std::to_string(initial.table) + "," +
				                         std::to_string(initial.record) + "," + std::to_string(initial.pending_before) +
				                         "," + std::to_string(initial.pending_group) + ",1," + point_name +
				                         ",pressure\npaused\n");
			}
		};
		fault->mode = point;
		if (!action.empty()) {
			candidate->Commit(*prepared);
			FAIL("External pressure checkpoint returned without termination");
		}
		std::exception_ptr maintenance_error;
		CommitOutcome outcome {};
		std::thread maintenance([&] {
			try {
				outcome = candidate->Commit(*prepared);
			} catch (...) {
				maintenance_error = std::current_exception();
			}
		});
		struct JoinMaintenance {
			std::thread &thread;
			std::shared_ptr<WalFault> fault;
			~JoinMaintenance() {
				fault->Release();
				if (thread.joinable()) {
					thread.join();
				}
			}
		} join_maintenance {maintenance, fault};
		bool reached;
		{
			std::unique_lock<std::mutex> guard(fault->pause_mutex);
			reached = fault->pause_changed.wait_for(guard, std::chrono::seconds(5), [&] { return fault->paused; });
		}
		fault->Release();
		maintenance.join();
		fault->mode = FaultMode::NONE;
		if (maintenance_error) {
			std::rethrow_exception(maintenance_error);
		}
		REQUIRE(reached);
		REQUIRE(checkpoints == 1);
		REQUIRE(outcome.state == CommitState::COMMITTED);
		stop.request_stop();
		writer.join();
		REQUIRE(waiting_error);
		REQUIRE_THROWS_MATCHES(std::rethrow_exception(waiting_error), std::exception,
		                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
		REQUIRE(other.Metrics().write_attempts == attempts);
		REQUIRE(first.CaptureSnapshot()->GetPendingBaseBytes() == initial.pending_before - initial.pending_group);
		REQUIRE(native->pending_node_bytes() == node_before - initial.pending_group);
		REQUIRE(WalProcessValue(*first.CaptureSnapshot(), initial.table, 1) == 100);
		REQUIRE_FALSE(other.CaptureSnapshot()->Lookup(other_table, 1, EncodePrimaryKey(int64_t(11))));
		REQUIRE(old->GetPendingBaseBytes() == initial.pending_before);
		REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
		waiting.reset();
		growing->Rollback();
	}
}

TEST_CASE("Node pending admission conservatively retains UNKNOWN growth until original recovery",
          "[rocks_pending_node_wal][rocks_wal_fault]") {
	for (const auto mode : {FaultMode::BEFORE_APPEND, FaultMode::AFTER_DURABLE_SYNC}) {
		DuckDB db(nullptr);
		auto &manager = BufferManager::GetBufferManager(*db.instance);
		auto &fs = FileSystem::GetFileSystem(*db.instance);
		auto fault = std::make_shared<WalFault>();
		auto native = domain_detail::CreateHostNativeResources(manager);
		REQUIRE(native->SetEnvironmentBeforeOpen(Environment(fault).env).ok());
		NativeDeltaOptions backend;
		backend.native_resources = native;
		const auto root = TestCreatePath("node-unknown-" + std::to_string(uint32_t(mode)));
		TableId table;
		{
			StorageDomain domain(fs, manager, root, 1, {}, backend);
			table = Seed(domain);
			auto transaction = domain.Begin();
			transaction->BeginStatement();
			DataChunk row;
			Rows(row, manager.GetBufferAllocator(), {{1, 10}});
			transaction->Stage(table, 1, MutationKind::INSERT, row, BOTH);
			transaction->FinishStatement();
			auto prepared = transaction->PrepareCommit();
			fault->mode = mode;
			REQUIRE(transaction->Commit(*prepared).state == CommitState::UNKNOWN);
			REQUIRE(domain.NeedsRecovery());
			REQUIRE(native->pending_node_bytes() == 146);
		}
		REQUIRE(native->pending_node_bytes() == 0);
		fault->mode = FaultMode::NONE;
		StorageDomain reopened(fs, manager, root, 1, {}, backend);
		const auto expected = mode == FaultMode::BEFORE_APPEND ? 0 : 146;
		REQUIRE(native->pending_node_bytes() == expected);
		REQUIRE(reopened.CaptureSnapshot()->GetPendingBaseBytes() == expected);
		REQUIRE(bool(reopened.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))) == (expected != 0));
	}
}

TEST_CASE("Node pressure retains uncertain flush debt across domains and old snapshot ownership",
          "[rocks_pending_node_unknown_flush][rocks_wal_fault]") {
	for (const auto mode : {FaultMode::BEFORE_APPEND, FaultMode::AFTER_DURABLE_SYNC}) {
		DuckDB host(nullptr);
		auto &manager = BufferManager::GetBufferManager(*host.instance);
		auto &fs = FileSystem::GetFileSystem(*host.instance);
		auto fault = std::make_shared<WalFault>();
		migration::NativeResourceOptions limits;
		limits.pending_node_soft_bytes = 292;
		limits.pending_node_hard_bytes = 584;
		limits.pending_node_resume_bytes = 146;
		auto native = domain_detail::CreateHostNativeResources(manager, limits);
		REQUIRE(native->SetEnvironmentBeforeOpen(Environment(fault).env).ok());
		NativeDeltaOptions backend;
		backend.native_resources = native;
		StorageOptions options;
		options.rowgroup_max_rows = 1;
		const auto suffix = std::to_string(uint32_t(mode));
		const auto root = TestCreatePath("node-unknown-flush-first-" + suffix);
		auto first = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
		StorageDomain second(fs, manager, TestCreatePath("node-unknown-flush-second-" + suffix), 2, options, backend);
		const auto a = Seed(*first), b = Seed(second);
		auto stage = [&](StorageDomain &domain, TableId table, int64_t key) {
			auto transaction = domain.Begin();
			transaction->BeginStatement();
			DataChunk row;
			Rows(row, manager.GetBufferAllocator(), {{key, key * 10}});
			transaction->Stage(table, 1, MutationKind::INSERT, row, BOTH);
			transaction->FinishStatement();
			return transaction;
		};
		for (int64_t key : {1, 2, 3}) {
			auto transaction = stage(*first, a, key);
			REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
		}
		auto old = first->CaptureSnapshot();
		REQUIRE(old->GetPendingBaseBytes() == 438);
		auto transaction = stage(second, b, 1);
		auto prepared = transaction->PrepareCommit();
		const auto attempts = second.Metrics().write_attempts;
		std::stop_source stop;
		std::mutex mutex;
		std::condition_variable changed;
		idx_t checks = 0;
		bool done = false;
		std::exception_ptr error;
		std::thread writer([&] {
			try {
				transaction->Commit(*prepared, stop.get_token(), [&] {
					std::lock_guard<std::mutex> guard(mutex);
					++checks;
					changed.notify_all();
				});
			} catch (...) {
				error = std::current_exception();
			}
			std::lock_guard<std::mutex> guard(mutex);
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
			std::unique_lock<std::mutex> guard(mutex);
			REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done || checks >= 2; }));
			REQUIRE_FALSE(done);
		}
		REQUIRE(native->PendingNodeStalled());
		auto flush = first->Begin();
		flush->BeginStatement();
		const vector<RowGroupId> groups {1, 2};
		CompactionOptions flush_limits;
		flush_limits.max_groups = 2;
		REQUIRE(flush->StageBaseFlush(a, 1, groups, flush_limits).row_groups == 2);
		flush->FinishStatement();
		auto flushing = flush->PrepareCommit();
		const auto receipt = flushing->TransactionId();
		fault->mode = mode;
		REQUIRE(flush->Commit(*flushing).state == CommitState::UNKNOWN);
		REQUIRE(first->NeedsRecovery());
		REQUIRE(native->pending_node_bytes() == 438);
		{
			std::unique_lock<std::mutex> guard(mutex);
			const auto target = checks + 2;
			REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done || checks >= target; }));
			REQUIRE_FALSE(done);
		}
		REQUIRE(second.Metrics().write_attempts == attempts);
		REQUIRE_FALSE(second.CaptureSnapshot()->Lookup(b, 1, EncodePrimaryKey(int64_t(1))));
		REQUIRE(old->GetPendingBaseBytes() == 438);
		for (RowGroupId group : {1, 2, 3}) {
			REQUIRE(old->BaseFiles(a, 1, group).empty());
			REQUIRE(old->Read(a, 1, group, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == int64_t(group * 10));
		}
		stop.request_stop();
		{
			std::unique_lock<std::mutex> guard(mutex);
			REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done; }));
		}
		writer.join();
		REQUIRE(error);
		REQUIRE_THROWS_MATCHES(std::rethrow_exception(error), std::exception,
		                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
		REQUIRE(second.Metrics().write_attempts == attempts);
		prepared.reset();
		transaction->Rollback();
		transaction.reset();
		flushing.reset();
		flush.reset();
		first.reset();
		REQUIRE(native->pending_node_bytes() == 438);
		old.reset();
		REQUIRE(native->pending_node_bytes() == 0);
		fault->mode = FaultMode::NONE;
		first = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
		const auto committed = mode == FaultMode::AFTER_DURABLE_SYNC;
		REQUIRE(first->ResolveCommit(receipt).state == (committed ? CommitState::COMMITTED : CommitState::REJECTED));
		REQUIRE(native->pending_node_bytes() == (committed ? 146 : 438));
		REQUIRE(first->CaptureSnapshot()->GetPendingBaseBytes() == (committed ? 146 : 438));
		if (!committed) {
			auto retry = first->Begin();
			retry->BeginStatement();
			retry->StageBaseFlush(a, 1, groups, flush_limits);
			retry->FinishStatement();
			REQUIRE(Commit(*retry).state == CommitState::COMMITTED);
		}
		REQUIRE(native->pending_node_bytes() == 146);
		auto growing = stage(second, b, 1);
		REQUIRE(Commit(*growing).state == CommitState::COMMITTED);
		REQUIRE(native->pending_node_bytes() == 292);
		auto current = first->CaptureSnapshot();
		REQUIRE(current->BaseFiles(a, 1, 1).at(0) == current->BaseFiles(a, 1, 2).at(0));
		for (int64_t key : {1, 2, 3}) {
			const auto location = current->Lookup(a, 1, EncodePrimaryKey(key))->location;
			REQUIRE(location.row_group_id == RowGroupId(key));
			REQUIRE(location.ordinal == 0);
			REQUIRE(WalProcessValue(*current, a, key) == key * 10);
		}
		REQUIRE_FALSE(first->NeedsRecovery());
		REQUIRE_FALSE(second.NeedsRecovery());
	}
}

namespace {
string NormalizeCheckpointPath(const string &path) {
	return StringUtil::Replace(path, "\\", "/");
}
FaultMode LocalCheckpointPoint(const string &phase) {
	if (phase == "before_file_sync") {
		return FaultMode::PAUSE_BEFORE_BASE_FILE_SYNC;
	}
	if (phase == "after_file_sync") {
		return FaultMode::PAUSE_AFTER_BASE_FILE_SYNC;
	}
	if (phase == "after_base_directory_sync") {
		return FaultMode::PAUSE_AFTER_BASE_DIRECTORY_SYNC;
	}
	if (phase == "after_catalog_directory_sync") {
		return FaultMode::PAUSE_AFTER_BASE_CATALOG_SYNC;
	}
	if (phase == "before_remove") {
		return FaultMode::PAUSE_BEFORE_BASE_REMOVE;
	}
	if (phase == "after_remove") {
		return FaultMode::PAUSE_AFTER_BASE_REMOVE;
	}
	throw InvalidInputException("Unknown local filesystem process checkpoint");
}
FaultMode CreationCheckpointPoint(const string &phase) {
	if (phase == "before_header_sync") {
		return FaultMode::PAUSE_BEFORE_BASE_HEADER_SYNC;
	}
	if (phase == "after_header_sync") {
		return FaultMode::PAUSE_AFTER_BASE_HEADER_SYNC;
	}
	if (phase == "before_registration_append") {
		return FaultMode::PAUSE_BEFORE_APPEND;
	}
	if (phase == "after_registration_sync") {
		return FaultMode::PAUSE_AFTER_DURABLE_SYNC;
	}
	if (phase == "before_payload") {
		return FaultMode::PAUSE_BEFORE_BASE_PAYLOAD_WRITE;
	}
	if (phase == "after_payload") {
		return FaultMode::PAUSE_AFTER_BASE_PAYLOAD_WRITE;
	}
	throw InvalidInputException("Unknown Base creation process checkpoint");
}

class CheckpointLocalFileSystem final : public LocalFileSystem {
public:
	CheckpointLocalFileSystem(string root, std::shared_ptr<WalFault> fault)
	    : root(NormalizeCheckpointPath(root)), fault(std::move(fault)) {
	}
	void Read(FileHandle &handle, void *buffer, int64_t bytes, idx_t offset) override {
		if (fault->mode.load() == FaultMode::PAUSE_BEFORE_BASE_READ && BaseObject(handle.GetPath()) &&
		    !read_seen.exchange(true)) {
			Pause(FaultMode::PAUSE_BEFORE_BASE_READ);
		}
		LocalFileSystem::Read(handle, buffer, bytes, offset);
	}
	void Write(FileHandle &handle, void *buffer, int64_t bytes, idx_t offset) override {
		const auto base = BaseObject(handle.GetPath());
		if (base) {
			output_object = *base;
		}
		const bool first = base && offset >= 64 && !payload_seen.exchange(true);
		if (first) {
			Pause(FaultMode::PAUSE_BEFORE_BASE_PAYLOAD_WRITE);
		}
		LocalFileSystem::Write(handle, buffer, bytes, offset);
		if (first) {
			++payload_writes;
			Pause(FaultMode::PAUSE_AFTER_BASE_PAYLOAD_WRITE);
		}
	}
	void FileSync(FileHandle &handle) override {
		const auto base = BaseObject(handle.GetPath());
		if (base) {
			output_object = *base;
			if (handle.GetFileSize() == 64) {
				Pause(FaultMode::PAUSE_BEFORE_BASE_HEADER_SYNC);
				LocalFileSystem::FileSync(handle);
				++header_syncs;
				Pause(FaultMode::PAUSE_AFTER_BASE_HEADER_SYNC);
				return;
			}
			Pause(FaultMode::PAUSE_BEFORE_BASE_FILE_SYNC);
		}
		LocalFileSystem::FileSync(handle);
		if (base) {
			++file_syncs;
			Pause(FaultMode::PAUSE_AFTER_BASE_FILE_SYNC);
		}
	}
	void DirectorySync(Context &context, const string &directory) override {
		if (armed.load() && NormalizeCheckpointPath(directory) == root && reject_catalog_sync.load()) {
			++catalog_sync_failures;
			throw IOException("Injected catalog parent directory sync failure");
		}
		if (armed.load() && NormalizeCheckpointPath(directory) == root + "/base" &&
		    move_before_directory_sync.exchange(false)) {
			bool empty = true;
			if (!LocalFileSystem::ListFiles(context, directory, [&](const string &, bool) { empty = false; }) ||
			    !empty) {
				throw InternalException("Directory sync control requires its owned empty Base directory");
			}
			LocalFileSystem::MoveFile(context, directory, directory + ".sync-held");
		}
		LocalFileSystem::DirectorySync(context, directory);
		if (!armed.load() || (!file_syncs.load() && !removes.load())) {
			return;
		}
		const auto path = NormalizeCheckpointPath(directory);
		if (path == root + "/base") {
			++base_syncs;
			Pause(FaultMode::PAUSE_AFTER_BASE_DIRECTORY_SYNC);
		}
		if (path == root) {
			++catalog_syncs;
			Pause(FaultMode::PAUSE_AFTER_BASE_CATALOG_SYNC);
		}
	}
	bool FileExists(Context &context, const string &path) override {
		const auto base = BaseObject(path);
		if (base && *base == target_object.load() && hide_target_from_exists.load()) {
			return false;
		}
		return LocalFileSystem::FileExists(context, path);
	}
	bool TryRemoveFile(Context &context, const string &path) override {
		const auto base = BaseObject(path);
		if (base && *base == target_object.load() && refuse_private_cleanup.load()) {
			++private_cleanup_refusals;
			return false;
		}
		return LocalFileSystem::TryRemoveFile(context, path);
	}
	void RemoveFile(Context &context, const string &path) override {
		const auto base = BaseObject(path);
		const bool target = base && *base == target_object.load();
		if (target) {
			output_object = *base;
			Pause(FaultMode::PAUSE_BEFORE_BASE_REMOVE);
			if (replace_before_remove.exchange(false)) {
				LocalFileSystem::MoveFile(context, path, path + ".remove-held");
				LocalFileSystem::CreateDirectoryExtended(context, path, {});
			}
		}
		LocalFileSystem::RemoveFile(context, path);
		if (target) {
			++removes;
			Pause(FaultMode::PAUSE_AFTER_BASE_REMOVE);
		}
	}
	std::atomic<uint64_t> private_cleanup_refusals {0};
	std::atomic<bool> refuse_private_cleanup {false};
	std::atomic<bool> hide_target_from_exists {false};
	std::atomic<bool> replace_before_remove {false};
	std::atomic<bool> move_before_directory_sync {false};
	std::atomic<bool> reject_catalog_sync {false};
	std::atomic<uint64_t> catalog_sync_failures {0};
	std::atomic<uint64_t> removes {0};
	std::atomic<ObjectId> target_object {0};
	std::atomic<bool> armed {false};
	std::atomic<bool> payload_seen {false};
	std::atomic<bool> read_seen {false};
	std::atomic<uint64_t> payload_writes {0};
	std::atomic<uint64_t> header_syncs {0}, file_syncs {0}, base_syncs {0}, catalog_syncs {0};
	std::atomic<ObjectId> output_object {0};

private:
	std::optional<ObjectId> BaseObject(const string &path) const {
		const auto normalized = NormalizeCheckpointPath(path);
		if (!armed.load() || !StringUtil::StartsWith(normalized, root + "/base/") ||
		    !StringUtil::EndsWith(normalized, ".yhb")) {
			return std::nullopt;
		}
		const auto name = normalized.substr(normalized.find_last_of('/') + 1);
		const auto object = std::stoull(name.substr(0, 16), nullptr, 16);
		if (normalized != root + "/" + BaseObjectLocator(object)) {
			throw InternalException("Unexpected Base checkpoint path");
		}
		return object;
	}
	void Pause(FaultMode point) {
		if (fault->mode.load() == point) {
			fault->Pause(point);
		}
	}
	const string root;
	std::shared_ptr<WalFault> fault;
};
void VerifyUnpublishedProcess(FileSystem &fs, BufferManager &manager, const string &root, const string &proof,
                              const string &verified, const string &phase, const string &operation, bool registered) {
	const bool discarded = operation == "discard" && phase == "after_sync";
	const auto lines = StringUtil::Split(ReadWalProcessProof(fs, proof), '\n');
	REQUIRE(lines.size() >= 3);
	REQUIRE(lines[2] == "paused");
	const auto fields = StringUtil::Split(lines[1], ',');
	REQUIRE(fields.size() == 8);
	REQUIRE(fields[6] == phase);
	REQUIRE(fields[7] == operation);
	const auto transaction = std::stoull(fields[0]), table = std::stoull(fields[1]), record = std::stoull(fields[2]);
	const auto before = std::stoull(fields[3]), group_bytes = std::stoull(fields[4]);
	const auto locator = ReadWalProcessProof(fs, proof + ".output.path");
	REQUIRE(locator.size() == BaseObjectLocator(1).size());
	const auto object = std::stoull(locator.substr(5, 16), nullptr, 16);
	REQUIRE(locator == BaseObjectLocator(object));
	const auto path = fs.JoinPath(root, locator);
	REQUIRE(fs.FileExists(path));
	{
		using namespace domain_detail;
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		const auto ownership = core->Get({}, UnpublishedBaseKey(1, object));
		REQUIRE(ownership.has_value() == registered);
		if (ownership) {
			const auto value = DecodeUnpublishedBase(*ownership);
			REQUIRE(value.reference.catalog_id == 1);
			REQUIRE(value.reference.table_id == table);
			REQUIRE(value.reference.object_id == object);
			REQUIRE(value.tablet == 1);
			REQUIRE(value.transaction == transaction);
			REQUIRE(value.discarded == discarded);
		}
	}
	{
		StorageDomain domain(fs, manager, root, 1);
		const auto outcome = domain.ResolveCommit(transaction);
		REQUIRE(outcome.state == (discarded ? CommitState::COMMITTED : CommitState::REJECTED));
		REQUIRE((outcome.commit_version > 0) == discarded);
		auto view = domain.CaptureSnapshot();
		REQUIRE(view->GetPendingBaseBytes(table, 1) == before);
		REQUIRE(view->GetPendingBaseStats(table, 1, 1).bytes == group_bytes);
		REQUIRE(view->CatalogRecord(record) == std::optional<string>(discarded ? "committed-discard" : "baseline"));
		if (discarded) {
			REQUIRE(view->Descriptor().commit_version == outcome.commit_version);
		}
		REQUIRE(WalProcessValue(*view, table, 1) == 100);
		REQUIRE(WalProcessValue(*view, table, 3) == 30);
		REQUIRE_FALSE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
		for (int64_t key : {1, 3}) {
			const auto location = view->Lookup(table, 1, EncodePrimaryKey(key))->location;
			REQUIRE(location.row_group_id == (key == 1 ? 1 : 2));
			REQUIRE(location.ordinal == 0);
		}
		REQUIRE(view->BaseFiles(table, 1, 1).empty());
		REQUIRE(view->BaseFiles(table, 1, 2).empty());
		{
			auto files = view->OpenBaseFileScan();
			REQUIRE_FALSE(files->Next());
			auto rows = view->Read(table, 1, 1, 0, 2, BOTH);
			REQUIRE(rows.data.size() == 1);
			REQUIRE(rows.metrics.delta_records > 0);
		}
		view.reset();
		REQUIRE(domain.Reclaim() == (registered ? 1 : 0));
		REQUIRE(domain.Reclaim() == 0);
		REQUIRE(fs.FileExists(path) == !registered);
		REQUIRE_FALSE(domain.NeedsRecovery());
	}
	WriteWalProcessProof(fs, verified,
	                     string("status,receipt,pending_bytes,reclaimed,orphan_remains\nverified,") +
	                         (discarded ? "COMMITTED," : "REJECTED,") + std::to_string(before) + "," +
	                         std::to_string(registered ? 1 : 0) + "," + std::to_string(registered ? 0 : 1) + "\n");
}
} // namespace

TEST_CASE("Base process checkpoints preserve pending data before publication",
          "[rocks_base_process_checkpoint][rocks_wal_fault]") {
	const auto action = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_ACTION");
	const auto phase = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_PHASE");
	const auto operation = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_OPERATION");
	const auto root = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_ROOT");
	const auto proof = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_PROOF");
	const auto verified = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_VERIFIED");
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &plain = FileSystem::GetFileSystem(*host.instance);
	if (!action.empty()) {
		REQUIRE(operation == "base");
		REQUIRE_FALSE(root.empty());
		REQUIRE_FALSE(proof.empty());
		LocalCheckpointPoint(phase);
		if (action == "verify") {
			REQUIRE_FALSE(verified.empty());
			VerifyUnpublishedProcess(plain, manager, root, proof, verified, phase, "base", true);
			return;
		}
		REQUIRE(action == "write");
	} else {
		REQUIRE(phase.empty());
		REQUIRE(operation.empty());
		REQUIRE(root.empty());
		REQUIRE(proof.empty());
		REQUIRE(verified.empty());
	}
	const vector<string> phases = action.empty()
	                                  ? vector<string> {"before_file_sync", "after_file_sync",
	                                                    "after_base_directory_sync", "after_catalog_directory_sync"}
	                                  : vector<string> {phase};
	for (const auto &point_name : phases) {
		const auto directory = action.empty() ? TestCreatePath("base-sync-control-" + point_name) : root;
		REQUIRE_FALSE(plain.DirectoryExists(directory));
		auto fault = std::make_shared<WalFault>();
		CheckpointLocalFileSystem local(directory, fault);
		BoundFileSystem fs(local, host.instance->GetContext());
		StorageOptions options;
		options.rowgroup_max_rows = 2;
		StorageDomain domain(fs, manager, directory, 1, options, Environment(fault));
		const auto initial = SeedWalProcess(domain, manager, "flush");
		auto candidate = domain.Begin();
		candidate->BeginStatement();
		const auto transaction = candidate->TransactionId();
		const auto point = LocalCheckpointPoint(point_name);
		std::atomic<uint64_t> checkpoints {0};
		fault->checkpoint = [&](FaultMode observed) {
			if (observed != point) {
				throw InternalException("Unexpected Base sync checkpoint");
			}
			++checkpoints;
			if (action.empty()) {
				return;
			}
			WriteWalProcessProof(plain, proof + ".output.path", BaseObjectLocator(local.output_object.load()));
			WriteWalProcessProof(plain, proof + ".sync.csv",
			                     "file_syncs,base_directory_syncs,catalog_directory_syncs\n" +
			                         std::to_string(local.file_syncs.load()) + "," +
			                         std::to_string(local.base_syncs.load()) + "," +
			                         std::to_string(local.catalog_syncs.load()) + "\n");
			WriteWalProcessProof(
			    plain, proof,
			    "transaction_id,table_id,catalog_object,pending_before,pending_group,output_group,phase,operation\n" +
			        std::to_string(transaction) + "," + std::to_string(initial.table) + "," +
			        std::to_string(initial.record) + "," + std::to_string(initial.pending_before) + "," +
			        std::to_string(initial.pending_group) + ",1," + point_name + ",base\npaused\n");
		};
		fault->mode = point;
		local.armed = true;
		auto publish = [&] {
			candidate->StageBaseFlush(initial.table, 1, RowGroupId(1));
			candidate->FinishStatement();
			return Commit(*candidate);
		};
		if (!action.empty()) {
			publish();
			FAIL("External Base checkpoint returned without termination");
		}
		std::exception_ptr error;
		CommitOutcome outcome {};
		std::thread writer([&] {
			try {
				outcome = publish();
			} catch (...) {
				error = std::current_exception();
			}
		});
		struct Join {
			std::thread &writer;
			std::shared_ptr<WalFault> fault;
			~Join() {
				fault->Release();
				if (writer.joinable()) {
					writer.join();
				}
			}
		} join {writer, fault};
		bool reached;
		{
			std::unique_lock<std::mutex> guard(fault->pause_mutex);
			reached = fault->pause_changed.wait_for(guard, std::chrono::seconds(2), [&] { return fault->paused; });
		}
		if (reached) {
			REQUIRE(local.file_syncs.load() == (point_name == "before_file_sync" ? 0 : 1));
			REQUIRE(
			    local.base_syncs.load() ==
			    ((point_name == "after_base_directory_sync" || point_name == "after_catalog_directory_sync") ? 1 : 0));
			REQUIRE(local.catalog_syncs.load() == (point_name == "after_catalog_directory_sync" ? 1 : 0));
			REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == initial.pending_before);
			REQUIRE(domain.CaptureSnapshot()->BaseFiles(initial.table, 1, 1).empty());
		}
		fault->Release();
		writer.join();
		local.armed = false;
		fault->mode = FaultMode::NONE;
		if (error) {
			std::rethrow_exception(error);
		}
		REQUIRE(reached);
		REQUIRE(checkpoints.load() == 1);
		REQUIRE(outcome.state == CommitState::COMMITTED);
		auto view = domain.CaptureSnapshot();
		REQUIRE(view->GetPendingBaseBytes() == initial.pending_before - initial.pending_group);
		REQUIRE_FALSE(view->BaseFiles(initial.table, 1, 1).empty());
		REQUIRE(WalProcessValue(*view, initial.table, 1) == 100);
		REQUIRE(WalProcessValue(*view, initial.table, 3) == 30);
		REQUIRE_FALSE(view->Lookup(initial.table, 1, EncodePrimaryKey(int64_t(2))));
		REQUIRE_FALSE(domain.NeedsRecovery());
	}
}

TEST_CASE("GC process checkpoints preserve live Base across physical deletion",
          "[rocks_gc_process_checkpoint][rocks_wal_fault]") {
	const auto action = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_ACTION");
	const auto phase = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_PHASE");
	const auto operation = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_OPERATION");
	const auto root = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_ROOT");
	const auto proof = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_PROOF");
	const auto verified = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_VERIFIED");
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &plain = FileSystem::GetFileSystem(*host.instance);
	if (!action.empty()) {
		REQUIRE(operation == "gc");
		REQUIRE((phase == "before_remove" || phase == "after_remove"));
		REQUIRE_FALSE(root.empty());
		REQUIRE_FALSE(proof.empty());
		if (action == "verify") {
			REQUIRE_FALSE(verified.empty());
			VerifyPublicationProcess(plain, manager, root, proof, verified, operation, phase);
			return;
		}
		REQUIRE(action == "write");
	} else {
		REQUIRE(phase.empty());
		REQUIRE(operation.empty());
		REQUIRE(root.empty());
		REQUIRE(proof.empty());
		REQUIRE(verified.empty());
	}
	const vector<string> phases =
	    action.empty() ? vector<string> {"before_remove", "after_remove"} : vector<string> {phase};
	for (const auto &point_name : phases) {
		const auto directory = action.empty() ? TestCreatePath("gc-remove-control-" + point_name) : root;
		REQUIRE_FALSE(plain.DirectoryExists(directory));
		auto fault = std::make_shared<WalFault>();
		CheckpointLocalFileSystem local(directory, fault);
		BoundFileSystem fs(local, host.instance->GetContext());
		StorageOptions options;
		options.rowgroup_max_rows = 2;
		StorageDomain domain(fs, manager, directory, 1, options, Environment(fault));
		const auto initial = SeedWalProcess(domain, manager, "rewrite");
		REQUIRE(initial.old_file);
		BaseFileRef live;
		RowGroupId group;
		uint64_t transaction;
		{
			auto rewrite = domain.Begin();
			rewrite->BeginStatement();
			REQUIRE(rewrite->StageNextCompaction(initial.table, 1).row_rewrites == 1);
			rewrite->FinishStatement();
			group = rewrite->Lookup(initial.table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id;
			live = rewrite->BaseFiles(initial.table, 1, group).at(0);
			auto prepared = rewrite->PrepareCommit();
			transaction = prepared->TransactionId();
			REQUIRE(rewrite->Commit(*prepared).state == CommitState::COMMITTED);
		}
		const auto point = LocalCheckpointPoint(point_name);
		std::atomic<uint64_t> checkpoints {0};
		fault->checkpoint = [&](FaultMode observed) {
			if (observed != point ||
			    plain.FileExists(plain.JoinPath(directory, initial.old_file->relative_locator)) !=
			        (point_name == "before_remove") ||
			    !plain.FileExists(plain.JoinPath(directory, live.relative_locator))) {
				throw InternalException("Unexpected GC physical deletion checkpoint");
			}
			++checkpoints;
			if (action.empty()) {
				return;
			}
			WriteWalProcessProof(plain, proof + ".old.ref", EncodeBaseFileRef(*initial.old_file));
			WriteWalProcessProof(plain, proof + ".output.ref", EncodeBaseFileRef(live));
			WriteWalProcessProof(plain, proof + ".old.path", initial.old_file->relative_locator);
			WriteWalProcessProof(plain, proof + ".output.path", live.relative_locator);
			WriteWalProcessProof(plain, proof + ".sync.csv",
			                     "removes,base_directory_syncs\n" + std::to_string(local.removes.load()) + "," +
			                         std::to_string(local.base_syncs.load()) + "\n");
			WriteWalProcessProof(
			    plain, proof,
			    "transaction_id,table_id,catalog_object,pending_before,pending_group,output_group,phase,operation\n" +
			        std::to_string(transaction) + "," + std::to_string(initial.table) + "," +
			        std::to_string(initial.record) + "," + std::to_string(initial.pending_before) + "," +
			        std::to_string(initial.pending_group) + "," + std::to_string(group) + "," + point_name +
			        ",gc\npaused\n");
		};
		local.target_object = initial.old_file->object_id;
		fault->mode = point;
		local.armed = true;
		if (!action.empty()) {
			domain.Reclaim();
			FAIL("External GC checkpoint returned without termination");
		}
		std::exception_ptr error;
		idx_t reclaimed = 0;
		std::thread collector([&] {
			try {
				reclaimed = domain.Reclaim();
			} catch (...) {
				error = std::current_exception();
			}
		});
		struct Join {
			std::thread &thread;
			std::shared_ptr<WalFault> fault;
			~Join() {
				fault->Release();
				if (thread.joinable()) {
					thread.join();
				}
			}
		} join {collector, fault};
		bool reached;
		{
			std::unique_lock<std::mutex> guard(fault->pause_mutex);
			reached = fault->pause_changed.wait_for(guard, std::chrono::seconds(2), [&] { return fault->paused; });
		}
		if (reached) {
			REQUIRE(local.removes.load() == (point_name == "before_remove" ? 0 : 1));
			REQUIRE(local.base_syncs.load() == 0);
			auto view = domain.CaptureSnapshot();
			REQUIRE(view->GetBaseFileState(*initial.old_file, 1)->references == 0);
			REQUIRE(view->GetBaseFileState(live, 1)->references == 1);
			REQUIRE(WalProcessValue(*view, initial.table, 1) == 100);
		}
		fault->Release();
		collector.join();
		local.armed = false;
		fault->mode = FaultMode::NONE;
		if (error) {
			std::rethrow_exception(error);
		}
		REQUIRE(reached);
		REQUIRE(checkpoints.load() == 1);
		REQUIRE(reclaimed == 1);
		REQUIRE(local.removes.load() == 1);
		REQUIRE(local.base_syncs.load() == 1);
		REQUIRE(domain.Reclaim() == 0);
		REQUIRE_FALSE(plain.FileExists(plain.JoinPath(directory, initial.old_file->relative_locator)));
		REQUIRE(plain.FileExists(plain.JoinPath(directory, live.relative_locator)));
		auto view = domain.CaptureSnapshot();
		REQUIRE_FALSE(view->GetBaseFileState(*initial.old_file, 1));
		REQUIRE(view->GetBaseFileState(live, 1)->references == 1);
		REQUIRE(WalProcessValue(*view, initial.table, 1) == 100);
		REQUIRE(WalProcessValue(*view, initial.table, 3) == 30);
		REQUIRE(view->GetPendingBaseBytes() == initial.pending_before);
		REQUIRE_FALSE(domain.NeedsRecovery());
	}
}

TEST_CASE("Base maintenance unregister and final shutdown retain in-flight IO until it finishes",
          "[rocks_base_background_io_shutdown][rocks_wal_fault]") {
	const auto final_shutdown = GENERATE(false, true);
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB host(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &plain = FileSystem::GetFileSystem(*host.instance);
	const auto root = TestCreatePath("base-background-io-shutdown-" + std::to_string(final_shutdown));
	auto fault = std::make_shared<WalFault>();
	CheckpointLocalFileSystem local(root, fault);
	BoundFileSystem fs(local, host.instance->GetContext());
	auto native = domain_detail::CreateHostNativeResources(manager);
	REQUIRE(native->SetEnvironmentBeforeOpen(Environment(fault).env).ok());
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	const auto table = Seed(*domain);
	{
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk row;
		Rows(row, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, row, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto old = domain->CaptureSnapshot();
	const auto before = old->GetPendingBaseBytes();
	REQUIRE(before > 0);
	const auto baseline = manager.GetUsedMemory();
	std::mutex mutex;
	std::condition_variable changed;
	bool started = false, finished = false;
	std::exception_ptr error;
	std::thread remover;
	fault->mode = FaultMode::PAUSE_BEFORE_BASE_FILE_SYNC;
	local.armed = true;
	auto runtime = std::make_shared<BaseMaintenance>(*host.instance, native);
	auto registration = runtime->Register(domain);
	struct Cleanup {
		std::thread &thread;
		std::shared_ptr<WalFault> fault;
		~Cleanup() {
			fault->Release();
			if (thread.joinable()) {
				thread.join();
			}
		}
	} cleanup {remover, fault};
	{
		std::unique_lock<std::mutex> guard(fault->pause_mutex);
		REQUIRE(fault->pause_changed.wait_for(guard, std::chrono::seconds(8), [&] { return fault->paused; }));
	}
	REQUIRE(manager.GetUsedMemory() > baseline);
	if (final_shutdown) {
		runtime.reset();
	}
	remover = std::thread([&] {
		{
			std::lock_guard<std::mutex> guard(mutex);
			started = true;
			changed.notify_all();
		}
		try {
			registration.reset();
		} catch (...) {
			error = std::current_exception();
		}
		{
			std::lock_guard<std::mutex> guard(mutex);
			finished = true;
			changed.notify_all();
		}
	});
	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return started; }));
		REQUIRE_FALSE(changed.wait_for(guard, std::chrono::milliseconds(100), [&] { return finished; }));
	}
	REQUIRE(manager.GetUsedMemory() > baseline);
	REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes() == before);
	REQUIRE(domain->CaptureSnapshot()->BaseFiles(table, 1, 1).empty());
	fault->Release();
	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(8), [&] { return finished; }));
	}
	remover.join();
	runtime.reset();
	local.armed = false;
	fault->mode = FaultMode::NONE;
	if (error) {
		std::rethrow_exception(error);
	}
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	{
		auto current = domain->CaptureSnapshot();
		const auto pending = current->GetPendingBaseBytes();
		REQUIRE((pending == before || pending == 0));
		REQUIRE(native->pending_node_bytes() == pending);
		REQUIRE(current->BaseFiles(table, 1, 1).empty() == (pending == before));
		const auto location = current->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location;
		REQUIRE(location.row_group_id == 1);
		REQUIRE(location.ordinal == 0);
		REQUIRE(WalProcessValue(*current, table, 1) == 10);
		REQUIRE(WalProcessValue(*old, table, 1) == 10);
		REQUIRE(old->GetPendingBaseBytes() == before);
		REQUIRE(old->BaseFiles(table, 1, 1).empty());
		idx_t files = 0;
		REQUIRE(plain.ListFiles(plain.JoinPath(root, "base"), [&](const string &, bool) { ++files; }));
		REQUIRE(files == (pending == before ? 0 : 1));
	}
	CAPTURE(baseline, manager.GetUsedMemory());
	REQUIRE(manager.GetUsedMemory() == baseline);
	REQUIRE_FALSE(domain->NeedsRecovery());
}

TEST_CASE("Base creation registration WAL errors preserve original pending data and recovery receipts",
          "[rocks_base_creation_wal][rocks_wal_fault]") {
	using namespace domain_detail;
	const auto mode = GENERATE(FaultMode::BEFORE_APPEND, FaultMode::AFTER_DURABLE_SYNC);
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &plain = FileSystem::GetFileSystem(*host.instance);
	const auto root = TestCreatePath("base-creation-wal-" + std::to_string(uint8_t(mode)));
	auto fault = std::make_shared<WalFault>();
	CheckpointLocalFileSystem local(root, fault);
	BoundFileSystem fs(local, host.instance->GetContext());
	TableId table;
	uint64_t transaction, pending;
	{
		StorageDomain domain(fs, manager, root, 1, {}, Environment(fault));
		table = Seed(domain);
		{
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{1, 10}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		pending = domain.CaptureSnapshot()->GetPendingBaseBytes();
		auto flush = domain.Begin();
		transaction = flush->TransactionId();
		flush->BeginStatement();
		local.armed = true;
		fault->mode = mode;
		REQUIRE_THROWS(flush->StageBaseFlush(table, 1, RowGroupId(1)));
		REQUIRE(local.header_syncs.load() == 1);
		REQUIRE(local.file_syncs.load() == 0);
		REQUIRE(local.base_syncs.load() == 0);
		REQUIRE(local.catalog_syncs.load() == 0);
		REQUIRE(domain.NeedsRecovery());
		REQUIRE(domain.ResolveCommit(transaction).state == CommitState::UNKNOWN);
		REQUIRE_FALSE(domain.IsFilePinned(local.output_object.load()));
		const auto attempts = domain.Metrics().write_attempts;
		flush->Rollback();
		REQUIRE(domain.Metrics().write_attempts == attempts);
		fault->mode = FaultMode::NONE;
		local.armed = false;
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		const auto record = core->Get({}, UnpublishedBaseKey(1, local.output_object.load()));
		REQUIRE(record.has_value() == (mode == FaultMode::AFTER_DURABLE_SYNC));
		if (record) {
			const auto ownership = DecodeUnpublishedBase(*record);
			REQUIRE(ownership.transaction == transaction);
			REQUIRE(ownership.tablet == 1);
			REQUIRE_FALSE(ownership.discarded);
		}
	}
	StorageDomain reopened(fs, manager, root, 1);
	REQUIRE(reopened.ResolveCommit(transaction).state == CommitState::REJECTED);
	auto view = reopened.CaptureSnapshot();
	REQUIRE(view->GetPendingBaseBytes() == pending);
	REQUIRE(view->BaseFiles(table, 1, 1).empty());
	REQUIRE(WalProcessValue(*view, table, 1) == 10);
	REQUIRE_FALSE(reopened.NeedsRecovery());
}

TEST_CASE("Base registration respects original Native write leases before any durable submission",
          "[rocks_base_creation_admission][rocks_wal_fault]") {
	using namespace domain_detail;
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &plain = FileSystem::GetFileSystem(*host.instance);
	const auto root = TestCreatePath("base-registration-admission");
	auto fault = std::make_shared<WalFault>();
	CheckpointLocalFileSystem local(root, fault);
	BoundFileSystem fs(local, host.instance->GetContext());
	auto native = CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	ObjectId denied;
	uint64_t rejected, committed;
	{
		StorageDomain domain(fs, manager, root, 1, {}, backend);
		const auto table = Seed(domain);
		{
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{1, 10}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		const auto pending = domain.CaptureSnapshot()->GetPendingBaseBytes();
		auto flush = domain.Begin();
		rejected = flush->TransactionId();
		flush->BeginStatement();
		const auto attempts = domain.Metrics().write_attempts;
		const auto refusals = native->stats().write_gate_refusals;
		local.armed = true;
		{
			auto first = native->TryAdmitWrite(0, 0);
			auto second = native->TryAdmitWrite(0, 0);
			auto third = native->TryAdmitWrite(0, 0);
			REQUIRE(first.ok());
			REQUIRE(second.ok());
			REQUIRE(third.ok());
			REQUIRE(native->stats().write_headroom_in_use_bytes == 120ULL << 20);
			REQUIRE_THROWS_MATCHES(flush->StageBaseFlush(table, 1, RowGroupId(1)), std::exception,
			                       ExceptionMatches(ExceptionType::TRANSACTION, Catch::Contains("backpressure")));
			denied = local.output_object.load();
			REQUIRE(denied > 0);
			REQUIRE(local.header_syncs.load() == 1);
			REQUIRE(local.file_syncs.load() == 0);
			REQUIRE(native->stats().write_gate_refusals == refusals + 1);
			REQUIRE(domain.Metrics().write_attempts == attempts);
			REQUIRE_FALSE(domain.NeedsRecovery());
			REQUIRE_FALSE(domain.IsFilePinned(denied));
			REQUIRE_FALSE(plain.FileExists(plain.JoinPath(root, BaseObjectLocator(denied))));
			REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == pending);
			REQUIRE(WalProcessValue(*domain.CaptureSnapshot(), table, 1) == 10);
			flush->Rollback();
		}
		REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
		auto retry = domain.Begin();
		retry->BeginStatement();
		retry->StageBaseFlush(table, 1, RowGroupId(1));
		retry->FinishStatement();
		const auto outcome = Commit(*retry);
		REQUIRE(outcome.state == CommitState::COMMITTED);
		committed = outcome.transaction_id;
		REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == 0);
		REQUIRE(WalProcessValue(*domain.CaptureSnapshot(), table, 1) == 10);
		local.armed = false;
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, backend);
		REQUIRE_FALSE(core->Get({}, UnpublishedBaseKey(1, denied)));
	}
	StorageDomain reopened(fs, manager, root, 1, {}, backend);
	REQUIRE(reopened.ResolveCommit(rejected).state == CommitState::REJECTED);
	REQUIRE(reopened.ResolveCommit(committed).state == CommitState::COMMITTED);
}

TEST_CASE(
    "Unpublished collection honors private views and only discards the unused output of one committed transaction",
    "[rocks_unpublished_reclamation][rocks_wal_fault]") {
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &plain = FileSystem::GetFileSystem(*host.instance);
	const auto root = TestCreatePath("unpublished-partial-disposition");
	auto fault = std::make_shared<WalFault>();
	CheckpointLocalFileSystem local(root, fault);
	BoundFileSystem fs(local, host.instance->GetContext());
	local.armed = true;
	StorageDomain domain(fs, manager, root, 1);
	TableId discarded_table, live_table;
	{
		auto create = domain.Begin();
		create->BeginStatement();
		auto definition = Definition();
		definition.columns[1].type = LogicalType::VARCHAR;
		discarded_table = create->CreateTable(definition);
		live_table = create->CreateTable(definition);
		create->FinishStatement();
		REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	}
	auto insert = domain.Begin();
	DataChunk data;
	data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR}, 1);
	const string payload(1ULL << 20, 'x');
	for (const auto table : {discarded_table, live_table}) {
		insert->BeginStatement();
		for (int64_t row = 0; row < 128; ++row) {
			data.Reset();
			FlatVector::Writer<int64_t>(data.data[0], 1).WriteValue(row);
			FlatVector::Writer<string_t>(data.data[1], 1).WriteValue(string_t(payload));
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		}
		insert->FinishStatement();
	}
	const auto unused = insert->BaseFiles(discarded_table, 1, 1).at(0);
	const auto live = insert->BaseFiles(live_table, 1, 1).at(0);
	REQUIRE(unused.object_id != live.object_id);
	REQUIRE(domain.IsFilePinned(unused.object_id));
	REQUIRE(domain.IsFilePinned(live.object_id));
	auto private_view = make_uniq<StorageSnapshot>(*insert);
	insert->BeginStatement();
	insert->DropTable(discarded_table);
	insert->FinishStatement();
	const auto outcome = Commit(*insert);
	REQUIRE(outcome.state == CommitState::COMMITTED);
	local.target_object = unused.object_id;
	local.refuse_private_cleanup = true;
	insert.reset();
	REQUIRE(domain.IsFilePinned(unused.object_id));
	REQUIRE(domain.IsFilePinned(live.object_id));
	REQUIRE(domain.Reclaim() == 0);
	REQUIRE(private_view->Read(discarded_table, 1, 1, 0, 1, VALUE_ONLY).data.GetValue(0, 0).GetValue<string>() ==
	        payload);
	REQUIRE(private_view->Read(live_table, 1, 1, 0, 1, VALUE_ONLY).data.GetValue(0, 0).GetValue<string>() == payload);
	REQUIRE(plain.FileExists(plain.JoinPath(root, unused.relative_locator)));
	private_view.reset();
	REQUIRE_FALSE(domain.IsFilePinned(unused.object_id));
	REQUIRE(local.private_cleanup_refusals.load() == 1);
	REQUIRE(plain.FileExists(plain.JoinPath(root, unused.relative_locator)));
	REQUIRE(domain.Reclaim() == 1);
	REQUIRE(domain.Reclaim() == 0);
	REQUIRE_FALSE(plain.FileExists(plain.JoinPath(root, unused.relative_locator)));
	REQUIRE(plain.FileExists(plain.JoinPath(root, live.relative_locator)));
	REQUIRE(domain.ResolveCommit(outcome.transaction_id).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	REQUIRE_THROWS(current->Table(discarded_table));
	REQUIRE(current->BaseFiles(live_table, 1, 1).at(0) == live);
	REQUIRE(current->Read(live_table, 1, 1, 0, 1, VALUE_ONLY).data.GetValue(0, 0).GetValue<string>() == payload);
	const auto target = current->Lookup(live_table, 1, EncodePrimaryKey(int64_t(0)))->location;
	REQUIRE(target.row_group_id == 1);
	REQUIRE(target.ordinal == 0);
	REQUIRE_FALSE(domain.NeedsRecovery());
}

TEST_CASE("Unpublished cleanup WAL faults replay safely after deleting the owned output",
          "[rocks_unpublished_reclamation_wal][rocks_reclamation][rocks_wal_fault]") {
	using namespace domain_detail;
	const auto cleanup_mode = GENERATE(FaultMode::BEFORE_APPEND, FaultMode::AFTER_DURABLE_SYNC);
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	const auto root = TestCreatePath("unpublished-cleanup-wal-" + std::to_string(uint8_t(cleanup_mode)));
	auto fault = std::make_shared<WalFault>();
	const auto backend = Environment(fault);
	TableId table;
	uint64_t creator, pending;
	BaseFileRef output;
	{
		StorageDomain domain(fs, manager, root, 1, {}, backend);
		table = Seed(domain);
		{
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{1, 10}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		pending = domain.CaptureSnapshot()->GetPendingBaseBytes();
		auto flush = domain.Begin();
		flush->BeginStatement();
		flush->StageBaseFlush(table, 1, RowGroupId(1));
		flush->FinishStatement();
		output = flush->BaseFiles(table, 1, 1).at(0);
		auto prepared = flush->PrepareCommit();
		creator = prepared->TransactionId();
		fault->mode = FaultMode::BEFORE_APPEND;
		REQUIRE(flush->Commit(*prepared).state == CommitState::UNKNOWN);
	}
	fault->mode = FaultMode::NONE;
	{
		StorageDomain domain(fs, manager, root, 1, {}, backend);
		REQUIRE(domain.ResolveCommit(creator).state == CommitState::REJECTED);
		REQUIRE(fs.FileExists(fs.JoinPath(root, output.relative_locator)));
		auto old = domain.CaptureSnapshot();
		fault->mode = cleanup_mode;
		REQUIRE_THROWS(domain.Reclaim());
		REQUIRE(domain.NeedsRecovery());
		REQUIRE_THROWS(domain.CaptureSnapshot());
		REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, output.relative_locator)));
		REQUIRE(old->GetPendingBaseBytes() == pending);
		REQUIRE(WalProcessValue(*old, table, 1) == 10);
		const auto attempts = domain.Metrics().write_attempts;
		REQUIRE_THROWS(domain.Reclaim());
		REQUIRE(domain.Metrics().write_attempts == attempts);
	}
	fault->mode = FaultMode::NONE;
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, backend);
		REQUIRE(core->Get({}, UnpublishedBaseKey(1, output.object_id)).has_value() ==
		        (cleanup_mode == FaultMode::BEFORE_APPEND));
	}
	StorageDomain reopened(fs, manager, root, 1, {}, backend);
	REQUIRE(reopened.ResolveCommit(creator).state == CommitState::REJECTED);
	REQUIRE(reopened.Reclaim() == (cleanup_mode == FaultMode::BEFORE_APPEND ? 1 : 0));
	REQUIRE(reopened.Reclaim() == 0);
	REQUIRE(reopened.CaptureSnapshot()->GetPendingBaseBytes() == pending);
	REQUIRE(WalProcessValue(*reopened.CaptureSnapshot(), table, 1) == 10);
	REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, output.relative_locator)));
	auto next = reopened.Begin();
	next->BeginStatement();
	DataChunk data;
	Rows(data, manager.GetBufferAllocator(), {{2, 20}});
	next->Stage(table, 1, MutationKind::INSERT, data, BOTH);
	next->FinishStatement();
	REQUIRE(Commit(*next).state == CommitState::COMMITTED);
	const auto first = reopened.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location;
	REQUIRE(first.row_group_id == 1);
	REQUIRE(first.ordinal == 0);
	const auto second = reopened.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(2)))->location;
	REQUIRE(second.row_group_id == 1);
	REQUIRE(second.ordinal == 1);
	REQUIRE(WalProcessValue(*reopened.CaptureSnapshot(), table, 2) == 20);
	REQUIRE_FALSE(reopened.NeedsRecovery());
}

TEST_CASE("Unpublished cleanup never treats a false existence probe as proof that an owned file is absent",
          "[rocks_unpublished_reclamation_stat][rocks_reclamation]") {
	const auto corrupt = GENERATE(false, true);
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &plain = FileSystem::GetFileSystem(*host.instance);
	const auto root = TestCreatePath("unpublished-false-stat-" + std::to_string(corrupt));
	auto fault = std::make_shared<WalFault>();
	CheckpointLocalFileSystem local(root, fault);
	BoundFileSystem fs(local, host.instance->GetContext());
	local.armed = true;
	const auto backend = Environment(fault);
	TableId table;
	BaseFileRef output;
	uint64_t creator;
	{
		StorageDomain domain(fs, manager, root, 1, {}, backend);
		table = Seed(domain);
		{
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{1, 10}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		auto flush = domain.Begin();
		flush->BeginStatement();
		flush->StageBaseFlush(table, 1, RowGroupId(1));
		flush->FinishStatement();
		output = flush->BaseFiles(table, 1, 1).at(0);
		auto prepared = flush->PrepareCommit();
		creator = prepared->TransactionId();
		fault->mode = FaultMode::BEFORE_APPEND;
		REQUIRE(flush->Commit(*prepared).state == CommitState::UNKNOWN);
	}
	fault->mode = FaultMode::NONE;
	const auto path = plain.JoinPath(root, output.relative_locator);
	if (corrupt) {
		auto file = plain.OpenFile(path, FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_WRITE);
		char byte;
		plain.Read(*file, &byte, 1, 16);
		byte ^= 1;
		plain.Write(*file, &byte, 1, 16);
		file->Sync();
	}
	{
		StorageDomain domain(fs, manager, root, 1, {}, backend);
		REQUIRE(domain.ResolveCommit(creator).state == CommitState::REJECTED);
		local.target_object = output.object_id;
		local.hide_target_from_exists = true;
		REQUIRE_FALSE(fs.FileExists(path));
		REQUIRE(plain.FileExists(path));
		const auto attempts = domain.Metrics().write_attempts;
		if (corrupt) {
			REQUIRE_THROWS(domain.Reclaim());
			REQUIRE(domain.Metrics().write_attempts == attempts);
			REQUIRE(plain.FileExists(path));
		} else {
			REQUIRE(domain.Reclaim() == 1);
			REQUIRE_FALSE(plain.FileExists(path));
		}
		REQUIRE(WalProcessValue(*domain.CaptureSnapshot(), table, 1) == 10);
		REQUIRE_FALSE(domain.NeedsRecovery());
	}
	local.hide_target_from_exists = false;
	auto core = make_shared_ptr<domain_detail::DomainCore>(fs, manager, root, 1, StorageOptions {}, backend);
	REQUIRE(core->Get({}, domain_detail::UnpublishedBaseKey(1, output.object_id)).has_value() == corrupt);
}

TEST_CASE("Unpublished recovery preserves ownership across missing parents and actual removal or directory sync errors",
          "[rocks_unpublished_fs_recovery][rocks_reclamation]") {
	using namespace domain_detail;
#ifdef _WIN32
	const auto mode = GENERATE(0, 1, 2, 3, 4);
#else
	const auto mode = GENERATE(0, 1, 2, 3);
#endif
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &plain = FileSystem::GetFileSystem(*host.instance);
	const auto root = TestCreatePath("unpublished-fs-recovery-" + std::to_string(mode));
	auto fault = std::make_shared<WalFault>();
	CheckpointLocalFileSystem local(root, fault);
	BoundFileSystem fs(local, host.instance->GetContext());
	local.armed = true;
	const auto backend = Environment(fault);
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	WalProcessFixture initial;
	BaseFileRef output;
	uint64_t creator;
	{
		StorageDomain domain(fs, manager, root, 1, options, backend);
		initial = SeedWalProcess(domain, manager, "flush");
		auto flush = domain.Begin();
		flush->BeginStatement();
		flush->StageBaseFlush(initial.table, 1, RowGroupId(1));
		flush->FinishStatement();
		output = flush->BaseFiles(initial.table, 1, 1).at(0);
		auto prepared = flush->PrepareCommit();
		creator = prepared->TransactionId();
		fault->mode = FaultMode::BEFORE_APPEND;
		REQUIRE(flush->Commit(*prepared).state == CommitState::UNKNOWN);
	}
	fault->mode = FaultMode::NONE;
	const auto path = plain.JoinPath(root, output.relative_locator);
	const auto base = plain.JoinPath(root, "base");
	REQUIRE(plain.FileExists(path));
	if (mode == 0 || mode == 3) {
		plain.RemoveFile(path);
		plain.DirectorySync(base);
		bool empty = true;
		REQUIRE(plain.ListFiles(base, [&](const string &, bool) { empty = false; }));
		REQUIRE(empty);
		plain.RemoveDirectoryExtended(base, {RemoveDirectoryMode::SINGLE});
		plain.DirectorySync(root);
		REQUIRE_FALSE(plain.DirectoryExists(base));
	}
	{
		StorageDomain domain(fs, manager, root, 1, options, backend);
		REQUIRE(domain.ResolveCommit(creator).state == CommitState::REJECTED);
		local.armed = true;
		local.target_object = output.object_id;
		local.replace_before_remove = mode == 1;
		local.move_before_directory_sync = mode == 2;
		const auto attempts = domain.Metrics().write_attempts;
		const auto root_syncs = local.catalog_syncs.load();
		local.reject_catalog_sync = mode == 3;
		unique_ptr<FileHandle> blocker;
		if (mode == 4) {
			blocker = plain.OpenFile(path, FileFlags::FILE_FLAGS_READ | FileLockType::WRITE_LOCK);
		}
		if (mode == 0) {
			REQUIRE(domain.Reclaim() == 1);
			REQUIRE(plain.DirectoryExists(base));
			REQUIRE(local.catalog_syncs.load() > root_syncs);
		} else {
			REQUIRE_THROWS_MATCHES(domain.Reclaim(), std::exception,
			                       ExceptionMatches(ExceptionType::IO, Catch::Contains("")));
			REQUIRE(domain.Metrics().write_attempts == attempts);
			local.reject_catalog_sync = false;
			if (mode == 1) {
				REQUIRE(plain.DirectoryExists(path));
				REQUIRE(plain.FileExists(path + ".remove-held"));
			} else if (mode == 2) {
				REQUIRE_FALSE(plain.DirectoryExists(base));
				REQUIRE(plain.DirectoryExists(base + ".sync-held"));
				REQUIRE_FALSE(plain.FileExists(path));
			} else if (mode == 3) {
				REQUIRE(plain.DirectoryExists(base));
				REQUIRE_FALSE(plain.FileExists(path));
				REQUIRE(local.catalog_sync_failures.load() == 1);
				REQUIRE(local.catalog_syncs.load() == root_syncs);
			} else {
				REQUIRE(plain.FileExists(path));
				REQUIRE(local.catalog_syncs.load() == root_syncs);
			}
		}
		REQUIRE_FALSE(domain.NeedsRecovery());
		REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == initial.pending_before);
		REQUIRE(WalProcessValue(*domain.CaptureSnapshot(), initial.table, 1) == 100);
		REQUIRE(WalProcessValue(*domain.CaptureSnapshot(), initial.table, 3) == 30);
		REQUIRE_FALSE(domain.CaptureSnapshot()->Lookup(initial.table, 1, EncodePrimaryKey(int64_t(2))));
	}
	local.armed = false;
	if (mode == 1) {
		plain.RemoveDirectoryExtended(path, {RemoveDirectoryMode::SINGLE});
		plain.MoveFile(path + ".remove-held", path);
		plain.DirectorySync(base);
	}
	if (mode == 2) {
		plain.MoveFile(base + ".sync-held", base);
		plain.DirectorySync(root);
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, options, backend);
		REQUIRE(core->Get({}, UnpublishedBaseKey(1, output.object_id)).has_value() == (mode != 0));
	}
	StorageDomain reopened(fs, manager, root, 1, options, backend);
	local.armed = true;
	const auto before_retry = local.catalog_syncs.load();
	REQUIRE(reopened.Reclaim() == (mode ? 1 : 0));
	if (mode == 3) {
		REQUIRE(local.catalog_syncs.load() > before_retry);
	}
	REQUIRE(reopened.Reclaim() == 0);
	REQUIRE_FALSE(plain.FileExists(path));
	REQUIRE(reopened.ResolveCommit(creator).state == CommitState::REJECTED);
	auto view = reopened.CaptureSnapshot();
	REQUIRE(view->GetPendingBaseBytes() == initial.pending_before);
	REQUIRE(view->CatalogRecord(initial.record) == std::optional<string>("baseline"));
	REQUIRE(WalProcessValue(*view, initial.table, 1) == 100);
	REQUIRE(WalProcessValue(*view, initial.table, 3) == 30);
	REQUIRE_FALSE(view->Lookup(initial.table, 1, EncodePrimaryKey(int64_t(2))));
	for (int64_t key : {1, 3}) {
		const auto row = view->Lookup(initial.table, 1, EncodePrimaryKey(key))->location;
		REQUIRE(row.row_group_id == (key == 1 ? 1 : 2));
		REQUIRE(row.ordinal == 0);
	}
	REQUIRE_FALSE(reopened.NeedsRecovery());
}

TEST_CASE("Base creation process checkpoints preserve registration ownership and original pending data",
          "[rocks_base_creation_process_checkpoint][rocks_wal_fault]") {
	const auto action = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_ACTION");
	const auto phase = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_PHASE");
	const auto operation = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_OPERATION");
	const auto root = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_ROOT");
	const auto proof = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_PROOF");
	const auto verified = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_VERIFIED");
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &plain = FileSystem::GetFileSystem(*host.instance);
	if (!action.empty()) {
		REQUIRE(operation == "creation");
		REQUIRE_FALSE(root.empty());
		REQUIRE_FALSE(proof.empty());
		CreationCheckpointPoint(phase);
		if (action == "verify") {
			const bool registered =
			    phase == "after_registration_sync" || phase == "before_payload" || phase == "after_payload";
			VerifyUnpublishedProcess(plain, manager, root, proof, verified, phase, "creation", registered);
			return;
		}
		REQUIRE(action == "write");
	} else {
		REQUIRE(phase.empty());
		REQUIRE(operation.empty());
		REQUIRE(root.empty());
		REQUIRE(proof.empty());
		REQUIRE(verified.empty());
	}
	const vector<string> phases =
	    action.empty() ? vector<string> {"before_header_sync",      "after_header_sync", "before_registration_append",
	                                     "after_registration_sync", "before_payload",    "after_payload"}
	                   : vector<string> {phase};
	for (const auto &point_name : phases) {
		const auto directory = action.empty() ? TestCreatePath("base-creation-process-" + point_name) : root;
		auto fault = std::make_shared<WalFault>();
		CheckpointLocalFileSystem local(directory, fault);
		BoundFileSystem fs(local, host.instance->GetContext());
		StorageOptions options;
		options.rowgroup_max_rows = 2;
		StorageDomain domain(fs, manager, directory, 1, options, Environment(fault));
		const auto initial = SeedWalProcess(domain, manager, "flush");
		auto candidate = domain.Begin();
		candidate->BeginStatement();
		const auto transaction = candidate->TransactionId();
		const auto point = CreationCheckpointPoint(point_name);
		std::atomic<uint64_t> checkpoints {0};
		fault->checkpoint = [&](FaultMode observed) {
			if (observed != point) {
				throw InternalException("Unexpected Base creation checkpoint");
			}
			++checkpoints;
			if (action.empty()) {
				return;
			}
			const auto locator = BaseObjectLocator(local.output_object.load());
			const auto bytes =
			    plain.GetFileSize(*plain.OpenFile(plain.JoinPath(directory, locator), FileFlags::FILE_FLAGS_READ));
			WriteWalProcessProof(plain, proof + ".output.path", locator);
			WriteWalProcessProof(
			    plain, proof + ".sync.csv",
			    "header_syncs,payload_writes,file_syncs,base_directory_syncs,catalog_directory_syncs,file_bytes\n" +
			        std::to_string(local.header_syncs.load()) + "," + std::to_string(local.payload_writes.load()) +
			        "," + std::to_string(local.file_syncs.load()) + "," + std::to_string(local.base_syncs.load()) +
			        "," + std::to_string(local.catalog_syncs.load()) + "," + std::to_string(bytes) + "\n");
			WriteWalProcessProof(
			    plain, proof,
			    "transaction_id,table_id,catalog_object,pending_before,pending_group,output_group,phase,operation\n" +
			        std::to_string(transaction) + "," + std::to_string(initial.table) + "," +
			        std::to_string(initial.record) + "," + std::to_string(initial.pending_before) + "," +
			        std::to_string(initial.pending_group) + ",1," + point_name + ",creation\npaused\n");
		};
		fault->mode = point;
		local.armed = true;
		auto publish = [&] {
			candidate->StageBaseFlush(initial.table, 1, RowGroupId(1));
			candidate->FinishStatement();
			return Commit(*candidate);
		};
		if (!action.empty()) {
			publish();
			FAIL("External creation checkpoint returned without termination");
		}
		std::exception_ptr error;
		CommitOutcome outcome {};
		std::thread writer([&] {
			try {
				outcome = publish();
			} catch (...) {
				error = std::current_exception();
			}
		});
		struct Join {
			std::thread &thread;
			std::shared_ptr<WalFault> fault;
			~Join() {
				fault->mode = FaultMode::NONE;
				fault->Release();
				if (thread.joinable()) {
					thread.join();
				}
			}
		} join {writer, fault};
		bool reached;
		{
			std::unique_lock<std::mutex> guard(fault->pause_mutex);
			reached = fault->pause_changed.wait_for(guard, std::chrono::seconds(3), [&] { return fault->paused; });
		}
		if (reached) {
			REQUIRE(local.header_syncs.load() == (point_name == "before_header_sync" ? 0 : 1));
			REQUIRE(local.payload_writes.load() == (point_name == "after_payload" ? 1 : 0));
			REQUIRE(local.file_syncs.load() == 0);
		}
		fault->mode = FaultMode::NONE;
		fault->Release();
		writer.join();
		local.armed = false;
		if (error) {
			std::rethrow_exception(error);
		}
		REQUIRE(reached);
		REQUIRE(checkpoints.load() == 1);
		REQUIRE(outcome.state == CommitState::COMMITTED);
		REQUIRE(domain.ResolveCommit(transaction).state == CommitState::COMMITTED);
		REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == initial.pending_before - initial.pending_group);
		REQUIRE(WalProcessValue(*domain.CaptureSnapshot(), initial.table, 1) == 100);
		REQUIRE(WalProcessValue(*domain.CaptureSnapshot(), initial.table, 3) == 30);
		REQUIRE_FALSE(domain.CaptureSnapshot()->Lookup(initial.table, 1, EncodePrimaryKey(int64_t(2))));
		REQUIRE_FALSE(domain.NeedsRecovery());
	}
}

TEST_CASE("Cancelled Base payload retains original ownership and pending charges until the last snapshot closes",
          "[rocks_base_payload_cancel][rocks_wal_fault][rocks_reclamation]") {
	const auto after_payload = GENERATE(false, true);
	const auto refuse_cleanup = GENERATE(false, true);
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &plain = FileSystem::GetFileSystem(*host.instance);
	const auto root =
	    TestCreatePath("base-payload-cancel-" + std::to_string(after_payload) + "-" + std::to_string(refuse_cleanup));
	auto fault = std::make_shared<WalFault>();
	CheckpointLocalFileSystem local(root, fault);
	BoundFileSystem fs(local, host.instance->GetContext());
	auto native = domain_detail::CreateHostNativeResources(manager);
	REQUIRE(native->SetEnvironmentBeforeOpen(Environment(fault).env).ok());
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	auto domain = make_uniq<StorageDomain>(fs, manager, root, 1, options, backend);
	const auto initial = SeedWalProcess(*domain, manager, "flush");
	auto old = domain->CaptureSnapshot();
	auto candidate = domain->Begin();
	candidate->BeginStatement();
	const auto creator = candidate->TransactionId();
	const auto attempts = domain->Metrics().write_attempts;
	const auto baseline = manager.GetUsedMemory();
	std::stop_source stop;
	CompactionOptions limits;
	limits.stop_token = stop.get_token();
	fault->mode =
	    after_payload ? FaultMode::PAUSE_AFTER_BASE_PAYLOAD_WRITE : FaultMode::PAUSE_BEFORE_BASE_PAYLOAD_WRITE;
	local.armed = true;
	std::exception_ptr error;
	std::thread writer([&] {
		try {
			candidate->StageBaseFlush(initial.table, 1, RowGroupId(1), limits);
		} catch (...) {
			error = std::current_exception();
		}
	});
	struct Join {
		std::thread &thread;
		std::shared_ptr<WalFault> fault;
		std::stop_source &stop;
		~Join() {
			stop.request_stop();
			fault->mode = FaultMode::NONE;
			fault->Release();
			if (thread.joinable()) {
				thread.join();
			}
		}
	} join {writer, fault, stop};
	{
		std::unique_lock<std::mutex> guard(fault->pause_mutex);
		REQUIRE(fault->pause_changed.wait_for(guard, std::chrono::seconds(3), [&] { return fault->paused; }));
	}
	const auto object = local.output_object.load();
	const auto path = plain.JoinPath(root, BaseObjectLocator(object));
	local.target_object = object;
	local.refuse_private_cleanup = refuse_cleanup;
	REQUIRE(object != 0);
	REQUIRE(local.header_syncs.load() == 1);
	REQUIRE(local.payload_writes.load() == (after_payload ? 1 : 0));
	REQUIRE(local.file_syncs.load() == 0);
	REQUIRE(domain->Metrics().write_attempts == attempts + 1);
	REQUIRE(domain->IsFilePinned(object));
	REQUIRE(domain->ResolveCommit(creator).state == CommitState::UNKNOWN);
	REQUIRE(domain->Reclaim(1) == 0);
	REQUIRE(manager.GetUsedMemory() > baseline);
	REQUIRE(native->pending_node_bytes() == initial.pending_before);
	REQUIRE(stop.request_stop());
	fault->mode = FaultMode::NONE;
	fault->Release();
	writer.join();
	REQUIRE(error);
	REQUIRE_THROWS_MATCHES(std::rethrow_exception(error), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
	REQUIRE(local.private_cleanup_refusals.load() == (refuse_cleanup ? 1 : 0));
	REQUIRE(plain.FileExists(path) == refuse_cleanup);
	REQUIRE_FALSE(domain->IsFilePinned(object));
	REQUIRE(domain->Metrics().write_attempts == attempts + 1);
	REQUIRE_FALSE(domain->NeedsRecovery());
	candidate->Rollback();
	candidate.reset();
	REQUIRE(domain->ResolveCommit(creator).state == CommitState::UNKNOWN);
	REQUIRE(domain->Reclaim(1) == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(local.file_syncs.load() == 0);
	REQUIRE(old->GetPendingBaseBytes() == initial.pending_before);
	REQUIRE(old->BaseFiles(initial.table, 1, 1).empty());
	REQUIRE(old->CatalogRecord(initial.record) == std::optional<string>("baseline"));
	REQUIRE(WalProcessValue(*old, initial.table, 1) == 100);
	REQUIRE(WalProcessValue(*old, initial.table, 3) == 30);
	REQUIRE_FALSE(old->Lookup(initial.table, 1, EncodePrimaryKey(int64_t(2))));
	domain.reset();
	REQUIRE(native->pending_node_bytes() == initial.pending_before);
	REQUIRE(WalProcessValue(*old, initial.table, 1) == 100);
	old.reset();
	REQUIRE(native->pending_node_bytes() == 0);
	{
		using namespace domain_detail;
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, options, backend);
		const auto bytes = core->Get({}, UnpublishedBaseKey(1, object));
		REQUIRE(bytes.has_value());
		const auto owned = DecodeUnpublishedBase(*bytes);
		REQUIRE(owned.reference.object_id == object);
		REQUIRE(owned.reference.table_id == initial.table);
		REQUIRE(owned.tablet == 1);
		REQUIRE(owned.transaction == creator);
		REQUIRE_FALSE(owned.discarded);
	}
	StorageDomain reopened(fs, manager, root, 1, options, backend);
	REQUIRE(reopened.ResolveCommit(creator).state == CommitState::REJECTED);
	REQUIRE(reopened.Reclaim(1) == 1);
	REQUIRE(reopened.Reclaim(1) == 0);
	REQUIRE_FALSE(plain.FileExists(path));
	REQUIRE(reopened.CaptureSnapshot()->GetPendingBaseBytes() == initial.pending_before);
	auto retry = reopened.Begin();
	retry->BeginStatement();
	retry->StageBaseFlush(initial.table, 1, RowGroupId(1));
	retry->FinishStatement();
	REQUIRE(Commit(*retry).state == CommitState::COMMITTED);
	const auto current = reopened.CaptureSnapshot();
	REQUIRE(current->GetPendingBaseBytes() == initial.pending_before - initial.pending_group);
	REQUIRE(current->BaseFiles(initial.table, 1, 1).size() == 1);
	REQUIRE(current->CatalogRecord(initial.record) == std::optional<string>("baseline"));
	for (int64_t key : {1, 3}) {
		const auto row = current->Lookup(initial.table, 1, EncodePrimaryKey(key))->location;
		REQUIRE(row.row_group_id == (key == 1 ? 1 : 2));
		REQUIRE(row.ordinal == 0);
		REQUIRE(WalProcessValue(*current, initial.table, key) == (key == 1 ? 100 : 30));
	}
	REQUIRE_FALSE(current->Lookup(initial.table, 1, EncodePrimaryKey(int64_t(2))));
	REQUIRE_FALSE(reopened.NeedsRecovery());
}

TEST_CASE("Retired Base cleanup never treats a false existence probe as proof that the physical file is absent",
          "[rocks_retired_reclamation_stat][rocks_reclamation]") {
#ifdef _WIN32
	const auto mode = GENERATE(0, 1, 2, 3);
#else
	const auto mode = GENERATE(0, 1, 2);
#endif
	const bool corrupt = mode == 1, absent = mode == 2, blocked = mode == 3;
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &plain = FileSystem::GetFileSystem(*host.instance);
	const auto root = TestCreatePath("retired-false-stat-" + std::to_string(mode));
	auto fault = std::make_shared<WalFault>();
	CheckpointLocalFileSystem local(root, fault);
	BoundFileSystem fs(local, host.instance->GetContext());
	const auto backend = Environment(fault);
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	WalProcessFixture initial;
	BaseFileRef live;
	RowGroupId group;
	uint64_t transaction;
	{
		StorageDomain domain(fs, manager, root, 1, options, backend);
		initial = SeedWalProcess(domain, manager, "rewrite");
		REQUIRE(initial.old_file);
		{
			auto rewrite = domain.Begin();
			rewrite->BeginStatement();
			REQUIRE(rewrite->StageNextCompaction(initial.table, 1).row_rewrites == 1);
			rewrite->FinishStatement();
			group = rewrite->Lookup(initial.table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id;
			live = rewrite->BaseFiles(initial.table, 1, group).at(0);
			auto prepared = rewrite->PrepareCommit();
			transaction = prepared->TransactionId();
			REQUIRE(rewrite->Commit(*prepared).state == CommitState::COMMITTED);
		}
		const auto path = plain.JoinPath(root, initial.old_file->relative_locator);
		if (corrupt) {
			auto file = plain.OpenFile(path, FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_WRITE);
			char byte;
			plain.Read(*file, &byte, 1, 16);
			byte ^= 1;
			plain.Write(*file, &byte, 1, 16);
			file->Sync();
		}
		if (absent) {
			plain.RemoveFile(path);
			plain.DirectorySync(plain.JoinPath(root, "base"));
		}
		unique_ptr<FileHandle> blocker;
		if (blocked) {
			blocker = plain.OpenFile(path, FileFlags::FILE_FLAGS_READ | FileLockType::WRITE_LOCK);
		}
		local.armed = true;
		local.target_object = initial.old_file->object_id;
		local.hide_target_from_exists = true;
		REQUIRE_FALSE(fs.FileExists(path));
		REQUIRE(plain.FileExists(path) == !absent);
		const auto attempts = domain.Metrics().write_attempts;
		if (corrupt || blocked) {
			REQUIRE_THROWS(domain.Reclaim(1));
			REQUIRE(domain.Metrics().write_attempts == attempts);
			REQUIRE(plain.FileExists(path));
		} else {
			REQUIRE(domain.Reclaim(1) == 1);
			REQUIRE_FALSE(plain.FileExists(path));
			REQUIRE(domain.Reclaim(1) == 0);
		}
		REQUIRE(domain.ResolveCommit(transaction).state == CommitState::COMMITTED);
		const auto view = domain.CaptureSnapshot();
		REQUIRE(view->GetPendingBaseBytes() == initial.pending_before);
		REQUIRE(view->BaseFiles(initial.table, 1, group).at(0).object_id == live.object_id);
		REQUIRE(WalProcessValue(*view, initial.table, 1) == 100);
		REQUIRE(WalProcessValue(*view, initial.table, 3) == 30);
		REQUIRE_FALSE(view->Lookup(initial.table, 1, EncodePrimaryKey(int64_t(2))));
		REQUIRE(plain.FileExists(plain.JoinPath(root, live.relative_locator)));
		REQUIRE_FALSE(domain.NeedsRecovery());
	}
	using namespace domain_detail;
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, options, backend);
	REQUIRE(core->Get({}, RetiredBaseKey(1, initial.old_file->object_id)).has_value() == (corrupt || blocked));
	REQUIRE(core->Get({}, BaseReferenceKey(1, initial.old_file->object_id)).has_value() == (corrupt || blocked));
	core.reset();
	if (blocked) {
		StorageDomain reopened(fs, manager, root, 1, options, backend);
		REQUIRE(reopened.Reclaim(1) == 1);
		REQUIRE(reopened.Reclaim(1) == 0);
		REQUIRE_FALSE(plain.FileExists(plain.JoinPath(root, initial.old_file->relative_locator)));
		REQUIRE(reopened.ResolveCommit(transaction).state == CommitState::COMMITTED);
		REQUIRE(WalProcessValue(*reopened.CaptureSnapshot(), initial.table, 1) == 100);
	}
}

TEST_CASE(
    "Repeated Base maintenance preserves historical snapshots and reclaims each released generation in bounded calls",
    "[rocks_base_history_generations][rocks_reclamation]") {
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	const auto root = TestCreatePath("base-history-generations");
	StorageOptions options;
	options.rowgroup_max_rows = 8;
	TableId table;
	vector<BaseFileRef> generations;
	RowGroupId final_group;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		{
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{1, 10}, {2, 20}, {3, 30}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		FlushBase(domain, table);
		auto oldest = domain.CaptureSnapshot();
		generations.push_back(oldest->BaseFiles(table, 1, 1).at(0));
		unique_ptr<StorageSnapshot> middle;
		for (uint32_t round = 1; round <= 32; ++round) {
			CAPTURE(round);
			const auto target = *domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
			{
				auto update = domain.Begin();
				update->BeginStatement();
				DataChunk value;
				value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
				FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(100 + round);
				update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
				if (round == 1) {
					const auto erased = *oldest->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
					DataChunk empty;
					update->Stage(table, 1, MutationKind::DELETE, empty, {}, {&erased, 1});
				}
				update->FinishStatement();
				REQUIRE(Commit(*update).state == CommitState::COMMITTED);
			}
			const bool relocate = round % 2 != 0;
			{
				auto maintenance = domain.Begin();
				maintenance->BeginStatement();
				if (relocate) {
					const std::array<RowGroupId, 1> groups {target.location.row_group_id};
					REQUIRE(maintenance->StageBaseRelocation(table, 1, groups).files == 1);
				} else {
					REQUIRE(maintenance
					            ->StageCompaction(table, 1, target.location.row_group_id,
					                              CompactionOptions {CompactionMode::kRewriteRows})
					            .row_rewrites == 1);
				}
				maintenance->FinishStatement();
				REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
			}
			{
				auto view = domain.CaptureSnapshot();
				const auto current = view->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location;
				REQUIRE((current.row_group_id == target.location.row_group_id) == relocate);
				REQUIRE(current.ordinal == target.location.ordinal);
				final_group = current.row_group_id;
				const auto file = view->BaseFiles(table, 1, final_group).at(0);
				REQUIRE(file.object_id != generations.back().object_id);
				generations.push_back(file);
				const auto rows =
				    view->Read(table, 1, final_group, 0, view->RowGroup(table, 1, final_group).row_count, BOTH, true);
				REQUIRE(rows.data.size() == 2);
				REQUIRE((rows.metrics.delta_records > 0) == relocate);
				REQUIRE(WalProcessValue(*view, table, 1) == 100 + round);
				REQUIRE(WalProcessValue(*view, table, 3) == 30);
				REQUIRE_FALSE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
				REQUIRE(view->GetPendingBaseBytes() == 0);
			}
			REQUIRE(domain.Reclaim(1) == 0);
			if (round == 16) {
				middle = domain.CaptureSnapshot();
			}
		}
		auto check_files = [&](idx_t first) {
			std::set<string> expected;
			uint64_t expected_bytes = 0;
			for (idx_t i = first; i < generations.size(); ++i) {
				expected.insert(generations[i].relative_locator);
				expected_bytes += generations[i].file_size;
			}
			uint64_t physical_bytes = 0;
			idx_t physical_files = 0;
			const auto base = fs.JoinPath(root, "base");
			REQUIRE(fs.ListFiles(base, [&](const string &name, bool directory) {
				REQUIRE_FALSE(directory);
				const auto path = fs.JoinPath(base, name);
				REQUIRE(expected.erase(fs.JoinPath("base", name)) == 1);
				physical_bytes += fs.GetFileSize(*fs.OpenFile(path, FileFlags::FILE_FLAGS_READ));
				++physical_files;
			}));
			REQUIRE(expected.empty());
			REQUIRE(physical_files == generations.size() - first);
			REQUIRE(physical_bytes == expected_bytes);
			auto view = domain.CaptureSnapshot();
			auto cursor = view->OpenBaseFileScan();
			idx_t retired = 0, live = 0;
			uint64_t recorded_bytes = 0;
			while (const auto file = cursor->Next()) {
				recorded_bytes += file->reference.file_size;
				if (file->references) {
					++live;
					REQUIRE(file->references == 1);
					REQUIRE(file->reference.object_id == generations.back().object_id);
				} else {
					++retired;
				}
			}
			REQUIRE(live == 1);
			REQUIRE(retired == generations.size() - first - 1);
			REQUIRE(recorded_bytes == physical_bytes);
		};
		auto reclaim = [&] {
			idx_t count = 0;
			for (idx_t calls = 0; calls < 2 * generations.size() + 4 && count < 16; ++calls) {
				const auto step = domain.Reclaim(1);
				REQUIRE(step <= 1);
				count += step;
			}
			REQUIRE(count == 16);
		};
		check_files(0);
		REQUIRE(WalProcessValue(*oldest, table, 1) == 10);
		REQUIRE(WalProcessValue(*oldest, table, 2) == 20);
		REQUIRE(WalProcessValue(*oldest, table, 3) == 30);
		REQUIRE(WalProcessValue(*middle, table, 1) == 116);
		REQUIRE_FALSE(middle->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
		oldest.reset();
		reclaim();
		check_files(16);
		REQUIRE(WalProcessValue(*middle, table, 1) == 116);
		REQUIRE(WalProcessValue(*middle, table, 3) == 30);
		middle.reset();
		reclaim();
		check_files(32);
		REQUIRE(domain.Reclaim(1) == 0);
		REQUIRE_FALSE(domain.NeedsRecovery());
	}
	StorageDomain reopened(fs, manager, root, 1, options);
	REQUIRE(reopened.Reclaim(1) == 0);
	REQUIRE(reopened.CaptureSnapshot()->BaseFiles(table, 1, final_group).at(0).object_id ==
	        generations.back().object_id);
	REQUIRE(WalProcessValue(*reopened.CaptureSnapshot(), table, 1) == 132);
	REQUIRE(WalProcessValue(*reopened.CaptureSnapshot(), table, 3) == 30);
	REQUIRE_FALSE(reopened.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
	{
		const auto target = *reopened.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
		auto update = reopened.Begin();
		update->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(133);
		update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
		update->FinishStatement();
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	}
	{
		auto maintenance = reopened.Begin();
		maintenance->BeginStatement();
		REQUIRE(maintenance->StageCompaction(table, 1, final_group, CompactionOptions {CompactionMode::kRewriteRows})
		            .row_rewrites == 1);
		maintenance->FinishStatement();
		REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
	}
	REQUIRE(reopened.Reclaim(1) == 1);
	REQUIRE(reopened.Reclaim(1) == 0);
	for (const auto &file : generations) {
		REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, file.relative_locator)));
	}
	const auto view = reopened.CaptureSnapshot();
	const auto current = view->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location;
	REQUIRE(current.row_group_id > final_group);
	REQUIRE(current.ordinal == 0);
	REQUIRE(view->GetPendingBaseBytes() == 0);
	REQUIRE(WalProcessValue(*view, table, 1) == 133);
	REQUIRE(WalProcessValue(*view, table, 3) == 30);
	REQUIRE_FALSE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
	REQUIRE_FALSE(reopened.NeedsRecovery());
}

TEST_CASE("Discarded Base process checkpoints preserve original receipt and atomic disposition",
          "[rocks_base_discard_process_checkpoint][rocks_wal_fault][rocks_reclamation]") {
	const auto action = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_ACTION");
	const auto phase = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_PHASE");
	const auto operation = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_OPERATION");
	const auto root = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_ROOT");
	const auto proof = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_PROOF");
	const auto verified = FileSystem::GetEnvVariable("DUCKDB_ROCKS_WAL_PROCESS_VERIFIED");
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &plain = FileSystem::GetFileSystem(*host.instance);
	if (!action.empty()) {
		REQUIRE(operation == "discard");
		REQUIRE((phase == "before_append" || phase == "after_sync"));
		REQUIRE_FALSE(root.empty());
		REQUIRE_FALSE(proof.empty());
		if (action == "verify") {
			REQUIRE_FALSE(verified.empty());
			VerifyUnpublishedProcess(plain, manager, root, proof, verified, phase, "discard", true);
			return;
		}
		REQUIRE(action == "write");
	} else {
		REQUIRE(phase.empty());
		REQUIRE(operation.empty());
		REQUIRE(root.empty());
		REQUIRE(proof.empty());
		REQUIRE(verified.empty());
	}
	const vector<string> phases =
	    action.empty() ? vector<string> {"before_append", "after_sync"} : vector<string> {phase};
	for (const auto &point_name : phases) {
		const auto directory = action.empty() ? TestCreatePath("base-discard-process-" + point_name) : root;
		auto fault = std::make_shared<WalFault>();
		CheckpointLocalFileSystem local(directory, fault);
		BoundFileSystem fs(local, host.instance->GetContext());
		StorageOptions options;
		options.rowgroup_max_rows = 2;
		StorageDomain domain(fs, manager, directory, 1, options, Environment(fault));
		const auto initial = SeedWalProcess(domain, manager, "flush");
		auto work = domain.Begin();
		work->BeginStatement();
		local.armed = true;
		work->StageBaseFlush(initial.table, 1, RowGroupId(1));
		const auto object = local.output_object.load();
		REQUIRE(object > 0);
		const auto locator = BaseObjectLocator(object);
		REQUIRE(domain.IsFilePinned(object));
		local.target_object = object;
		local.refuse_private_cleanup = true;
		work->AbortStatement();
		REQUIRE(local.private_cleanup_refusals.load() == 1);
		REQUIRE_FALSE(domain.IsFilePinned(object));
		REQUIRE(plain.FileExists(plain.JoinPath(directory, locator)));
		work->BeginStatement();
		work->SetCatalogRecord(initial.record, "committed-discard");
		work->FinishStatement();
		auto prepared = work->PrepareCommit();
		const auto point =
		    point_name == "before_append" ? FaultMode::PAUSE_BEFORE_APPEND : FaultMode::PAUSE_AFTER_DURABLE_SYNC;
		std::atomic<uint64_t> checkpoints {0};
		fault->checkpoint = [&](FaultMode observed) {
			if (observed != point) {
				throw InternalException("Unexpected unused Base disposition checkpoint");
			}
			++checkpoints;
			if (action.empty()) {
				return;
			}
			WriteWalProcessProof(plain, proof + ".output.path", locator);
			WriteWalProcessProof(
			    plain, proof,
			    "transaction_id,table_id,catalog_object,pending_before,pending_group,output_group,phase,operation\n" +
			        std::to_string(prepared->TransactionId()) + "," + std::to_string(initial.table) + "," +
			        std::to_string(initial.record) + "," + std::to_string(initial.pending_before) + "," +
			        std::to_string(initial.pending_group) + ",1," + point_name + ",discard\npaused\n");
		};
		fault->mode = point;
		if (!action.empty()) {
			work->Commit(*prepared);
			FAIL("External discard checkpoint returned without termination");
		}
		CommitOutcome outcome {};
		std::exception_ptr error;
		std::thread writer([&] {
			try {
				outcome = work->Commit(*prepared);
			} catch (...) {
				error = std::current_exception();
			}
		});
		struct Join {
			std::thread &thread;
			std::shared_ptr<WalFault> fault;
			~Join() {
				fault->mode = FaultMode::NONE;
				fault->Release();
				if (thread.joinable()) {
					thread.join();
				}
			}
		} join {writer, fault};
		bool reached;
		{
			std::unique_lock<std::mutex> guard(fault->pause_mutex);
			reached = fault->pause_changed.wait_for(guard, std::chrono::seconds(3), [&] { return fault->paused; });
		}
		fault->mode = FaultMode::NONE;
		fault->Release();
		writer.join();
		if (error) {
			std::rethrow_exception(error);
		}
		REQUIRE(reached);
		REQUIRE(checkpoints.load() == 1);
		REQUIRE(outcome.state == CommitState::COMMITTED);
		REQUIRE(domain.ResolveCommit(prepared->TransactionId()).state == CommitState::COMMITTED);
		REQUIRE(domain.CaptureSnapshot()->CatalogRecord(initial.record) == std::optional<string>("committed-discard"));
		REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == initial.pending_before);
		REQUIRE(domain.CaptureSnapshot()->BaseFiles(initial.table, 1, 1).empty());
		REQUIRE(WalProcessValue(*domain.CaptureSnapshot(), initial.table, 1) == 100);
		REQUIRE(WalProcessValue(*domain.CaptureSnapshot(), initial.table, 3) == 30);
		REQUIRE(domain.Reclaim(1) == 1);
		REQUIRE(domain.Reclaim(1) == 0);
		REQUIRE_FALSE(plain.FileExists(plain.JoinPath(directory, locator)));
		REQUIRE_FALSE(domain.NeedsRecovery());
	}
}

TEST_CASE("Automatic Base publication recovers from a real shared WBM stall behind bitmap flush",
          "[rocks_base_wbm_progress]") {
	using namespace migration;
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB host(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	auto fault = std::make_shared<WalFault>();
	auto native = domain_detail::CreateHostNativeResources(manager);
	REQUIRE(native->SetEnvironmentBeforeOpen(Environment(fault).env).ok());
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions storage;
	storage.rowgroup_max_rows = 1;
	const auto root = TestCreatePath("base-shared-wbm-progress");
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, storage, backend);
	const auto table = Seed(*domain);
	for (int64_t key : {0, 1}) {
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk row;
		Rows(row, manager.GetBufferAllocator(), {{key, key * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, row, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		if (key == 0) {
			FlushBase(*domain, table);
		}
	}
	auto old = domain->CaptureSnapshot();
	const auto location = old->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location;
	const auto pending = native->pending_node_bytes();
	REQUIRE(pending > 0);
	auto observed = std::make_shared<ObservedBitmapMerge>(native);
	rocksdb::Options options;
	native->ConfigureDatabase(options);
	native->ConfigureColumnFamily(options);
	options.merge_operator = observed;
	options.create_if_missing = true;
	std::unique_ptr<rocksdb::DB> bitmap_db;
	REQUIRE(rocksdb::DB::Open(options, TestCreatePath("base-shared-wbm-bitmap"), &bitmap_db).ok());
	DeleteBitmap bitmap(7, 65536);
	const std::array<uint32_t, 2> deleted {1, 3};
	REQUIRE(bitmap.AddDeleted(deleted).ok());
	const auto key = codec::DeleteBitmapKey(7);
	const auto encoded = codec::EncodeDeleteBitmap(bitmap);
	REQUIRE(bitmap_db->Merge({}, key, encoded).ok());
	REQUIRE(bitmap_db->Merge({}, key, encoded).ok());
	REQUIRE(bitmap_db->Put({}, "payload", std::string(1ULL << 20, 'x')).ok());
	auto lane = native->TryAcquireMerge();
	REQUIRE(lane);
	auto wbm = native->write_buffer_manager();
	const auto original_limit = wbm->buffer_size();
	std::thread flush;
	std::atomic<bool> flushed {false};
	rocksdb::Status flush_result;
	std::shared_ptr<BaseMaintenance> runtime;
	std::unique_ptr<BaseMaintenanceRegistration> registration;
	struct Finish {
		std::function<void()> release;
		~Finish() {
			release();
		}
	} finish {[&] {
		fault->mode.store(FaultMode::NONE);
		fault->Release();
		lane.reset();
		wbm->SetBufferSize(original_limit);
		if (flush.joinable()) {
			flush.join();
		}
		registration.reset();
		runtime.reset();
	}};
	auto wait = [](const std::function<bool()> &ready) {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
		while (!ready() && std::chrono::steady_clock::now() < deadline) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return ready();
	};
	observed->entered.store(false);
	flush = std::thread([&] {
		flush_result = bitmap_db->Flush(rocksdb::FlushOptions {});
		flushed.store(true);
	});
	const bool bitmap_waiting = wait([&] { return observed->entered.load(); }) && !flushed.load();
	fault->mode.store(FaultMode::PAUSE_AFTER_DURABLE_SYNC);
	runtime = std::make_shared<BaseMaintenance>(*host.instance, native);
	registration = runtime->Register(domain);
	bool paused = false;
	{
		std::unique_lock<std::mutex> guard(fault->pause_mutex);
		paused = fault->pause_changed.wait_for(guard, std::chrono::seconds(8), [&] { return fault->paused; });
	}
	const auto pressured_limit = MaxValue<uint64_t>(1, wbm->memory_usage() / 2);
	if (paused) {
		wbm->SetBufferSize(pressured_limit);
	}
	fault->mode.store(FaultMode::NONE);
	fault->Release();
	const bool stalled = paused && wait([&] { return wbm->IsStallActive(); });
	bool retained_write = stalled, retained_pending = stalled;
	for (idx_t observation = 0; observation < 3 && stalled; ++observation) {
		std::this_thread::sleep_for(std::chrono::milliseconds(25));
		retained_write = retained_write && wbm->IsStallActive() && native->stats().write_headroom_in_use_bytes > 0;
		retained_pending = retained_pending && native->pending_node_bytes() == pending && !flushed.load();
	}
	const auto held = native->stats().active_merges;
	lane.reset();
	const bool progressed = wait([&] { return flushed.load() && native->pending_node_bytes() == 0; });
	const bool kept_pressure = wbm->buffer_size() == pressured_limit;
	finish.release();
	REQUIRE(bitmap_waiting);
	REQUIRE(paused);
	REQUIRE(stalled);
	REQUIRE(retained_write);
	REQUIRE(retained_pending);
	REQUIRE(held == 1);
	REQUIRE(progressed);
	REQUIRE(kept_pressure);
	REQUIRE(flush_result.ok());
	std::string value;
	REQUIRE(bitmap_db->Get({}, key, &value).ok());
	const auto decoded = codec::DecodeDeleteBitmap(value, 7, 65536);
	REQUIRE(decoded.ok());
	REQUIRE(decoded.value().cardinality() == 2);
	auto current = domain->CaptureSnapshot();
	REQUIRE(current->BaseFiles(table, 1, location.row_group_id).size() == 1);
	REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location == location);
	REQUIRE(current->Read(table, 1, location.row_group_id, location.ordinal, 1, BOTH)
	            .data.GetValue(1, 0)
	            .GetValue<int64_t>() == 10);
	REQUIRE(old->BaseFiles(table, 1, location.row_group_id).empty());
	REQUIRE(
	    old->Read(table, 1, location.row_group_id, location.ordinal, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() ==
	    10);
	REQUIRE_FALSE(domain->NeedsRecovery());
	current.reset();
	old.reset();
	domain.reset();
	{
		StorageDomain reopened(fs, manager, root, 1, storage, backend);
		auto view = reopened.CaptureSnapshot();
		REQUIRE(view->GetPendingBaseBytes() == 0);
		REQUIRE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location == location);
		REQUIRE(view->Read(table, 1, location.row_group_id, location.ordinal, 1, BOTH)
		            .data.GetValue(1, 0)
		            .GetValue<int64_t>() == 10);
	}
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
}

TEST_CASE("Automatic Base rewrite preserves original tablet writer isolation through paused output",
          "[rocks_maintenance_tablet_isolation]") {
	const auto other = GENERATE(false, true);
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB host(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	const auto root = TestCreatePath("maintenance-tablet-isolation-" + std::to_string(other));
	auto fault = std::make_shared<WalFault>();
	CheckpointLocalFileSystem local(root, fault);
	BoundFileSystem fs(local, host.instance->GetContext());
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	const auto table = Seed(*domain, true);
	for (TabletId tablet = 1; tablet <= 2; ++tablet) {
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{int64_t(tablet * 2 - 1), 10}, {int64_t(tablet * 2), 20}});
		insert->Stage(table, tablet, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		FlushBase(*domain, table, tablet);
	}
	auto old = domain->CaptureSnapshot();
	{
		auto change = domain->Begin();
		const auto removed = change->Lookup(table, 1, EncodePrimaryKey(int64_t(2))).value();
		change->BeginStatement();
		DataChunk empty;
		change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&removed, 1});
		change->FinishStatement();
		REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	}
	fault->mode = FaultMode::PAUSE_BEFORE_BASE_PAYLOAD_WRITE;
	local.armed = true;
	auto runtime = std::make_shared<BaseMaintenance>(*host.instance, native);
	auto registration = runtime->Register(domain);
	std::mutex mutex;
	std::condition_variable changed;
	std::thread writer;
	std::stop_source stop;
	bool ready = false, done = false;
	CommitState outcome = CommitState::UNKNOWN;
	std::exception_ptr error;
	struct Cleanup {
		std::thread &writer;
		std::stop_source &stop;
		std::shared_ptr<WalFault> fault;
		~Cleanup() {
			stop.request_stop();
			fault->mode = FaultMode::NONE;
			fault->Release();
			if (writer.joinable()) {
				writer.join();
			}
		}
	} cleanup {writer, stop, fault};
	{
		std::unique_lock<std::mutex> guard(fault->pause_mutex);
		REQUIRE(fault->pause_changed.wait_for(guard, std::chrono::seconds(8), [&] { return fault->paused; }));
	}
	const auto output = local.output_object.load();
	const auto attempts = domain->Metrics().write_attempts;
	writer = std::thread([&] {
		try {
			const TabletId tablet = other ? 2 : 1;
			auto transaction = domain->Begin();
			const auto target = transaction->Lookup(table, tablet, EncodePrimaryKey(int64_t(tablet * 2 - 1))).value();
			transaction->BeginStatement();
			DataChunk value;
			value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
			FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(777);
			transaction->Stage(table, tablet, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
			transaction->FinishStatement();
			auto prepared = transaction->PrepareCommit();
			{
				std::lock_guard<std::mutex> guard(mutex);
				ready = true;
			}
			changed.notify_all();
			const auto result = transaction->Commit(*prepared, stop.get_token());
			{
				std::lock_guard<std::mutex> guard(mutex);
				outcome = result.state;
				done = true;
			}
		} catch (...) {
			std::lock_guard<std::mutex> guard(mutex);
			error = std::current_exception();
			done = true;
		}
		changed.notify_all();
	});
	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return ready || done; }));
		REQUIRE(ready);
		if (other) {
			REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done; }));
			REQUIRE(outcome == CommitState::COMMITTED);
		} else {
			REQUIRE_FALSE(changed.wait_for(guard, std::chrono::milliseconds(150), [&] { return done; }));
			REQUIRE(domain->Metrics().write_attempts == attempts);
		}
	}
	fault->mode = FaultMode::NONE;
	fault->Release();
	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(8), [&] { return done; }));
	}
	writer.join();
	if (error) {
		std::rethrow_exception(error);
	}
	REQUIRE(outcome == (other ? CommitState::COMMITTED : CommitState::REJECTED));
	bool published = false;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
	while (std::chrono::steady_clock::now() < deadline) {
		auto view = domain->CaptureSnapshot();
		const auto target = view->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).value();
		if (target.location.row_group_id != 1) {
			REQUIRE(view->BaseFiles(table, 1, target.location.row_group_id).at(0).object_id == output);
			REQUIRE(view->Read(table, 1, target.location.row_group_id, target.location.ordinal, 1, BOTH)
			            .data.GetValue(1, 0)
			            .GetValue<int64_t>() == 10);
			REQUIRE_FALSE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
			published = true;
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(published);
	REQUIRE(old->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
	REQUIRE(old->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
	registration.reset();
	runtime.reset();
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
}

TEST_CASE("Tablet maintenance ownership returns before retained failed cancelled or completed handles release",
          "[rocks_maintenance_scope_lifecycle]") {
	const auto mode = GENERATE(0, 1, 2, 3, 4, 5, 6);
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	StorageDomain domain(FileSystem::GetFileSystem(*host.instance), manager,
	                     TestCreatePath("maintenance-scope-lifecycle-" + std::to_string(mode)), 1, options);
	const auto table = Seed(domain, true);
	for (TabletId tablet = 1; tablet <= 2; ++tablet) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{int64_t(tablet * 2 - 1), 10}, {int64_t(tablet * 2), 20}});
		insert->Stage(table, tablet, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		FlushBase(domain, table, tablet);
	}
	auto maintenance = domain.BeginMaintenance(table, 1);
	unique_ptr<PreparedCommit> retained;
	if (mode == 0) {
		maintenance->FinishRead();
	} else if (mode == 1) {
		maintenance->Rollback();
	} else if (mode == 2) {
		maintenance.reset();
	} else {
		maintenance->BeginStatement();
		CompactionOptions limits;
		limits.mode = CompactionMode::kRewriteRows;
		if (mode == 3) {
			limits.max_groups = 0;
			REQUIRE_THROWS(maintenance->StageCompaction(table, 1, 1, limits));
		} else {
			maintenance->StageCompaction(table, mode == 4 ? 2 : 1, 1, limits);
			maintenance->FinishStatement();
			if (mode == 4) {
				REQUIRE_THROWS(maintenance->PrepareCommit());
			} else {
				retained = maintenance->PrepareCommit();
				if (mode == 5) {
					std::stop_source stop;
					stop.request_stop();
					REQUIRE_THROWS(maintenance->Commit(*retained, stop.get_token()));
				} else {
					REQUIRE(maintenance->Commit(*retained).state == CommitState::COMMITTED);
				}
			}
		}
	}
	std::mutex mutex;
	std::condition_variable changed;
	bool done = false;
	CommitState outcome = CommitState::UNKNOWN;
	std::exception_ptr error;
	std::jthread writer([&](std::stop_token stop) {
		try {
			auto change = domain.Begin();
			const auto target = change->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).value();
			change->BeginStatement();
			DataChunk value;
			value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
			FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(808);
			change->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
			change->FinishStatement();
			auto prepared = change->PrepareCommit();
			const auto result = change->Commit(*prepared, stop);
			std::lock_guard<std::mutex> guard(mutex);
			outcome = result.state;
			done = true;
		} catch (...) {
			std::lock_guard<std::mutex> guard(mutex);
			error = std::current_exception();
			done = true;
		}
		changed.notify_all();
	});
	{
		std::unique_lock<std::mutex> guard(mutex);
		CAPTURE(mode);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done; }));
	}
	writer.join();
	if (error) {
		std::rethrow_exception(error);
	}
	REQUIRE(outcome == CommitState::COMMITTED);
	auto view = domain.CaptureSnapshot();
	const auto target = view->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).value();
	REQUIRE(view->Read(table, 1, target.location.row_group_id, target.location.ordinal, 1, BOTH)
	            .data.GetValue(1, 0)
	            .GetValue<int64_t>() == 808);
}

TEST_CASE("Tablet maintenance admission cancels before taking a snapshot and failed construction returns accounting",
          "[rocks_maintenance_scope_cancel]") {
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*host.instance), manager, TestCreatePath("maintenance-scope-cancel"),
	                     1);
	const auto table = Seed(domain);
	const auto before = manager.GetUsedMemory();
	for (idx_t attempt = 0; attempt < 10; ++attempt) {
		REQUIRE_THROWS(domain.BeginMaintenance(table, 999));
		REQUIRE(manager.GetUsedMemory() == before);
	}
	auto maintenance = domain.BeginMaintenance(table, 1);
	const auto held = manager.GetUsedMemory();
	const auto attempts = domain.Metrics().write_attempts;
	std::mutex mutex;
	std::condition_variable changed;
	bool started = false, done = false, cancelled = false;
	std::exception_ptr error;
	std::jthread waiter([&](std::stop_token stop) {
		{
			std::lock_guard<std::mutex> guard(mutex);
			started = true;
		}
		changed.notify_all();
		try {
			auto blocked = domain.BeginMaintenance(table, 1, stop);
			blocked->FinishRead();
		} catch (const InterruptException &) {
			std::lock_guard<std::mutex> guard(mutex);
			cancelled = true;
		} catch (...) {
			std::lock_guard<std::mutex> guard(mutex);
			error = std::current_exception();
		}
		{
			std::lock_guard<std::mutex> guard(mutex);
			done = true;
		}
		changed.notify_all();
	});
	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return started; }));
		REQUIRE_FALSE(changed.wait_for(guard, std::chrono::milliseconds(150), [&] { return done; }));
	}
	waiter.request_stop();
	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done; }));
	}
	waiter.join();
	if (error) {
		std::rethrow_exception(error);
	}
	REQUIRE(cancelled);
	REQUIRE(manager.GetUsedMemory() == held);
	REQUIRE(domain.Metrics().write_attempts == attempts);
	maintenance->FinishRead();
	maintenance.reset();
	REQUIRE(manager.GetUsedMemory() == before);
	auto next = domain.BeginMaintenance(table, 1);
	next->FinishRead();
}

TEST_CASE("Table policy and DROP publication wait for tablet maintenance before changing its definition",
          "[rocks_maintenance_table_definition]") {
	const auto drop = GENERATE(false, true);
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*host.instance), manager,
	                     TestCreatePath("maintenance-table-definition-" + std::to_string(drop)), 1);
	const auto table = Seed(domain);
	auto maintenance = domain.BeginMaintenance(table, 1);
	const auto attempts = domain.Metrics().write_attempts;
	std::mutex mutex;
	std::condition_variable changed;
	bool ready = false, done = false;
	CommitState outcome = CommitState::UNKNOWN;
	std::exception_ptr error;
	std::jthread writer([&](std::stop_token stop) {
		try {
			auto change = domain.Begin();
			change->BeginStatement();
			if (drop) {
				change->DropTable(table);
			} else {
				BaseStorageOverrides policy;
				policy.flush_wait_ms = 7;
				change->SetBaseStoragePolicy(table, policy);
			}
			change->FinishStatement();
			auto prepared = change->PrepareCommit();
			{
				std::lock_guard<std::mutex> guard(mutex);
				ready = true;
			}
			changed.notify_all();
			const auto result = change->Commit(*prepared, stop);
			std::lock_guard<std::mutex> guard(mutex);
			outcome = result.state;
			done = true;
		} catch (...) {
			std::lock_guard<std::mutex> guard(mutex);
			error = std::current_exception();
			done = true;
		}
		changed.notify_all();
	});
	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return ready || done; }));
		REQUIRE(ready);
		REQUIRE_FALSE(changed.wait_for(guard, std::chrono::milliseconds(150), [&] { return done; }));
	}
	REQUIRE(domain.Metrics().write_attempts == attempts);
	maintenance->FinishRead();
	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done; }));
	}
	writer.join();
	if (error) {
		std::rethrow_exception(error);
	}
	REQUIRE(outcome == CommitState::COMMITTED);
	if (drop) {
		REQUIRE_THROWS(domain.CaptureSnapshot()->Table(table));
	} else {
		REQUIRE(domain.CaptureSnapshot()->Table(table).definition.base_storage.flush_wait_ms == 7);
	}
}

TEST_CASE("A multi tablet foreground batch waits for every maintenance scope and publishes one atomic WAL batch",
          "[rocks_maintenance_multi_tablet]") {
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*host.instance), manager, TestCreatePath("maintenance-multi-tablet"),
	                     1);
	const auto table = Seed(domain, true);
	auto first = domain.BeginMaintenance(table, 1);
	auto second = domain.BeginMaintenance(table, 2);
	std::mutex mutex;
	std::condition_variable changed;
	bool ready = false, done = false;
	CommitState outcome = CommitState::UNKNOWN;
	std::exception_ptr error;
	std::jthread writer([&](std::stop_token stop) {
		try {
			auto transaction = domain.Begin();
			transaction->BeginStatement();
			for (TabletId tablet = 1; tablet <= 2; ++tablet) {
				DataChunk data;
				Rows(data, manager.GetBufferAllocator(), {{int64_t(tablet), int64_t(tablet * 10)}});
				transaction->Stage(table, tablet, MutationKind::INSERT, data, BOTH);
			}
			transaction->FinishStatement();
			auto prepared = transaction->PrepareCommit();
			{
				std::lock_guard<std::mutex> guard(mutex);
				ready = true;
			}
			changed.notify_all();
			const auto result = transaction->Commit(*prepared, stop);
			std::lock_guard<std::mutex> guard(mutex);
			outcome = result.state;
			done = true;
		} catch (...) {
			std::lock_guard<std::mutex> guard(mutex);
			error = std::current_exception();
			done = true;
		}
		changed.notify_all();
	});
	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return ready || done; }));
		REQUIRE(ready);
		REQUIRE_FALSE(changed.wait_for(guard, std::chrono::milliseconds(150), [&] { return done; }));
	}
	const auto attempts = domain.Metrics().write_attempts;
	const auto absent = [&] {
		auto view = domain.CaptureSnapshot();
		REQUIRE_FALSE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
		REQUIRE_FALSE(view->Lookup(table, 2, EncodePrimaryKey(int64_t(2))));
		REQUIRE(domain.Metrics().write_attempts == attempts);
	};
	absent();
	first->FinishRead();
	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE_FALSE(changed.wait_for(guard, std::chrono::milliseconds(150), [&] { return done; }));
	}
	absent();
	second->FinishRead();
	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done; }));
	}
	writer.join();
	if (error) {
		std::rethrow_exception(error);
	}
	REQUIRE(outcome == CommitState::COMMITTED);
	REQUIRE(domain.Metrics().write_attempts == attempts + 1);
	auto view = domain.CaptureSnapshot();
	REQUIRE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
	REQUIRE(view->Lookup(table, 2, EncodePrimaryKey(int64_t(2))));
}

TEST_CASE("Maintenance ownership can make progress when the existing pressure registry budget is occupied",
          "[rocks_maintenance_scope_pressure]") {
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	const auto root = TestCreatePath("maintenance-scope-pressure");
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
	}
	auto core =
	    make_shared_ptr<domain_detail::DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	core->pressure_memory.Resize(core->options.max_metadata_bytes);
	const auto occupied = manager.GetUsedMemory();
	{
		domain_detail::TabletMaintenanceGuard guard(core, {table, 1}, {});
		REQUIRE(core->pressure_memory.bytes == core->options.max_metadata_bytes);
		REQUIRE(core->maintenance_scopes.count({table, 1}) == 1);
	}
	REQUIRE(core->maintenance_scopes.empty());
	REQUIRE(manager.GetUsedMemory() == occupied);
}

namespace {
void VerifyDefaultPendingCapacity(bool capacity, const string &retained_root = {}, uint64_t retained_rows = 0) {
	constexpr idx_t payload_bytes = 1ULL << 20;
	constexpr idx_t preflight_rows = 128;
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB host(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	const auto baseline = manager.GetUsedMemory();
	const auto root = retained_root.empty()
	                      ? TestCreatePath(capacity ? "pending-default-eight-gib" : "pending-wide-preflight")
	                      : retained_root;
	auto fault = std::make_shared<WalFault>();
	CheckpointLocalFileSystem local(root, fault);
	BoundFileSystem fs(local, host.instance->GetContext());
	auto authority = std::make_shared<domain_detail::HostNativeAdmission>(manager);
	auto created = migration::NativeResources::Create(authority);
	REQUIRE(created.ok());
	auto native = std::move(created.value());
	REQUIRE(native->pending_node_hard_bytes() == 8ULL << 30);
	REQUIRE(native->pending_tablet_hard_bytes() == 1ULL << 30);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	REQUIRE(options.rowgroup_max_rows == 524288);
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	TableId table;
	if (retained_root.empty()) {
		auto create = domain->Begin();
		create->BeginStatement();
		table = create->CreateTable(
		    {{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, false}}, 1, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10}});
		create->FinishStatement();
		REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	} else {
		const auto tables = domain->CaptureSnapshot()->Tables();
		REQUIRE(tables.size() == 1);
		table = tables.front();
	}
	const auto value = [&](int64_t key) {
		string result(payload_bytes, char('a' + uint64_t(key + 10000) % 26));
		const auto prefix = std::to_string(key) + ":";
		result.replace(0, prefix.size(), prefix);
		return result;
	};
	const auto stage = [&](StorageTransaction &transaction, TabletId tablet, int64_t key) {
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR}, 1);
		FlatVector::Writer<int64_t>(input.data[0], 1).WriteValue(key);
		const auto text = value(key);
		FlatVector::Writer<string_t>(input.data[1], 1).WriteValue(string_t(text));
		transaction.BeginStatement();
		transaction.Stage(table, tablet, MutationKind::INSERT, input, BOTH);
		transaction.FinishStatement();
	};
	unique_ptr<StorageSnapshot> pending_preflight;
	if (retained_root.empty()) {
		for (idx_t row = 0; row < preflight_rows; ++row) {
			auto insert = domain->Begin();
			stage(*insert, 1, -int64_t(row) - 1);
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		pending_preflight = domain->CaptureSnapshot();
		FlushBase(*domain, table);
		REQUIRE(native->pending_node_bytes() == 0);
	}

	const auto verify = [&](StorageSnapshot &view, uint64_t rows, bool sentinel) {
		uint64_t seen = 0;
		for (TabletId tablet = 1; tablet <= 10; ++tablet) {
			ScanReadPlan plan;
			plan.batch_rows = 1;
			auto scan = view.OpenColumnScan(table, tablet, plan);
			uint64_t tablet_seen = 0;
			while (auto batch = scan->Next()) {
				REQUIRE(batch->data.size() == 1);
				const auto key = batch->data.GetValue(0, 0).GetValue<int64_t>();
				if (tablet == 1) {
					REQUIRE(((key < 0 && key >= -int64_t(preflight_rows)) || (sentinel && key == 0)));
				} else {
					REQUIRE(key >= 1);
					REQUIRE(uint64_t(key) <= rows);
					REQUIRE(TabletId((key - 1) % 9 + 2) == tablet);
				}
				REQUIRE(batch->data.GetValue(1, 0).GetValue<string>() == value(key));
				const auto target = view.Lookup(table, tablet, EncodePrimaryKey(key));
				REQUIRE(target);
				auto point = view.Read(table, tablet, target->location.row_group_id, target->location.ordinal, 1, BOTH);
				REQUIRE(point.data.GetValue(0, 0).GetValue<int64_t>() == key);
				REQUIRE(point.data.GetValue(1, 0).GetValue<string>() == value(key));
				const auto expected_key = tablet == 1 ? (tablet_seen < preflight_rows ? -int64_t(tablet_seen) - 1 : 0)
				                                      : int64_t(tablet_seen * 9 + tablet - 1);
				REQUIRE(key == expected_key);
				++tablet_seen;
				++seen;
			}
			const auto expected =
			    tablet == 1 ? preflight_rows + idx_t(sentinel) : rows / 9 + idx_t(tablet - 2 < rows % 9);
			REQUIRE(tablet_seen == expected);
		}
		REQUIRE(seen == preflight_rows + idx_t(sentinel) + rows);
	};
	if (!retained_root.empty()) {
		REQUIRE(retained_rows > 0);
		REQUIRE(retained_rows <= 11000);
		REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes() == 0);
		REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes(table) == 0);
		domain->Reclaim();
		domain.reset();
		domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
		verify(*domain->CaptureSnapshot(), retained_rows, true);
		REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes() == 0);
		REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes(table) == 0);
		for (TabletId tablet = 1; tablet <= 10; ++tablet) {
			REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes(table, tablet) == 0);
		}
		REQUIRE(native->stats().active_merges == 0);
		REQUIRE(native->stats().active_iterators == 0);
		REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
		domain.reset();
		backend.native_resources.reset();
		native.reset();
		REQUIRE(manager.GetUsedMemory() == baseline);
		return;
	}
	verify(*pending_preflight, 0, false);
	verify(*domain->CaptureSnapshot(), 0, false);
	pending_preflight.reset();
	const auto inspect_files = [&] {
		std::array<uint64_t, 4> totals {};
		for (const auto &directory : {string("base"), string("delta")}) {
			const auto path = fs.JoinPath(root, directory);
			REQUIRE(fs.ListFiles(path, [&](OpenFileInfo &info) {
				const auto &name = info.path;
				if (FileSystem::IsDirectory(info) ||
				    !(StringUtil::EndsWith(name, ".yhb") || StringUtil::EndsWith(name, ".log") ||
				      StringUtil::EndsWith(name, ".sst"))) {
					return;
				}
				idx_t bytes = 0;
				REQUIRE(info.extended_info);
				REQUIRE(info.extended_info->TryGetOption<idx_t>("file_size", bytes));
				if (StringUtil::EndsWith(name, ".yhb")) {
					++totals[0];
					totals[1] += bytes;
				} else {
					totals[StringUtil::EndsWith(name, ".log") ? 2 : 3] += bytes;
				}
			}));
		}
		return totals;
	};
	REQUIRE(inspect_files()[0] > 0);
	if (!capacity) {
		return;
	}
	{
		auto insert = domain->Begin();
		stage(*insert, 1, 0);
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	fault->mode = FaultMode::PAUSE_BEFORE_BASE_PAYLOAD_WRITE;
	local.armed = true;
	auto runtime = std::make_shared<BaseMaintenance>(*host.instance, native);
	auto registration = runtime->Register(domain);
	std::jthread writer;
	struct Cleanup {
		std::jthread &writer;
		std::shared_ptr<WalFault> fault;
		~Cleanup() {
			writer.request_stop();
			fault->mode = FaultMode::NONE;
			fault->Release();
			if (writer.joinable()) {
				writer.join();
			}
		}
	};

	const auto started = std::chrono::steady_clock::now();
	const auto deadline = started + std::chrono::minutes(8);
	std::atomic<uint64_t> committed {0}, rejected {0}, native_refusals {0}, target {UINT64_MAX};
	std::atomic<uint64_t> resumed_pending {UINT64_MAX};
	std::atomic<bool> released {false}, failed {false}, done {false};
	std::exception_ptr error;
	const auto proof_name = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	unique_ptr<FileHandle> proof;
	if (!proof_name.empty()) {
		proof = fs.OpenFile(proof_name + ".capacity.csv",
		                    FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		string header = "phase,elapsed_ms,committed,rejected,native_refusals,pending,host_used,native_host_peak,base_"
		                "files,base_bytes,wal_bytes,sst_bytes\n";
		fs.Write(*proof, header.data(), header.size(), 0);
	}
	const auto report = [&](const char *phase) {
		if (!proof) {
			return;
		}
		const auto elapsed =
		    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
		const auto physical = inspect_files();
		string line(phase);
		for (auto entry : {uint64_t(elapsed), committed.load(), rejected.load(), native_refusals.load(),
		                   native->pending_node_bytes(), uint64_t(manager.GetUsedMemory()),
		                   authority->peakWorkspaceMemoryBytes(), physical[0], physical[1], physical[2], physical[3]}) {
			line += "," + std::to_string(entry);
		}
		line += "\n";
		fs.Write(*proof, line.data(), line.size(), idx_t(proof->GetFileSize()));
		proof->Sync();
	};
	Cleanup cleanup {writer, fault};
	{
		std::unique_lock<std::mutex> guard(fault->pause_mutex);
		REQUIRE(fault->pause_changed.wait_for(guard, std::chrono::seconds(45), [&] { return fault->paused; }));
	}
	writer = std::jthread([&](std::stop_token stop) {
		try {
			while (!stop.stop_requested() && committed.load() < target.load()) {
				if (std::chrono::steady_clock::now() >= deadline || committed.load() >= 11000) {
					throw InterruptException("Default pending capacity producer deadline");
				}
				const auto key = int64_t(committed.load() + 1);
				auto insert = domain->Begin();
				try {
					stage(*insert, TabletId((key - 1) % 9 + 2), key);
					auto prepared = insert->PrepareCommit();
					const auto result = insert->Commit(*prepared, stop, [&] {
						if (std::chrono::steady_clock::now() >= deadline) {
							throw InterruptException("Default pending capacity commit deadline");
						}
					});
					if (result.state == CommitState::UNKNOWN) {
						throw TransactionException("Default pending capacity commit UNKNOWN");
					}
					if (result.state == CommitState::COMMITTED) {
						++committed;
						if (released.load() && resumed_pending.load() == UINT64_MAX) {
							resumed_pending = native->pending_node_bytes();
						}
					} else {
						++rejected;
						insert->Rollback();
					}
				} catch (const TransactionException &ex) {
					const string message(ex.what());
					if (message.find("Rocks native resource backpressure") == string::npos || domain->NeedsRecovery()) {
						throw;
					}
					insert->Rollback();
					++native_refusals;
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
				}
			}
		} catch (const InterruptException &) {
			if (!stop.stop_requested()) {
				error = std::current_exception();
				failed = true;
			}
		} catch (...) {
			error = std::current_exception();
			failed = true;
		}
		done = true;
	});
	while (!failed.load() && !native->PendingNodeStalled() && std::chrono::steady_clock::now() < deadline) {
		report("fill");
		std::this_thread::sleep_for(std::chrono::seconds(1));
	}
	REQUIRE_FALSE(failed.load());
	REQUIRE(native->PendingNodeStalled());
	const auto count = committed.load(), peak = native->pending_node_bytes();
	const auto attempts = domain->Metrics().write_attempts;
	REQUIRE(peak < native->pending_node_hard_bytes());
	REQUIRE(peak >= native->pending_node_hard_bytes() - 2 * payload_bytes);
	std::this_thread::sleep_for(std::chrono::milliseconds(150));
	REQUIRE(committed.load() == count);
	REQUIRE(native->pending_node_bytes() == peak);
	REQUIRE(domain->Metrics().write_attempts == attempts);
	auto old = domain->CaptureSnapshot();
	REQUIRE(old->GetPendingBaseBytes() == peak);
	REQUIRE(old->GetPendingBaseBytes(table) == peak);
	uint64_t tablet_pending = 0;
	for (TabletId tablet = 1; tablet <= 10; ++tablet) {
		const auto bytes = old->GetPendingBaseBytes(table, tablet);
		REQUIRE(bytes < native->pending_tablet_hard_bytes());
		tablet_pending += bytes;
	}
	REQUIRE(tablet_pending == peak);
	REQUIRE_FALSE(old->Lookup(table, TabletId(count % 9 + 2), EncodePrimaryKey(int64_t(count + 1))));
	report("hard_wait");
	target = count + 3;
	released = true;
	fault->mode = FaultMode::NONE;
	fault->Release();
	while (!done.load() && std::chrono::steady_clock::now() < deadline) {
		report("resume_wait");
		std::this_thread::sleep_for(std::chrono::seconds(1));
	}
	REQUIRE(done.load());
	writer.join();
	if (error) {
		std::rethrow_exception(error);
	}
	REQUIRE(committed.load() == target.load());
	REQUIRE(resumed_pending.load() <= (2ULL << 30) + 2 * payload_bytes);
	report("resumed");
	while (native->pending_node_bytes() && std::chrono::steady_clock::now() < deadline) {
		report("drain");
		std::this_thread::sleep_for(std::chrono::seconds(1));
	}
	REQUIRE(native->pending_node_bytes() == 0);
	registration.reset();
	runtime.reset();
	report("verify");
	verify(*old, count, true);
	verify(*domain->CaptureSnapshot(), target.load(), true);
	REQUIRE(old->GetPendingBaseBytes(table) == peak);
	old.reset();
	domain->Reclaim();
	domain.reset();
	domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	verify(*domain->CaptureSnapshot(), target.load(), true);
	REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes() == 0);
	REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes(table) == 0);
	for (TabletId tablet = 1; tablet <= 10; ++tablet) {
		REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes(table, tablet) == 0);
	}
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	report("final");
	domain.reset();
	backend.native_resources.reset();
	native.reset();
	REQUIRE(manager.GetUsedMemory() == baseline);
}
} // namespace

TEST_CASE("Default byte sealed wide rowgroups flush without raising any resource budget",
          "[rocks_pending_wide_preflight]") {
	VerifyDefaultPendingCapacity(false);
}

TEST_CASE("Actual default eight GiB pending capacity retains hard wait recovery and snapshot data",
          "[.][rocks_pending_default_capacity]") {
	VerifyDefaultPendingCapacity(true);
}

TEST_CASE("Protected tablet maintenance preserves concurrent other tablet pending totals",
          "[rocks_pending_table_rebase]") {
	const auto other_flush = GENERATE(false, true);
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*host.instance), manager,
	                     TestCreatePath("pending-table-rebase-" + std::to_string(other_flush)), 1);
	const auto table = Seed(domain, true);
	const auto insert = [&](TabletId tablet, int64_t key) {
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{key, key * 10}});
		transaction->Stage(table, tablet, MutationKind::INSERT, input, BOTH);
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	};
	insert(1, 1);
	if (other_flush) {
		insert(2, 2);
	}
	auto maintenance = domain.BeginMaintenance(table, 1);
	maintenance->BeginStatement();
	maintenance->StageBaseFlush(table, 1, RowGroupId(1));
	maintenance->FinishStatement();
	auto prepared = maintenance->PrepareCommit();
	if (other_flush) {
		FlushBase(domain, table, 2);
	} else {
		insert(2, 2);
	}
	auto old = domain.CaptureSnapshot();
	const auto before = old->GetPendingBaseBytes();
	const auto other = old->GetPendingBaseBytes(table, 2);
	REQUIRE((other > 0) == !other_flush);
	REQUIRE(maintenance->Commit(*prepared).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	REQUIRE(current->GetPendingBaseBytes() == other);
	REQUIRE(current->GetPendingBaseBytes(table, 1) == 0);
	REQUIRE(current->GetPendingBaseBytes(table, 2) == other);
	REQUIRE(current->GetPendingBaseBytes(table) == other);
	REQUIRE(old->GetPendingBaseBytes(table) == before);
	FlushBase(domain, table, 2);
	REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes(table) == 0);
	REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == 0);
}

TEST_CASE("Retained default pending capacity data completes original reclamation and full reopen checks",
          "[.][rocks_pending_capacity_reopen]") {
	const auto root = FileSystem::GetEnvVariable("DUCKDB_ROCKS_CAPACITY_REOPEN_ROOT");
	const auto rows = FileSystem::GetEnvVariable("DUCKDB_ROCKS_CAPACITY_REOPEN_ROWS");
	REQUIRE_FALSE(root.empty());
	REQUIRE_FALSE(rows.empty());
	VerifyDefaultPendingCapacity(true, root, std::stoull(rows));
}

TEST_CASE("Original explicit analysis WAL faults preserve old owners and recover exactly one statistics record",
          "[rocks_analyzed_wal]") {
	const auto external = GENERATE(false, true);
	for (auto mode : {FaultMode::BEFORE_APPEND, FaultMode::AFTER_DURABLE_SYNC}) {
		DuckDB host(nullptr);
		auto &manager = BufferManager::GetBufferManager(*host.instance);
		auto &fs = FileSystem::GetFileSystem(*host.instance);
		auto fault = std::make_shared<WalFault>();
		const auto backend = Environment(fault);
		const auto root =
		    TestCreatePath("analyzed-wal-" + std::to_string(external) + "-" + std::to_string(uint8_t(mode)));
		TableId table;
		uint64_t original_sequence;
		std::optional<AnalyzedStatistics> retained;
		{
			StorageDomain domain(fs, manager, root, 1, {}, backend);
			table = Seed(domain);
			{
				auto insert = domain.Begin();
				insert->BeginStatement();
				DataChunk rows;
				Rows(rows, manager.GetBufferAllocator(), {{1, 10}, {2, 20}, {3, std::nullopt}});
				insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
				insert->FinishStatement();
				REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
			}
			if (external) {
				FlushBase(domain, table);
			}
			domain.Analyze(table, 1);
			auto old = domain.CaptureSnapshot();
			retained = old->GetColumnStatistics(table, 1);
			REQUIRE(retained);
			original_sequence = retained->source_sequence;
			REQUIRE(retained->snapshot_sequence == original_sequence + 1);
			const auto attempts = domain.Metrics().write_attempts;
			fault->mode = mode;
			REQUIRE_THROWS_MATCHES(domain.Analyze(table, 1), std::exception,
			                       ExceptionMatches(ExceptionType::IO, Catch::Contains("")));
			REQUIRE(domain.NeedsRecovery());
			REQUIRE(domain.Metrics().write_attempts == attempts + 1);
			REQUIRE_THROWS(domain.Analyze(table, 1));
			REQUIRE(domain.Metrics().write_attempts == attempts + 1);
			REQUIRE(old->GetColumnStatistics(table, 1)->source_sequence == original_sequence);
			REQUIRE(old->Read(table, 1, 1, 0, 3, BOTH).data.size() == 3);
		}
		fault->mode = FaultMode::NONE;
		StorageDomain reopened(fs, manager, root, 1, {}, backend);
		auto current = reopened.CaptureSnapshot();
		const auto recovered = current->GetColumnStatistics(table, 1);
		REQUIRE(recovered);
		const auto durable = mode == FaultMode::AFTER_DURABLE_SYNC;
		REQUIRE(recovered->source_sequence == original_sequence + uint64_t(durable));
		REQUIRE(recovered->snapshot_sequence == recovered->source_sequence + 1);
		REQUIRE(recovered->row_count == 3);
		REQUIRE(recovered->columns[1].null_count == 1);
		REQUIRE(recovered->columns[1].distinct_count == 2);
		REQUIRE(recovered->columns[1].maximum->GetValue<int64_t>() == 20);
		REQUIRE(retained->source_sequence == original_sequence);
		REQUIRE(retained->columns[1].maximum->GetValue<int64_t>() == 20);
		for (int64_t key = 1; key <= 3; ++key) {
			const auto target = current->Lookup(table, 1, EncodePrimaryKey(key));
			REQUIRE(target);
			const auto data = current->Read(table, 1, target->location.row_group_id, target->location.ordinal, 1, BOTH);
			REQUIRE(data.data.GetValue(0, 0).GetValue<int64_t>() == key);
			if (key == 3) {
				REQUIRE(data.data.GetValue(1, 0).IsNull());
			} else {
				REQUIRE(data.data.GetValue(1, 0).GetValue<int64_t>() == key * 10);
			}
		}
		REQUIRE((durable ? fault->durable_sync_errors.load() : fault->blocked_appends.load()) > 0);
	}
}

TEST_CASE("Original explicit analysis rejects intervening writes and cancels without partial publication",
          "[rocks_analyzed_interleaving]") {
	const auto mode = GENERATE(0, 1, 2);
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto fault = std::make_shared<WalFault>();
	const auto root = TestCreatePath("analyzed-interleaving-" + std::to_string(mode));
	CheckpointLocalFileSystem local(root, fault);
	BoundFileSystem fs(local, host.instance->GetContext());
	StorageDomain domain(fs, manager, root, 1);
	const auto table = Seed(domain), other = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	FlushBase(domain, table);
	domain.Analyze(table, 1);
	auto old = domain.CaptureSnapshot();
	const auto retained = old->GetColumnStatistics(table, 1);
	REQUIRE(retained);
	const auto attempts = domain.Metrics().write_attempts;
	std::exception_ptr error;
	std::atomic<bool> done {false};
	std::jthread analyzer;
	struct Cleanup {
		std::jthread &thread;
		std::shared_ptr<WalFault> fault;
		~Cleanup() {
			thread.request_stop();
			fault->mode = FaultMode::NONE;
			fault->Release();
			if (thread.joinable()) {
				thread.join();
			}
		}
	} cleanup {analyzer, fault};
	fault->mode = FaultMode::PAUSE_BEFORE_BASE_READ;
	local.armed = true;
	analyzer = std::jthread([&](std::stop_token stop) {
		try {
			AnalyzeOptions options;
			options.stop_token = stop;
			domain.Analyze(table, 1, options);
		} catch (...) {
			error = std::current_exception();
		}
		done = true;
		fault->pause_changed.notify_all();
	});
	{
		std::unique_lock<std::mutex> guard(fault->pause_mutex);
		REQUIRE(fault->pause_changed.wait_for(guard, std::chrono::seconds(5),
		                                      [&] { return fault->paused || done.load(); }));
		REQUIRE(fault->paused);
	}
	if (mode == 0) {
		analyzer.request_stop();
	} else {
		auto write = domain.Begin();
		if (mode == 1) {
			const auto target = write->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).value();
			write->BeginStatement();
			DataChunk value;
			value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
			FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(99);
			write->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
		} else {
			write->BeginStatement();
			DataChunk rows;
			Rows(rows, manager.GetBufferAllocator(), {{100, 1000}});
			write->Stage(other, 1, MutationKind::INSERT, rows, BOTH);
		}
		write->FinishStatement();
		REQUIRE(Commit(*write).state == CommitState::COMMITTED);
	}
	fault->mode = FaultMode::NONE;
	fault->Release();
	{
		std::unique_lock<std::mutex> guard(fault->pause_mutex);
		REQUIRE(fault->pause_changed.wait_for(guard, std::chrono::seconds(5), [&] { return done.load(); }));
	}
	analyzer.join();
	REQUIRE(error);
	const auto rethrow = [&] {
		std::rethrow_exception(error);
	};
	if (mode == 0) {
		REQUIRE_THROWS_MATCHES(rethrow(), std::exception,
		                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("")));
	} else {
		REQUIRE_THROWS_MATCHES(rethrow(), std::exception,
		                       ExceptionMatches(ExceptionType::TRANSACTION, Catch::Contains("Data changed")));
	}
	REQUIRE_FALSE(domain.NeedsRecovery());
	REQUIRE(domain.Metrics().write_attempts == attempts + idx_t(mode != 0));
	REQUIRE(old->GetColumnStatistics(table, 1)->source_sequence == retained->source_sequence);
	REQUIRE(retained->columns[1].maximum->GetValue<int64_t>() == 20);
	REQUIRE(bool(domain.CaptureSnapshot()->GetColumnStatistics(table, 1)) == (mode == 0));
	domain.Analyze(table, 1);
	const auto fresh = domain.CaptureSnapshot()->GetColumnStatistics(table, 1);
	REQUIRE(fresh);
	REQUIRE(fresh->row_count == 2);
	REQUIRE(fresh->columns[1].maximum->GetValue<int64_t>() == (mode == 1 ? 99 : 20));
}

TEST_CASE("Explicit analysis preserves fresh statistics on original Native admission refusal and private overlays",
          "[rocks_analyzed_admission]") {
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageDomain domain(FileSystem::GetFileSystem(*host.instance), manager, TestCreatePath("analyzed-admission"), 1,
	                     {}, backend);
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	domain.Analyze(table, 1);
	const auto original = domain.CaptureSnapshot()->GetColumnStatistics(table, 1);
	REQUIRE(original);
	const auto attempts = domain.Metrics().write_attempts;
	{
		auto held = native->TryAdmitWrite(0, 0);
		auto second = native->TryAdmitWrite(0, 0);
		auto third = native->TryAdmitWrite(0, 0);
		REQUIRE(held.ok());
		REQUIRE(second.ok());
		REQUIRE(third.ok());
		REQUIRE(native->stats().write_headroom_in_use_bytes == 120ULL << 20);
		REQUIRE_THROWS_MATCHES(
		    domain.Analyze(table, 1), std::exception,
		    ExceptionMatches(ExceptionType::TRANSACTION, Catch::Contains("Rocks native resource backpressure")));
		REQUIRE_FALSE(domain.NeedsRecovery());
		REQUIRE(domain.Metrics().write_attempts == attempts);
		REQUIRE(domain.CaptureSnapshot()->GetColumnStatistics(table, 1)->source_sequence == original->source_sequence);
	}
	domain.Analyze(table, 1);
	const auto fresh = domain.CaptureSnapshot()->GetColumnStatistics(table, 1);
	REQUIRE(fresh);
	REQUIRE(fresh->source_sequence == original->source_sequence + 1);
	{
		auto write = domain.Begin();
		const auto target = write->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).value();
		write->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(99);
		write->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
		write->FinishStatement();
		StorageSnapshot overlay(*write);
		REQUIRE_FALSE(overlay.GetColumnStatistics(table, 1));
		REQUIRE(domain.CaptureSnapshot()->GetColumnStatistics(table, 1)->source_sequence == fresh->source_sequence);
		write->Rollback();
		REQUIRE_FALSE(overlay.GetColumnStatistics(table, 1));
	}
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	REQUIRE(original->columns[1].maximum->GetValue<int64_t>() == 20);
}

TEST_CASE("Runtime bitmap policy and deletes recover from actual WAL uncertainty atomically",
          "[rocks_bitmap_runtime_wal]") {
	for (const auto mode : {FaultMode::BEFORE_APPEND, FaultMode::AFTER_DURABLE_SYNC}) {
		DuckDB db(nullptr);
		auto &fs = FileSystem::GetFileSystem(*db.instance);
		auto &manager = BufferManager::GetBufferManager(*db.instance);
		auto fault = std::make_shared<WalFault>();
		const auto native = Environment(fault);
		const auto root =
		    TestCreatePath(mode == FaultMode::BEFORE_APPEND ? "bitmap-policy-wal-before" : "bitmap-policy-wal-after");
		TableId table;
		CommitOutcome uncertain;
		{
			StorageDomain domain(fs, manager, root, 1, {}, native);
			table = Seed(domain, true);
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
			auto old = domain.CaptureSnapshot();
			auto change = domain.Begin();
			const auto target = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
			change->BeginStatement();
			change->SetBitmapMergeLimits(table, 1, 0, 0);
			DataChunk empty;
			change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1});
			change->FinishStatement();
			auto prepared = change->PrepareCommit();
			auto blocked = domain.Begin();
			blocked->BeginStatement();
			fault->mode = mode;
			uncertain = change->Commit(*prepared);
			REQUIRE(uncertain.state == CommitState::UNKNOWN);
			REQUIRE(domain.NeedsRecovery());
			REQUIRE_THROWS(blocked->SetBitmapMergeLimits(table, 1, 9, 9000));
			blocked->Rollback();
			REQUIRE_THROWS(domain.Begin());
			REQUIRE(old->TabletHead(table, 1).bitmap_merge_max_operands == 32);
			REQUIRE(old->Read(table, 1, 1, 0, 2, BOTH).data.size() == 2);
		}
		fault->mode = FaultMode::NONE;
		StorageDomain reopened(fs, manager, root, 1, {}, native);
		const auto outcome = reopened.ResolveCommit(uncertain.transaction_id);
		const bool committed = mode == FaultMode::AFTER_DURABLE_SYNC;
		REQUIRE(outcome.state == (committed ? CommitState::COMMITTED : CommitState::REJECTED));
		REQUIRE((committed ? fault->durable_sync_errors.load() : fault->blocked_appends.load()) > 0);
		auto current = reopened.CaptureSnapshot();
		REQUIRE(current->TabletHead(table, 1).bitmap_merge_max_operands == (committed ? 0 : 32));
		REQUIRE(current->TabletHead(table, 1).bitmap_merge_max_bytes == (committed ? 0 : 65536));
		REQUIRE(current->TabletHead(table, 2).bitmap_merge_max_operands == 32);
		REQUIRE(current->Read(table, 1, 1, 0, 2, BOTH).data.size() == (committed ? 1 : 2));
		auto next = reopened.Begin();
		next->BeginStatement();
		next->SetBitmapMergeLimits(table, 1, 17, 4096);
		next->FinishStatement();
		REQUIRE(Commit(*next).state == CommitState::COMMITTED);
		REQUIRE(reopened.CaptureSnapshot()->TabletHead(table, 1).bitmap_merge_max_operands == 17);
	}
}

TEST_CASE("Caller operation data and synchronous receipt confirmation recover without replay",
          "[rocks_operation_wal]") {
	const auto mode = GENERATE(FaultMode::BEFORE_APPEND, FaultMode::AFTER_DURABLE_SYNC);
	const bool confirmation = GENERATE(false, true);
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto fault = std::make_shared<WalFault>();
	const auto native = Environment(fault);
	const auto root =
	    TestCreatePath("operation-wal-" + std::to_string(uint8_t(mode)) + "-" + std::to_string(confirmation));
	OperationRequest request {"recover-whole-transaction", {}};
	request.request_digest[0] = 73;
	TableId first = 0, second = 0;
	uint32_t calls = 0;
	bool inject = true;
	CommitOutcome original, uncertain;
	auto prepare = [&](StorageTransaction &transaction) {
		++calls;
		transaction.BeginStatement();
		first = transaction.CreateTable(Definition());
		second = transaction.CreateTable(Definition());
		transaction.FinishStatement();
		for (auto table : {first, second}) {
			transaction.BeginStatement();
			DataChunk input;
			Rows(input, manager.GetBufferAllocator(), {{1, 10}});
			transaction.Stage(table, 1, MutationKind::INSERT, input, BOTH);
			transaction.FinishStatement();
		}
		transaction.TransactionId();
		if (!confirmation && inject) {
			fault->mode = mode;
		}
	};
	{
		StorageDomain domain(fs, manager, root, 1, {}, native);
		original = domain.ExecuteOperation(request, prepare);
		if (confirmation) {
			REQUIRE(original.state == CommitState::COMMITTED);
			fault->mode = mode;
			uncertain = domain.ExecuteOperation(request, [&](StorageTransaction &) { ++calls; });
		} else {
			uncertain = original;
		}
		REQUIRE(uncertain.state == CommitState::UNKNOWN);
		REQUIRE(domain.NeedsRecovery());
		REQUIRE(calls == 1);
		REQUIRE_THROWS(domain.FindReceipt(request.operation_id));
		REQUIRE_THROWS(domain.ExecuteOperation(request, [&](StorageTransaction &) { ++calls; }));
		REQUIRE(calls == 1);
	}
	fault->mode = FaultMode::NONE;
	inject = false;
	StorageDomain reopened(fs, manager, root, 1, {}, native);
	const bool installed = confirmation || mode == FaultMode::AFTER_DURABLE_SYNC;
	REQUIRE(bool(reopened.FindReceipt(request.operation_id)) == installed);
	REQUIRE(reopened.CaptureSnapshot()->Tables().size() == (installed ? 2 : 0));
	if (installed) {
		const auto receipt = reopened.FindReceipt(request.operation_id);
		REQUIRE(receipt->outcome.transaction_id == uncertain.transaction_id);
		REQUIRE(reopened.ResolveCommit(uncertain.transaction_id).state == CommitState::COMMITTED);
		const auto replay = reopened.ExecuteOperation(request, [&](StorageTransaction &) { ++calls; });
		REQUIRE(replay.state == CommitState::COMMITTED);
		REQUIRE(replay.transaction_id == uncertain.transaction_id);
		REQUIRE(replay.commit_version == receipt->outcome.commit_version);
		REQUIRE(calls == 1);
	} else {
		REQUIRE(reopened.ResolveCommit(uncertain.transaction_id).state == CommitState::REJECTED);
		const auto retried = reopened.ExecuteOperation(request, prepare);
		REQUIRE(retried.state == CommitState::COMMITTED);
		REQUIRE(retried.transaction_id != uncertain.transaction_id);
		REQUIRE(calls == 2);
	}
	for (auto table : {first, second}) {
		auto view = reopened.CaptureSnapshot();
		REQUIRE(view->RowGroup(table, 1).row_count == 1);
		REQUIRE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
	}
	REQUIRE_FALSE(reopened.NeedsRecovery());
}

TEST_CASE("Explicit maintenance coalesces fixed options and joins only its active debt task",
          "[rocks_explicit_maintenance_race]") {
	const bool stopping = GENERATE(false, true);
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB host(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto fault = std::make_shared<WalFault>();
	const auto root = TestCreatePath(stopping ? "explicit-stop-running" : "explicit-coalesced-options");
	CheckpointLocalFileSystem local(root, fault);
	BoundFileSystem fs(local, host.instance->GetContext());
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, StorageOptions {}, backend);
	const auto table = Seed(*domain);
	{
		auto transaction = domain->Begin();
		transaction->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		transaction->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	}
	FlushBase(*domain, table);
	auto runtime = std::make_shared<BaseMaintenance>(*host.instance, native);
	auto registration = runtime->Register(domain);
	registration->StopMaintenance(table, 1);
	{
		auto transaction = domain->Begin();
		const auto target = transaction->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).value();
		transaction->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(777);
		transaction->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	}
	std::future<void> first_stop, second_stop;
	struct Finish {
		std::shared_ptr<WalFault> fault;
		std::future<void> &first, &second;
		~Finish() {
			fault->mode = FaultMode::NONE;
			fault->Release();
			if (first.valid()) {
				first.wait();
			}
			if (second.valid()) {
				second.wait();
			}
		}
	} finish {fault, first_stop, second_stop};
	local.armed = true;
	fault->mode = FaultMode::PAUSE_BEFORE_BASE_PAYLOAD_WRITE;
	registration->ScheduleMaintenance(table, 1);
	{
		std::unique_lock<std::mutex> guard(fault->pause_mutex);
		REQUIRE(fault->pause_changed.wait_for(guard, std::chrono::seconds(8), [&] { return fault->paused; }));
	}
	if (stopping) {
		first_stop = std::async(std::launch::async, [&] { registration->StopMaintenance(table, 1); });
		second_stop = std::async(std::launch::async, [&] { registration->StopMaintenance(table, 1); });
		REQUIRE(first_stop.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout);
		REQUIRE(second_stop.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout);
		REQUIRE_THROWS(registration->ScheduleMaintenance(table, 1));
	} else {
		CompactionOptions tiny;
		tiny.max_input_bytes = 1;
		registration->ScheduleMaintenance(table, 1, tiny);
		registration->ScheduleMaintenance(table, 1, tiny);
	}
	fault->mode = FaultMode::NONE;
	fault->Release();
	if (stopping) {
		REQUIRE(first_stop.wait_for(std::chrono::seconds(8)) == std::future_status::ready);
		first_stop.get();
		REQUIRE(second_stop.wait_for(std::chrono::seconds(8)) == std::future_status::ready);
		second_stop.get();
		REQUIRE_THROWS_MATCHES(registration->WaitForMaintenance(table, 1), std::exception,
		                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Matchers::Contains("cancel")));
		REQUIRE_FALSE(domain->NeedsRecovery());
		registration->ScheduleMaintenance(table, 1);
	}
	const auto stats = registration->WaitForMaintenance(table, 1);
	REQUIRE(stats.column_folds == 1);
	if (!stopping) {
		REQUIRE(stats.groups_examined >= 2);
	}
	registration->StopMaintenance(table, 1);
	auto row = domain->CaptureSnapshot()->Read(table, 1, 1, 0, 1, BOTH);
	REQUIRE(row.metrics.delta_records == 0);
	REQUIRE(row.data.GetValue(1, 0).GetValue<int64_t>() == 777);
}

TEST_CASE("Explicit maintenance reports UNKNOWN and remains stoppable until catalog recovery",
          "[rocks_explicit_maintenance_wal]") {
	const auto mode = GENERATE(FaultMode::BEFORE_APPEND, FaultMode::AFTER_DURABLE_SYNC);
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	auto fault = std::make_shared<WalFault>();
	auto native = domain_detail::CreateHostNativeResources(manager);
	REQUIRE(native->SetEnvironmentBeforeOpen(Environment(fault).env).ok());
	NativeDeltaOptions backend;
	backend.native_resources = native;
	const auto root = TestCreatePath("explicit-unknown-" + std::to_string(uint8_t(mode)));
	TableId table;
	{
		auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, StorageOptions {}, backend);
		table = Seed(*domain);
		{
			auto transaction = domain->Begin();
			transaction->BeginStatement();
			DataChunk rows;
			Rows(rows, manager.GetBufferAllocator(), {{1, 10}});
			transaction->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
			transaction->FinishStatement();
			REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
		}
		FlushBase(*domain, table);
		auto runtime = std::make_shared<BaseMaintenance>(*host.instance, native);
		auto registration = runtime->Register(domain);
		registration->StopMaintenance(table, 1);
		{
			auto transaction = domain->Begin();
			const auto target = transaction->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).value();
			transaction->BeginStatement();
			DataChunk value;
			value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
			FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(777);
			transaction->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
			transaction->FinishStatement();
			REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
		}
		fault->successful_syncs_to_pass = 1;
		fault->mode = mode;
		registration->ScheduleMaintenance(table, 1);
		REQUIRE_THROWS_MATCHES(
		    registration->WaitForMaintenance(table, 1), std::exception,
		    ExceptionMatches(ExceptionType::TRANSACTION,
		                     Catch::Matchers::Contains("UNKNOWN") && Catch::Matchers::Contains("transaction_id=")));
		REQUIRE(domain->NeedsRecovery());
		registration->StopMaintenance(table, 1);
		REQUIRE_THROWS(registration->ScheduleMaintenance(table, 1));
	}
	fault->mode = FaultMode::NONE;
	StorageDomain reopened(fs, manager, root, 1, {}, backend);
	auto row = reopened.CaptureSnapshot()->Read(table, 1, 1, 0, 1, BOTH);
	REQUIRE(row.data.GetValue(1, 0).GetValue<int64_t>() == 777);
	REQUIRE((row.metrics.delta_records == 0) == (mode == FaultMode::AFTER_DURABLE_SYNC));
}
