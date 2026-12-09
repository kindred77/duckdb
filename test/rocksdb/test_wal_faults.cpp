#include "storage_test_helpers.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/rocksdb/native_delta_options.hpp"
#include "duckdb/rocksdb/rocks_transaction_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "rocksdb/file_system.h"

#include <atomic>
#include <memory>

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

namespace {
enum class FaultMode : uint8_t { NONE, BEFORE_APPEND, AFTER_DURABLE_SYNC };
struct WalFault {
	std::atomic<FaultMode> mode {FaultMode::NONE};
	std::atomic<uint64_t> blocked_appends {0};
	std::atomic<uint64_t> durable_sync_errors {0};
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
		BaseFileRef file, private_file;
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
			file = domain.CaptureSnapshot()->BaseFiles(table, 1)[0];
			auto old = domain.CaptureSnapshot();
			auto dropping = domain.Begin();
			dropping->BeginStatement();
			DataChunk extra;
			Rows(extra, manager.GetBufferAllocator(), {{3, 30}});
			dropping->Stage(table, 1, MutationKind::INSERT, extra, BOTH);
			dropping->FinishStatement();
			private_file = dropping->BaseFiles(table, 1).back();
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
			REQUIRE(private_view->Read(table, 1, 1, 0, 3, BOTH).data.size() == 3);
		}
		REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, private_file.relative_locator)));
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

TEST_CASE("Compaction WAL faults recover manifest and absorbed Delta as one batch",
          "[rocks_compaction][rocks_wal_fault]") {
	for (auto mode : {FaultMode::BEFORE_APPEND, FaultMode::AFTER_DURABLE_SYNC}) {
		DuckDB db(nullptr);
		auto &fs = FileSystem::GetFileSystem(*db.instance);
		auto &manager = BufferManager::GetBufferManager(*db.instance);
		auto &allocator = manager.GetBufferAllocator();
		auto fault = std::make_shared<WalFault>();
		const auto native = Environment(fault);
		const auto root = TestCreatePath(mode == FaultMode::BEFORE_APPEND ? "compact-wal-before" : "compact-wal-after");
		TableId table;
		CommitOutcome uncertain;
		BaseFileRef file, old_file;
		{
			StorageDomain domain(fs, manager, root, 1, {}, native);
			table = Seed(domain);
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk input;
			Rows(input, allocator, {{1, 10}, {2, std::nullopt}});
			insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
			old_file = domain.CaptureSnapshot()->BaseFiles(table, 1)[0];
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
			maintenance->StageCompaction(table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows});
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
		StorageDomain reopened(fs, manager, root, 1, {}, native);
		const auto outcome = reopened.ResolveCommit(uncertain.transaction_id);
		auto snapshot = reopened.CaptureSnapshot();
		const auto current_group = snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id;
		auto result = snapshot->Read(table, 1, current_group, 0, 2, BOTH);
		REQUIRE(result.data.size() == 2);
		REQUIRE(result.data.data[1].Values<int64_t>()[0].GetValue() == 100);
		REQUIRE_FALSE(result.data.data[1].Values<int64_t>()[1].IsValid());
		if (mode == FaultMode::BEFORE_APPEND) {
			REQUIRE(fault->blocked_appends.load() > 0);
			REQUIRE(outcome.state == CommitState::REJECTED);
			REQUIRE(snapshot->BaseFiles(table, 1, current_group).size() == 1);
			REQUIRE(snapshot->BaseFiles(table, 1, current_group)[0] == old_file);
			REQUIRE(result.metrics.delta_records > 0);
			REQUIRE(reopened.Reclaim() == 0);
			REQUIRE(fs.FileExists(fs.JoinPath(root, old_file.relative_locator)));
		} else {
			REQUIRE(fault->durable_sync_errors.load() > 0);
			REQUIRE(outcome.state == CommitState::COMMITTED);
			REQUIRE(snapshot->BaseFiles(table, 1, current_group).size() == 1);
			REQUIRE(snapshot->BaseFiles(table, 1, current_group)[0] == file);
			REQUIRE(result.metrics.delta_records == 0);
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

TEST_CASE("Storage actual WAL faults fence uncertain commits and reopen atomic Base Delta catalog receipts",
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
		BaseFileRef file;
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
			file = transaction->BaseFiles(table, 1)[0];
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
			REQUIRE(old->RowGroup(table, 1).row_count == 0);
			REQUIRE_FALSE(old->CatalogRecord(table).has_value());
			REQUIRE_FALSE(old->CatalogName(0, "faulttable").has_value());
			transaction->Rollback();
			REQUIRE(fs.FileExists(fs.JoinPath(root, file.relative_locator)));
		}
		// Keep the fault armed through Close: a failed buffered append must not be retried successfully on shutdown.
		fault->mode = FaultMode::NONE;
		StorageDomain reopened(fs, manager, root, 1, {}, options);
		const auto recovered = reopened.ResolveCommit(uncertain.transaction_id);
		auto snapshot = reopened.CaptureSnapshot();
		if (mode == FaultMode::BEFORE_APPEND) {
			REQUIRE(fault->blocked_appends.load() > 0);
			REQUIRE(recovered.state == CommitState::REJECTED);
			REQUIRE(snapshot->RowGroup(table, 1).row_count == 0);
			REQUIRE(snapshot->RowGroup(table, 2).row_count == 0);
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
			REQUIRE(snapshot->BaseFiles(table, 1)[0] == file);
		}
		REQUIRE(fs.FileExists(fs.JoinPath(root, file.relative_locator)));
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
