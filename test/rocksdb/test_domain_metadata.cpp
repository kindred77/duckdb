#include "storage_test_helpers.hpp"

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

TEST_CASE("Storage rejects a Base manifest that would exceed the decoded snapshot metadata budget",
          "[rocks_transaction][rocks_metadata_scale]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.max_metadata_bytes = 8192;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("metadata-manifest"), 1,
	                     options);
	const auto table = Seed(domain);
	auto transaction = domain.Begin();
	for (int64_t key = 1; key <= 8; ++key) {
		transaction->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{key, key * 10}});
		transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH, {}, InsertStorage::BASE);
		transaction->FinishStatement();
	}
	REQUIRE_THROWS(transaction->PrepareCommit());
	transaction->Rollback();
	REQUIRE(domain.CaptureSnapshot()->Rowset(table, 1).row_count == 0);
}

TEST_CASE("Storage rejects schemas whose decoded metadata cannot fit before publishing them",
          "[rocks_transaction][rocks_metadata_scale]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.max_metadata_bytes = 8192;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("metadata-wide"), 1, options);
	auto definition = Definition();
	for (uint32_t id = 3; id < 259; ++id) {
		definition.columns.push_back({id, LogicalType::BIGINT, true});
	}
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	REQUIRE_THROWS(transaction->CreateTable(definition));
	REQUIRE_THROWS(transaction->FinishStatement());
	transaction->Rollback();
	REQUIRE(domain.CaptureSnapshot()->Tables().empty());
}

TEST_CASE("Storage snapshot metadata budget applies to accessed objects instead of the entire catalog",
          "[rocks_snapshot][rocks_metadata_scale]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.max_metadata_bytes = 8192;
	StorageDomain domain(fs, manager, TestCreatePath("metadata-scale"), 1, options);
	vector<TableId> tables;
	{
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		for (idx_t index = 0; index < 16; ++index) {
			tables.push_back(transaction->CreateTable(Definition(true)));
		}
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	REQUIRE(old->Tables() == tables);
	// Neither enumeration nor snapshot capture must fill an all-table metadata cache.
	REQUIRE(old->Rowset(tables.back(), 2).row_count == 0);
	{
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		transaction->DropTable(tables.front());
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	}
	// Load this table only after DROP: the same native snapshot must still supply it.
	REQUIRE(old->Table(tables.front()).table_id == tables.front());
	REQUIRE(old->Rowset(tables.front(), 1).row_count == 0);
	REQUIRE_THROWS(domain.CaptureSnapshot()->Table(tables.front()));
}

TEST_CASE("Storage domain captures catalog rowsets and receipt from one durable snapshot and reopens",
          "[rocks_snapshot]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("domain-metadata");
	TableId table;
	CommitOutcome outcome;
	{
		StorageDomain domain(fs, manager, root, 1);
		auto old = domain.CaptureSnapshot();
		REQUIRE(old->Descriptor().commit_version == 0);
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		table = transaction->CreateTable(Definition(true));
		transaction->SetCatalogRecord(table, string("native catalog descriptor"));
		REQUIRE_THROWS(transaction->Table(table));
		transaction->FinishStatement();
		REQUIRE(transaction->Table(table).table_id == table);
		REQUIRE(transaction->CatalogRecord(table) == string("native catalog descriptor"));
		REQUIRE(old->Tables().empty());
		outcome = Commit(*transaction);
		REQUIRE(outcome.state == CommitState::COMMITTED);
		auto snapshot = domain.CaptureSnapshot();
		REQUIRE(snapshot->Tables() == vector<TableId> {table});
		REQUIRE(snapshot->Table(table).definition.tablets.size() == 2);
		REQUIRE(snapshot->Rowset(table, 2).row_count == 0);
		REQUIRE(snapshot->CatalogRecord(table) == string("native catalog descriptor"));
		REQUIRE(snapshot->Descriptor().commit_version == outcome.commit_version);
		REQUIRE(old->Tables().empty());
	}
	StorageDomain reopened(fs, manager, root, 1);
	auto snapshot = reopened.CaptureSnapshot();
	REQUIRE(snapshot->Table(table).table_id == table);
	REQUIRE(snapshot->CatalogRecord(table) == string("native catalog descriptor"));
	REQUIRE(reopened.ResolveCommit(outcome.transaction_id).commit_version == outcome.commit_version);
}

TEST_CASE("Storage ID reservations survive rollback and reopen while read-only completion performs no write",
          "[rocks_transaction]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("domain-ids");
	StorageOptions options;
	options.id_reservation_size = 4;
	uint64_t first;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		const auto sequence = domain.Metrics().native_sequence;
		{
			auto read = domain.Begin();
			read->FinishRead();
		}
		REQUIRE(domain.Metrics().native_sequence == sequence);
		auto write = domain.Begin();
		first = write->TransactionId();
		REQUIRE(first > 0);
		write->Rollback();
	}
	StorageDomain reopened(fs, manager, root, 1, options);
	auto transaction = reopened.Begin();
	REQUIRE(transaction->TransactionId() > first);
	transaction->Rollback();
	REQUIRE(reopened.ResolveCommit(first).state == CommitState::REJECTED);
}

TEST_CASE("Storage metadata rollback catalog isolation and stale prepared commits preserve atomic visibility",
          "[rocks_metadata][rocks_snapshot]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain first(fs, manager, TestCreatePath("metadata-first"), 1);
	StorageDomain second(fs, manager, TestCreatePath("metadata-second"), 2);
	const auto table = Seed(first);
	REQUIRE(second.CaptureSnapshot()->Tables().empty());
	auto abandoned = first.Begin();
	abandoned->BeginStatement();
	abandoned->DropTable(table);
	abandoned->SetCatalogRecord(table, string("abandoned"));
	abandoned->FinishStatement();
	REQUIRE_THROWS(abandoned->Table(table));
	abandoned->Rollback();
	REQUIRE(first.CaptureSnapshot()->Table(table).table_id == table);
	REQUIRE_FALSE(first.CaptureSnapshot()->CatalogRecord(table).has_value());
	auto a = first.Begin();
	auto b = first.Begin();
	for (auto transaction : {a.get(), b.get()}) {
		transaction->BeginStatement();
		transaction->SetCatalogRecord(table, string("committed"));
		transaction->FinishStatement();
	}
	auto prepared = b->PrepareCommit();
	const auto winner = Commit(*a);
	REQUIRE(winner.state == CommitState::COMMITTED);
	REQUIRE(b->Commit(*prepared).state == CommitState::REJECTED);
	REQUIRE(first.CaptureSnapshot()->Descriptor().commit_version == winner.commit_version);
	REQUIRE(second.CaptureSnapshot()->Descriptor().commit_version == 0);
	REQUIRE(second.ResolveCommit(winner.transaction_id).state != CommitState::COMMITTED);
}

TEST_CASE("Storage snapshot lease keeps the native owner alive after the domain handle is destroyed",
          "[rocks_metadata][rocks_snapshot]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto baseline = manager.GetUsedMemory();
	const auto root = TestCreatePath("metadata-lease");
	unique_ptr<StorageSnapshot> snapshot;
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		snapshot = domain.CaptureSnapshot();
	}
	REQUIRE(snapshot->Table(table).table_id == table);
	REQUIRE_THROWS(StorageDomain(fs, manager, root, 1));
	snapshot.reset();
	REQUIRE(manager.GetUsedMemory() == baseline);
	StorageDomain reopened(fs, manager, root, 1);
	REQUIRE(reopened.CaptureSnapshot()->Table(table).table_id == table);
}

TEST_CASE("Storage domain refuses unknown directories and wrong identities without touching their files",
          "[rocks_metadata][rocks_snapshot]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("metadata-unknown");
	fs.CreateDirectory(root);
	const auto foreign = fs.JoinPath(root, "foreign-data");
	string bytes("unrecognized persistent data");
	{
		auto file = fs.OpenFile(foreign, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE |
		                                     FileFlags::FILE_FLAGS_EXCLUSIVE_CREATE);
		fs.Write(*file, bytes.data(), bytes.size(), 0);
		file->Sync();
	}
	REQUIRE_THROWS(StorageDomain(fs, manager, root, 1));
	REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, "catalog.identity")));
	REQUIRE_FALSE(fs.DirectoryExists(fs.JoinPath(root, "delta")));
	{
		auto file = fs.OpenFile(foreign, FileFlags::FILE_FLAGS_READ);
		string actual(bytes.size(), '\0');
		file->Read(actual.data(), actual.size(), 0);
		REQUIRE(actual == bytes);
	}
	const auto known = TestCreatePath("metadata-known");
	{
		StorageDomain domain(fs, manager, known, 1);
		Seed(domain);
	}
	REQUIRE_THROWS(StorageDomain(fs, manager, known, 2));
	StorageDomain reopened(fs, manager, known, 1);
	REQUIRE(reopened.CaptureSnapshot()->Tables().size() == 1);
}

TEST_CASE("Storage metadata budget failures invalidate the entire write set and release reservations",
          "[rocks_metadata][rocks_transaction]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.max_transaction_bytes = 1024;
	StorageDomain domain(fs, manager, TestCreatePath("metadata-budget"), 1, options);
	const auto baseline = manager.GetUsedMemory();
	{
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		transaction->SetCatalogRecord(1, string("first"));
		REQUIRE_THROWS(transaction->SetCatalogRecord(2, string(1024, 'x')));
		REQUIRE_THROWS(transaction->FinishStatement());
		REQUIRE_THROWS(transaction->PrepareCommit());
		transaction->Rollback();
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	auto snapshot = domain.CaptureSnapshot();
	REQUIRE_FALSE(snapshot->CatalogRecord(1).has_value());
	REQUIRE_FALSE(snapshot->CatalogRecord(2).has_value());
	REQUIRE(snapshot->Descriptor().commit_version == 0);
}

TEST_CASE("Storage rowset layout changes fence old preparations without changing logical schema",
          "[rocks_metadata][rocks_transaction]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(fs, manager, TestCreatePath("metadata-layout"), 1);
	const auto table = Seed(domain);
	const auto schema = domain.CaptureSnapshot()->Descriptor().schema_version;
	auto old = domain.Begin();
	auto fresh = domain.Begin();
	for (auto transaction : {old.get(), fresh.get()}) {
		transaction->BeginStatement();
		transaction->ReconfigureEmptyRowset(table, 1, 1, 128);
		transaction->FinishStatement();
	}
	auto prepared = old->PrepareCommit();
	REQUIRE(Commit(*fresh).state == CommitState::COMMITTED);
	REQUIRE(domain.CaptureSnapshot()->Descriptor().schema_version == schema);
	REQUIRE(old->Commit(*prepared).state == CommitState::REJECTED);
	REQUIRE(string(prepared->RejectionReason()).find("layout") != string::npos);
	REQUIRE(domain.CaptureSnapshot()->Rowset(table, 1).delta_rows_per_range == 128);
}
