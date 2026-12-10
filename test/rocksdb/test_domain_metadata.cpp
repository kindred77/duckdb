#include "storage_test_helpers.hpp"

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

TEST_CASE("Storage rejects the previous catalog format before opening the native database", "[rocks_catalog_format]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto previous = EncodeSnapshot({1, 1, 0, 0});
	SECTION("legacy snapshot marker") {
	}
	SECTION("previous rowset catalog marker") {
		previous = string("YHC1\0\2\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous rowgroup catalog marker") {
		previous = string("YHC1\0\3\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous Delta tombstone catalog marker") {
		previous = string("YHC1\0\4\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous bitmap-only tablet policy marker") {
		previous = string("YHC1\0\5\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous directory-free rowgroup marker") {
		previous = string("YHC1\0\6\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous range-relative Delta position marker") {
		previous = string("YHC1\0\7\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous lifecycle and identity carrier marker") {
		previous = string("YHC1\0\10\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous full primary target value marker") {
		previous = string("YHC1\0\11\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous tagged primary key marker") {
		previous = string("YHC1\0\12\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous versioned Delta key marker") {
		previous = string("YHC1\0\13\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous SQL ordered physical schema marker") {
		previous = string("YHC1\0\14\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous incomplete maintenance marker") {
		previous = string("YHC1\0\15\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without required synopsis") {
		previous = string("YHC1\0\16\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous stripped tablet head catalog") {
		previous = string("YHC1\0\17\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without persistent Base references") {
		previous = string("YHC1\0\20\0\0\0\0\0\0\0\1", 14);
	}
	const auto root = TestCreatePath("catalog-previous-format-" + std::to_string(previous.size()) + "-" +
	                                 std::to_string(uint8_t(previous[5])));
	fs.CreateDirectory(root);
	fs.CreateDirectory(fs.JoinPath(root, "delta"));
	const auto marker = fs.JoinPath(root, "catalog.identity");
	{
		auto file = fs.OpenFile(marker, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE);
		fs.Write(*file, previous.data(), previous.size(), 0);
		file->Sync();
	}
	REQUIRE_THROWS(StorageDomain(fs, manager, root, 1));
	bool empty = true;
	REQUIRE(fs.ListFiles(fs.JoinPath(root, "delta"), [&](const string &, bool) { empty = false; }));
	REQUIRE(empty);
	auto file = fs.OpenFile(marker, FileFlags::FILE_FLAGS_READ);
	REQUIRE(file->GetFileSize() == int64_t(previous.size()));
	string actual(previous.size(), '\0');
	file->Read(actual.data(), actual.size(), 0);
	REQUIRE(actual == previous);
}

TEST_CASE("Storage catalog enumeration remains bounded while point lookup avoids unrelated names",
          "[rocks_catalog_names]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.max_metadata_bytes = 2048;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("catalog-name-scale"), 1,
	                     options);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	const auto schema = transaction->AllocateObjectId();
	transaction->SetCatalogRecord(schema, string("schema"));
	transaction->SetCatalogName(0, "main", schema);
	ObjectId last = 0;
	for (idx_t index = 0; index < 100; ++index) {
		last = transaction->AllocateObjectId();
		transaction->SetCatalogRecord(last, string("entry"));
		transaction->SetCatalogName(schema, Identifier("table_" + std::to_string(index)), last);
	}
	transaction->FinishStatement();
	REQUIRE_THROWS(transaction->CatalogObjects(schema));
	REQUIRE(transaction->CatalogName(schema, "TABLE_99") == last);
	REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	auto snapshot = domain.CaptureSnapshot();
	REQUIRE(snapshot->CatalogName(schema, "TABLE_99") == last);
	REQUIRE(snapshot->CatalogObjects(0) == vector<ObjectId> {schema});
	const auto baseline = manager.GetUsedMemory();
	REQUIRE_THROWS(snapshot->CatalogObjects(schema));
	REQUIRE(manager.GetUsedMemory() == baseline);
	REQUIRE(snapshot->CatalogName(schema, "TABLE_99") == last);
}

TEST_CASE("Storage catalog names share record publication snapshots and native identifier semantics",
          "[rocks_catalog_names]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("catalog-names");
	ObjectId schema, first, second;
	{
		StorageDomain domain(fs, manager, root, 1);
		auto old = domain.CaptureSnapshot();
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		schema = transaction->AllocateObjectId();
		first = transaction->AllocateObjectId();
		second = transaction->CreateTable(Definition());
		REQUIRE(schema != first);
		REQUIRE(first != second);
		transaction->SetCatalogRecord(schema, string("schema original Main"));
		transaction->SetCatalogRecord(first, string("object original Mixed"));
		transaction->SetCatalogRecord(second, string("table record"));
		transaction->SetCatalogName(0, "Main", schema);
		transaction->SetCatalogName(schema, "Mixed", first);
		transaction->SetCatalogName(schema, Identifier(string("\xc3\x84")), second);
		transaction->SetCatalogName(schema, Identifier(string("\xc3\xa4")), first);
		REQUIRE_FALSE(transaction->CatalogName(0, "MAIN").has_value());
		REQUIRE(transaction->CatalogObjects(schema).empty());
		transaction->FinishStatement();
		REQUIRE(transaction->CatalogName(0, "mAiN") == schema);
		REQUIRE(transaction->CatalogName(schema, "mIXED") == first);
		REQUIRE(transaction->CatalogName(schema, Identifier(string("\xc3\x84"))) == second);
		REQUIRE(transaction->CatalogName(schema, Identifier(string("\xc3\xa4"))) == first);
		REQUIRE_FALSE(transaction->CatalogName(second, "Mixed").has_value());
		REQUIRE(transaction->CatalogObjects(schema).size() == 3);
		REQUIRE(old->CatalogObjects(0).empty());
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
		REQUIRE(old->CatalogObjects(0).empty());
		auto before_drop = domain.CaptureSnapshot();
		REQUIRE(before_drop->CatalogName(schema, "MIXED") == first);
		auto dropping = domain.Begin();
		dropping->BeginStatement();
		dropping->SetCatalogName(schema, "Mixed", std::nullopt);
		dropping->SetCatalogName(schema, "Renamed", first);
		dropping->SetCatalogRecord(first, string("renamed payload"));
		dropping->FinishStatement();
		REQUIRE_FALSE(dropping->CatalogName(schema, "Mixed").has_value());
		REQUIRE(dropping->CatalogName(schema, "RENAMED") == first);
		REQUIRE(dropping->CatalogObjects(schema).size() == 3);
		REQUIRE(Commit(*dropping).state == CommitState::COMMITTED);
		REQUIRE(before_drop->CatalogName(schema, "mixed") == first);
		REQUIRE(before_drop->CatalogRecord(first) == string("object original Mixed"));
	}
	StorageDomain reopened(fs, manager, root, 1);
	auto snapshot = reopened.CaptureSnapshot();
	REQUIRE(snapshot->CatalogName(0, "MAIN") == schema);
	REQUIRE_FALSE(snapshot->CatalogName(schema, "Mixed").has_value());
	REQUIRE(snapshot->CatalogName(schema, "renamed") == first);
	REQUIRE(snapshot->CatalogRecord(first) == string("renamed payload"));
	REQUIRE(snapshot->Table(second).table_id == second);
	auto transaction = reopened.Begin();
	transaction->BeginStatement();
	REQUIRE(transaction->AllocateObjectId() > second);
	transaction->Rollback();
}

TEST_CASE("Storage catalog name conflicts and rollback use the existing schema fence", "[rocks_catalog_names]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("catalog-name-conflict"), 1);
	auto a = domain.Begin();
	auto b = domain.Begin();
	for (auto transaction : {a.get(), b.get()}) {
		transaction->BeginStatement();
		const auto object = transaction->AllocateObjectId();
		transaction->SetCatalogRecord(object, string("same batch"));
		transaction->SetCatalogName(0, "Concurrent", object);
		transaction->FinishStatement();
	}
	auto prepared_b = b->PrepareCommit();
	REQUIRE(Commit(*a).state == CommitState::COMMITTED);
	REQUIRE(b->Commit(*prepared_b).state == CommitState::REJECTED);
	const auto committed = domain.CaptureSnapshot()->CatalogName(0, "concurrent");
	REQUIRE(committed.has_value());
	auto duplicate = domain.Begin();
	duplicate->BeginStatement();
	const auto other = duplicate->AllocateObjectId();
	duplicate->SetCatalogRecord(other, string("not committed"));
	REQUIRE_THROWS(duplicate->SetCatalogName(0, "CONCURRENT", other));
	REQUIRE_THROWS(duplicate->FinishStatement());
	duplicate->Rollback();
	REQUIRE(domain.CaptureSnapshot()->CatalogName(0, "concurrent") == committed);
	REQUIRE_FALSE(domain.CaptureSnapshot()->CatalogRecord(other).has_value());
	auto rollback = domain.Begin();
	rollback->BeginStatement();
	rollback->SetCatalogName(0, "Concurrent", std::nullopt);
	rollback->FinishStatement();
	REQUIRE(rollback->CatalogObjects(0).empty());
	rollback->Rollback();
	REQUIRE(domain.CaptureSnapshot()->CatalogName(0, "concurrent") == committed);
}

TEST_CASE("Storage catalog name limits reject invalid identities and unreadable keys", "[rocks_catalog_names]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.max_metadata_bytes = 2048;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("catalog-name-limits"), 1,
	                     options);
	for (const auto &name : {string(), string(2100, 'a'), string("bad\0name", 8)}) {
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		const auto object = transaction->AllocateObjectId();
		transaction->SetCatalogRecord(object, string("unpublished"));
		REQUIRE_THROWS(transaction->SetCatalogName(0, Identifier(name), object));
		REQUIRE_THROWS(transaction->FinishStatement());
		transaction->Rollback();
		REQUIRE_FALSE(domain.CaptureSnapshot()->CatalogRecord(object).has_value());
	}
	auto invalid = domain.Begin();
	invalid->BeginStatement();
	REQUIRE_THROWS(invalid->SetCatalogName(0, "missing", ObjectId(1)));
	invalid->Rollback();
	REQUIRE(domain.CaptureSnapshot()->CatalogObjects(0).empty());
}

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
		transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		transaction->FinishStatement();
	}
	REQUIRE_THROWS(transaction->PrepareCommit());
	transaction->Rollback();
	REQUIRE(domain.CaptureSnapshot()->RowGroups(table, 1).empty());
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
		DataChunk row;
		Rows(row, manager.GetBufferAllocator(), {{1, 10}});
		transaction->Stage(tables.back(), 2, MutationKind::INSERT, row, BOTH);
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	REQUIRE(old->Tables() == tables);
	// Neither enumeration nor snapshot capture must fill an all-table metadata cache.
	REQUIRE(old->RowGroup(tables.back(), 2).row_count == 1);
	{
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		transaction->DropTable(tables.front());
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	}
	// Load this table only after DROP: the same native snapshot must still supply it.
	REQUIRE(old->Table(tables.front()).table_id == tables.front());
	REQUIRE(old->TabletHead(tables.front(), 1).next_group_id == 1);
	REQUIRE(old->RowGroups(tables.front(), 1).empty());
	REQUIRE_THROWS(domain.CaptureSnapshot()->Table(tables.front()));
}

TEST_CASE("Storage domain captures catalog row_groups and receipt from one durable snapshot and reopens",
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
		REQUIRE(snapshot->RowGroups(table, 2).empty());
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

TEST_CASE("Concurrent rowgroup appends fence old preparations", "[rocks_metadata][rocks_transaction]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("metadata-group-append"), 1);
	const auto table = Seed(domain);
	const auto schema = domain.CaptureSnapshot()->Descriptor().schema_version;
	auto old = domain.Begin();
	auto fresh = domain.Begin();
	int64_t key = 1;
	for (auto transaction : {old.get(), fresh.get()}) {
		transaction->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{key++, 10}});
		transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		transaction->FinishStatement();
	}
	auto prepared = old->PrepareCommit();
	REQUIRE(Commit(*fresh).state == CommitState::COMMITTED);
	REQUIRE(domain.CaptureSnapshot()->Descriptor().schema_version == schema);
	REQUIRE(old->Commit(*prepared).state == CommitState::REJECTED);
	REQUIRE(domain.CaptureSnapshot()->RowGroup(table, 1).row_count == 1);
}
