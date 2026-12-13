#include "storage_test_helpers.hpp"
#include "../../extension/rocksdb/storage/storage_domain_internal.hpp"

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

TEST_CASE("Base storage policy inherits node defaults and publishes table overrides transactionally",
          "[rocks_base_policy]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-policy-inheritance");
	StorageOptions options;
	REQUIRE(options.base_storage.l0_target_bytes == 256ULL << 20);
	REQUIRE(options.base_storage.l0_max_bytes == 512ULL << 20);
	REQUIRE(options.base_storage.l1_target_bytes == 1ULL << 30);
	REQUIRE(options.base_storage.l1_max_bytes == 2ULL << 30);
	REQUIRE(options.base_storage.flush_wait_ms == 30000);
	REQUIRE(options.base_storage.l0_merge_wait_ms == 600000);
	REQUIRE(options.base_storage.l0_merge_min_bytes == 256ULL << 20);
	REQUIRE(options.base_storage.fragmentation_percent == 50);
	REQUIRE(options.base_storage.fragmentation_min_bytes == 64ULL << 20);
	REQUIRE(options.base_storage.max_files == 0);
	options.base_storage.l0_target_bytes = 1ULL << 20;
	options.base_storage.l0_max_bytes = 2ULL << 20;
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		StorageTableDefinition definition {
		    {{1, LogicalType::BIGINT, false}, {2, LogicalType::BIGINT, true}}, 1, {1, 2}};
		definition.base_storage.l0_max_bytes = 3ULL << 20;
		table = transaction->CreateTable(definition);
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
		auto old = domain.CaptureSnapshot();
		const auto original = old->Table(table).definition.base_storage;
		REQUIRE_FALSE(original.l0_target_bytes.has_value());
		REQUIRE(ResolveBaseStoragePolicy(options.base_storage, original).l0_target_bytes == 1ULL << 20);
		REQUIRE(ResolveBaseStoragePolicy(options.base_storage, original).l0_max_bytes == 3ULL << 20);
		const auto head = old->TabletHead(table, 1);
		auto overrides = original;
		overrides.l0_target_bytes = 2ULL << 20;
		{
			auto rollback = domain.Begin();
			rollback->BeginStatement();
			rollback->SetBaseStoragePolicy(table, overrides);
			rollback->FinishStatement();
			REQUIRE(rollback->Table(table).definition.base_storage.l0_target_bytes == 2ULL << 20);
			rollback->Rollback();
		}
		REQUIRE_FALSE(domain.CaptureSnapshot()->Table(table).definition.base_storage.l0_target_bytes.has_value());
		auto first = domain.Begin();
		auto stale = domain.Begin();
		for (auto transaction : {first.get(), stale.get()}) {
			transaction->BeginStatement();
			transaction->SetBaseStoragePolicy(table, overrides);
			transaction->FinishStatement();
		}
		auto prepared = stale->PrepareCommit();
		REQUIRE(Commit(*first).state == CommitState::COMMITTED);
		REQUIRE(stale->Commit(*prepared).state == CommitState::REJECTED);
		REQUIRE_FALSE(old->Table(table).definition.base_storage.l0_target_bytes.has_value());
		const auto current = domain.CaptureSnapshot();
		REQUIRE(current->Table(table).definition.base_storage.l0_target_bytes == 2ULL << 20);
		REQUIRE(current->TabletHead(table, 1).group_max_rows == head.group_max_rows);
		REQUIRE(current->TabletHead(table, 2).group_max_bytes == head.group_max_bytes);
	}
	options.base_storage.l0_target_bytes = 4ULL << 20;
	options.base_storage.l0_max_bytes = 8ULL << 20;
	StorageDomain reopened(fs, manager, root, 1, options);
	const auto overrides = reopened.CaptureSnapshot()->Table(table).definition.base_storage;
	const auto effective = ResolveBaseStoragePolicy(options.base_storage, overrides);
	REQUIRE(effective.l0_target_bytes == 2ULL << 20);
	REQUIRE(effective.l0_max_bytes == 3ULL << 20);
	REQUIRE_FALSE(overrides.l1_max_bytes.has_value());
	auto clear = reopened.Begin();
	clear->BeginStatement();
	clear->SetBaseStoragePolicy(table, {});
	clear->FinishStatement();
	REQUIRE(Commit(*clear).state == CommitState::COMMITTED);
	REQUIRE(
	    ResolveBaseStoragePolicy(options.base_storage, reopened.CaptureSnapshot()->Table(table).definition.base_storage)
	        .l0_target_bytes == 4ULL << 20);
}

TEST_CASE("Base policy changes constrain new outputs while published data remains readable", "[rocks_base_policy]") {
	uint32_t mode = 0;
	SECTION("small INSERT remains durable when the L0 flush hard limit rejects its file") {
	}
	SECTION("new rewrite output uses the L1 hard limit") {
		mode = 1;
	}
	SECTION("new column fold output uses the L1 hard limit") {
		mode = 2;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	const auto root = TestCreatePath("base-policy-generation-" + std::to_string(mode));
	StorageDomain domain(fs, manager, root, 1, options);
	const auto table = Seed(domain);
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
	const auto original = domain.CaptureSnapshot()->BaseFiles(table, 1, 1)[0];
	REQUIRE(original.file_size > 256);
	if (mode == 2) {
		auto update = domain.Begin();
		const auto target = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
		update->BeginStatement();
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(input.data[0], 1).WriteValue(99);
		update->Stage(table, 1, MutationKind::UPDATE, input, VALUE_ONLY, {&target, 1});
		update->FinishStatement();
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	}
	{
		auto configure = domain.Begin();
		configure->BeginStatement();
		BaseStorageOverrides overrides;
		overrides.l0_target_bytes = 128;
		overrides.l0_max_bytes = 256;
		if (mode) {
			overrides.l1_target_bytes = 128;
			overrides.l1_max_bytes = 256;
		}
		configure->SetBaseStoragePolicy(table, overrides);
		configure->FinishStatement();
		REQUIRE(Commit(*configure).state == CommitState::COMMITTED);
	}
	const auto before = domain.CaptureSnapshot();
	REQUIRE(before->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == (mode == 2 ? 99 : 10));
	{
		auto rejected = domain.Begin();
		rejected->BeginStatement();
		if (mode) {
			CompactionOptions compact;
			compact.mode = mode == 1 ? CompactionMode::kRewriteRows : CompactionMode::kAutomatic;
			REQUIRE_THROWS(rejected->StageCompaction(table, 1, 1, compact));
		} else {
			DataChunk input;
			Rows(input, manager.GetBufferAllocator(), {{3, 30}});
			rejected->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			rejected->FinishStatement();
			REQUIRE(Commit(*rejected).state == CommitState::COMMITTED);
			rejected = domain.Begin();
			rejected->BeginStatement();
			REQUIRE_THROWS(rejected->StageBaseFlush(table, 1, 2));
		}
		REQUIRE_THROWS(rejected->FinishStatement());
		rejected->Rollback();
	}
	const auto after = domain.CaptureSnapshot();
	REQUIRE(after->BaseFiles(table, 1, 1)[0] == original);
	REQUIRE(after->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 1).GetValue<int64_t>() == 20);
	REQUIRE(bool(after->Lookup(table, 1, EncodePrimaryKey(int64_t(3)))) == (mode == 0));
	if (mode == 0) {
		REQUIRE(after->BaseFiles(table, 1, 2).empty());
		REQUIRE(after->Read(table, 1, 2, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 30);
	}
	REQUIRE(fs.FileExists(fs.JoinPath(root, original.relative_locator)));
}

TEST_CASE("Base policy records preserve inheritance and reject invalid values and encodings", "[rocks_base_policy]") {
	using namespace domain_detail;
	StorageTableInfo table {1, 1, 1, {{{1, LogicalType::BIGINT, false}}, 1, {1}}};
	table.definition.base_storage.max_files = 0;
	table.definition.base_storage.flush_wait_ms = 1000;
	const auto bytes = EncodeTable(table);
	REQUIRE(bytes.substr(0, 6) == string("YHT1\0\2", 6));
	const auto decoded = DecodeTable(bytes);
	REQUIRE(decoded.definition.base_storage.max_files.has_value());
	REQUIRE(*decoded.definition.base_storage.max_files == 0);
	REQUIRE(decoded.definition.base_storage.flush_wait_ms == 1000);
	REQUIRE_FALSE(decoded.definition.base_storage.l0_max_bytes.has_value());
	for (idx_t size = 0; size < bytes.size(); ++size) {
		REQUIRE_THROWS(DecodeTable(std::string_view(bytes).substr(0, size)));
	}
	REQUIRE_THROWS(DecodeTable(bytes + 'x'));
	auto unknown = bytes;
	unknown[56] = char(0x80);
	REQUIRE_THROWS(DecodeTable(unknown));
	unknown = bytes;
	unknown[5] = 1;
	REQUIRE_THROWS(DecodeTable(unknown));
	for (idx_t variant = 0; variant < 6; ++variant) {
		BaseStorageOverrides invalid;
		if (variant == 0) {
			invalid.l0_max_bytes = 0;
		} else if (variant == 1) {
			invalid.flush_wait_ms = UINT64_MAX;
		} else if (variant == 2) {
			invalid.fragmentation_percent = 101;
		} else if (variant == 3) {
			invalid.l0_target_bytes = 1024;
			invalid.l0_max_bytes = 512;
		} else if (variant == 4) {
			invalid.l1_max_bytes = 1;
		} else {
			invalid.l0_target_bytes = 1ULL << 40;
		}
		REQUIRE_THROWS(ResolveBaseStoragePolicy({}, invalid));
	}
}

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
	SECTION("previous catalog without table Base policy overrides") {
		previous = string("YHC1\0\21\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without pending Base source kinds") {
		previous = string("YHC1\0\22\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without durable pending commit times") {
		previous = string("YHC1\0\23\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without atomic pending byte counters") {
		previous = string("YHC1\0\24\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without Base file level and publication time") {
		previous = string("YHC1\0\25\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without scoped L0 discovery facts") {
		previous = string("YHC1\0\26\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without durable Base creation ownership") {
		previous = string("YHC1\0\27\0\0\0\0\0\0\0\1", 14);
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

TEST_CASE("Shared snapshots do not accumulate every visited rowgroup in the metadata budget",
          "[rocks_metadata_cache]") {
	for (const bool published : {false, true}) {
		DuckDB db(nullptr);
		auto &fs = FileSystem::GetFileSystem(*db.instance);
		auto &manager = BufferManager::GetBufferManager(*db.instance);
		const auto root = TestCreatePath(published ? "snapshot-rg-cache-base" : "snapshot-rg-cache-pending");
		TableId table;
		{
			StorageOptions options;
			options.rowgroup_max_rows = 1;
			StorageDomain domain(fs, manager, root, 1, options);
			table = Seed(domain);
			for (int64_t id = 1; id <= 32; ++id) {
				auto insert = domain.Begin();
				insert->BeginStatement();
				DataChunk row;
				Rows(row, manager.GetBufferAllocator(), {{id, id * 10}});
				insert->Stage(table, 1, MutationKind::INSERT, row, BOTH);
				insert->FinishStatement();
				REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
			}
			if (published) {
				FlushBase(domain, table);
			}
		}
		StorageOptions limits;
		limits.max_metadata_bytes = 8192;
		{
			StorageDomain domain(fs, manager, root, 1, limits);
			auto view = domain.CaptureSnapshot();
			auto retained = view->Read(table, 1, 1, 0, 1, BOTH, true);
			for (int64_t id = 1; id <= 32; ++id) {
				INFO("published=" << published << " id=" << id);
				auto batch = view->Read(table, 1, RowGroupId(id), 0, 1, BOTH, true);
				REQUIRE(batch.data.GetValue(0, 0).GetValue<int64_t>() == id);
				REQUIRE(batch.data.GetValue(1, 0).GetValue<int64_t>() == id * 10);
				REQUIRE(batch.targets[0].location.row_group_id == uint64_t(id));
				const auto target = view->Lookup(table, 1, EncodePrimaryKey(id));
				REQUIRE(target);
				REQUIRE(target->location == batch.targets[0].location);
			}
			{
				auto update = domain.Begin();
				const auto target = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
				update->BeginStatement();
				DataChunk value;
				value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
				FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(999);
				update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
				update->FinishStatement();
				REQUIRE(Commit(*update).state == CommitState::COMMITTED);
			}
			REQUIRE(view->Read(table, 1, 1, 0, 1, VALUE_ONLY).data.GetValue(0, 0).GetValue<int64_t>() == 10);
			REQUIRE(
			    domain.CaptureSnapshot()->Read(table, 1, 1, 0, 1, VALUE_ONLY).data.GetValue(0, 0).GetValue<int64_t>() ==
			    999);
			view.reset();
			REQUIRE(retained.data.GetValue(1, 0).GetValue<int64_t>() == 10);
			REQUIRE(retained.targets[0].location.row_group_id == 1);
		}
		using namespace domain_detail;
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, limits, NativeDeltaOptions {});
		const auto key = ManifestKey(1, table, 1, 32);
		auto entries = DecodeManifest(core->GetRequired(rocksdb::ReadOptions {}, key));
		entries[0].commit_version = UINT64_MAX;
		REQUIRE(core->db->Put(rocksdb::WriteOptions {}, key, EncodeManifest(entries)).ok());
		SnapshotCore snapshot(core);
		snapshot.Table(table);
		const auto table_bytes = snapshot.metadata.used;
		for (RowGroupId id = 1; id < 32; ++id) {
			REQUIRE(snapshot.RowGroup(table, 1, id).row_count == 1);
		}
		const auto cached = snapshot.row_group_charges.size();
		REQUIRE(cached > 0);
		const auto occupied = snapshot.metadata.bytes - snapshot.metadata.used;
		snapshot.metadata.Take(occupied);
		REQUIRE_THROWS(snapshot.RowGroup(table, 1, 32));
		REQUIRE(snapshot.row_group_charges.size() < cached);
		idx_t expected = table_bytes + occupied;
		for (const auto &entry : snapshot.row_group_charges) {
			expected += entry.second;
		}
		REQUIRE(snapshot.metadata.used == expected);
		REQUIRE(snapshot.row_groups.count({table, 1, 32}) == 0);
		REQUIRE(snapshot.bases.count({table, 1, 32}) == 0);
		snapshot.metadata.used -= occupied;
		REQUIRE(snapshot.RowGroup(table, 1, 1).row_count == 1);
	}
}
