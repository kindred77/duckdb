#include "storage_test_helpers.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/rocksdb/rocks_catalog.hpp"
#include "duckdb/optimizer/cbo/cost_based_optimizer.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"

#include <map>

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

namespace {
unique_ptr<QueryResult> RunQuery(Connection &connection, const string &sql) {
	auto result = connection.Query(sql);
	result->Complete();
	INFO((result->HasError() ? result->GetError() : string()));
	REQUIRE_FALSE(result->HasError());
	return result;
}
void Execute(Connection &connection, const string &sql) {
	RunQuery(connection, sql);
}

void Insert(StorageTransaction &transaction, TableId table, Allocator &allocator, InsertStorage storage,
            std::initializer_list<std::pair<int64_t, std::optional<int64_t>>> values) {
	transaction.BeginStatement();
	DataChunk chunk;
	Rows(chunk, allocator, values);
	transaction.Stage(table, 1, MutationKind::INSERT, chunk, BOTH, {}, storage);
	transaction.FinishStatement();
}

void CaptureDirectory(FileSystem &fs, const string &path, std::map<string, string> &files) {
	REQUIRE(fs.ListFiles(path, [&](const string &name, bool directory) {
		const auto child = fs.JoinPath(path, name);
		if (directory) {
			CaptureDirectory(fs, child, files);
		} else {
			auto file = fs.OpenFile(child, FileFlags::FILE_FLAGS_READ);
			const auto size = file->GetFileSize();
			REQUIRE(size >= 0);
			REQUIRE(size <= 8 * 1024 * 1024);
			string bytes(idx_t(size), '\0');
			file->Read(bytes.data(), bytes.size(), 0);
			files.emplace(child, std::move(bytes));
		}
	}));
}
} // namespace

TEST_CASE("Rocks SQL rejects catalog definitions inconsistent with physical storage",
          "[rocks_catalog][rocks_schema_match]") {
	string mismatch;
	SECTION("column type") {
		mismatch = "type";
	}
	SECTION("column count") {
		mismatch = "count";
	}
	SECTION("nullability") {
		mismatch = "nullable";
	}
	SECTION("primary key") {
		mismatch = "pk";
	}
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	const auto root = TestCreatePath("native-schema-match-" + mismatch);
	Execute(connection, "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &native = catalog.TransactionFor(*connection.context);
	native.SetReadWrite();
	auto &storage = native.Storage();
	const auto schema = storage.CatalogName(0, "main");
	REQUIRE(schema);
	const auto table = storage.CatalogName(*schema, "t");
	REQUIRE(table);
	auto record = storage.CatalogRecord(*table);
	REQUIRE(record);
	MemoryStream input(reinterpret_cast<data_ptr_t>(record->data()), record->size());
	auto info = BinaryDeserializer::Deserialize<CreateInfo>(input);
	auto &definition = info->Cast<CreateTableInfo>();
	if (mismatch == "type") {
		definition.columns.GetColumnMutable(LogicalIndex(1)).SetType(LogicalType::VARCHAR);
	}
	if (mismatch == "count") {
		definition.columns.AddColumn(ColumnDefinition("extra", LogicalType::BIGINT));
	}
	if (mismatch == "nullable") {
		definition.constraints.push_back(make_uniq<NotNullConstraint>(LogicalIndex(1)));
	}
	if (mismatch == "pk") {
		definition.constraints.clear();
		definition.constraints.push_back(make_uniq<UniqueConstraint>(LogicalIndex(1), true));
		definition.constraints.push_back(make_uniq<NotNullConstraint>(LogicalIndex(0)));
	}
	MemoryStream output;
	BinarySerializer::Serialize(*info, output);
	storage.BeginStatement();
	storage.SetCatalogRecordBytes(
	    *table, std::string_view(reinterpret_cast<const char *>(output.GetData()), output.GetPosition()));
	storage.FinishStatement();
	connection.Commit();
	auto result = connection.Query("SELECT * FROM rocks.main.t");
	result->Complete();
	REQUIRE(result->HasError());
	REQUIRE(result->GetError().find("does not match physical storage") != string::npos);
	result.reset();
	Execute(connection, "DETACH rocks");
	Execute(connection, "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)");
	result = connection.Query("SELECT * FROM rocks.main.t");
	result->Complete();
	REQUIRE(result->HasError());
	REQUIRE(result->GetError().find("does not match physical storage") != string::npos);
}

TEST_CASE("Rocks native SQL scans Base Delta and execution transaction snapshots", "[rocks_catalog][rocks_sql_scan]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection writer(db);
	const auto extension = TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension";
	Execute(writer, "LOAD " + SQLString::ToString(extension));
	const auto root = TestCreatePath("native-catalog-scan");
	Execute(writer, "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)");
	Execute(writer, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	writer.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*writer.context, "rocks").Cast<RocksCatalog>();
	auto &native = catalog.TransactionFor(*writer.context);
	native.SetReadWrite();
	auto &storage = native.Storage();
	const auto schema = storage.CatalogName(0, "main");
	REQUIRE(schema.has_value());
	const auto table = storage.CatalogName(*schema, "t");
	REQUIRE(table.has_value());
	auto &allocator = BufferManager::GetBufferManager(*db.instance).GetBufferAllocator();
	Insert(storage, *table, allocator, InsertStorage::BASE, {{1, 10}, {2, std::nullopt}, {3, 30}});
	Insert(storage, *table, allocator, InsertStorage::DELTA, {{4, 40}, {5, 50}});
	writer.Commit();
	auto result = RunQuery(writer, "SELECT count(*), sum(value) FROM rocks.main.t");
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 5);
	REQUIRE(result->Collection().GetValue(1, 0).GetValue<int64_t>() == 130);
	result = RunQuery(writer, "SELECT id FROM rocks.main.t WHERE value IS NULL OR value >= 40 ORDER BY id");
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->RowCount() == 3);
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 2);
	REQUIRE(result->Collection().GetValue(0, 1).GetValue<int64_t>() == 4);
	REQUIRE(result->Collection().GetValue(0, 2).GetValue<int64_t>() == 5);
	Execute(writer, "SET debug_enable_cbo=true");
	Execute(writer, "CREATE TABLE native_cbo_control AS SELECT i FROM range(4) t(i)");
	writer.BeginTransaction();
	{
		Parser parser(*writer.context);
		parser.ParseQuery("SELECT sum(value) FROM rocks.main.t WHERE id >= 2");
		Planner planner(*writer.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		REQUIRE(planner.plan);
		REQUIRE(CostBasedOptimizer::ShouldOptimize(*writer.context, *planner.plan));
		vector<LogicalOperator *> pending {planner.plan.get()};
		idx_t scans = 0;
		while (!pending.empty()) {
			auto &node = *pending.back();
			pending.pop_back();
			if (node.type == LogicalOperatorType::LOGICAL_GET) {
				auto &get = node.Cast<LogicalGet>();
				REQUIRE(get.function.supports_bind_data_copy);
				auto disabled = get.function;
				disabled.supports_bind_data_copy = false;
				REQUIRE_FALSE(get.function == disabled);
				get.function.supports_bind_data_copy = false;
				REQUIRE_FALSE(CostBasedOptimizer::ShouldOptimize(*writer.context, *planner.plan));
				get.function.supports_bind_data_copy = true;
				++scans;
			}
			for (auto &child : node.children) {
				pending.push_back(child.get());
			}
		}
		REQUIRE(scans == 1);
		Parser native_parser(*writer.context);
		native_parser.ParseQuery("SELECT sum(i) FROM native_cbo_control");
		Planner native_planner(*writer.context);
		native_planner.CreatePlan(std::move(native_parser.statements[0]));
		REQUIRE(CostBasedOptimizer::ShouldOptimize(*writer.context, *native_planner.plan));
	}
	writer.Rollback();
	result = RunQuery(writer, "SELECT sum(value) FROM rocks.main.t WHERE id >= 2");
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 120);
	result = RunQuery(writer, "SELECT sum(i) FROM native_cbo_control");
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 6);
	Connection reader(db);
	Execute(reader, "PREPARE read_sum AS SELECT sum(value) FROM rocks.main.t");
	reader.BeginTransaction();
	result = RunQuery(reader, "EXECUTE read_sum");
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 130);
	writer.BeginTransaction();
	auto &update_native = catalog.TransactionFor(*writer.context);
	update_native.SetReadWrite();
	auto &update = update_native.Storage();
	const auto target = update.Lookup(*table, 1, EncodePrimaryKey(int64_t(1)));
	REQUIRE(target.has_value());
	update.BeginStatement();
	DataChunk value;
	value.Initialize(allocator, {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(100);
	update.Stage(*table, 1, MutationKind::UPDATE, value, VALUE_ONLY, std::span<const RowTarget>(&*target, 1));
	update.FinishStatement();
	writer.Commit();
	result = RunQuery(reader, "EXECUTE read_sum");
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 130);
	reader.Commit();
	result = RunQuery(reader, "EXECUTE read_sum");
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 220);
	writer.BeginTransaction();
	{
		Parser parser(*writer.context);
		parser.ParseQuery("SELECT id FROM rocks.main.t WHERE value >= 90");
		Planner planner(*writer.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Optimizer optimizer(*planner.binder, *writer.context);
		auto plan = optimizer.Optimize(std::move(planner.plan));
		vector<LogicalOperator *> pending {plan.get()};
		idx_t filtered_scans = 0;
		while (!pending.empty()) {
			auto &node = *pending.back();
			pending.pop_back();
			if (node.type == LogicalOperatorType::LOGICAL_GET) {
				auto &get = node.Cast<LogicalGet>();
				REQUIRE(get.function.filter_pushdown);
				REQUIRE(get.table_filters.ColumnFilterCount() == 1);
				++filtered_scans;
			}
			for (auto &child : node.children) {
				pending.push_back(child.get());
			}
		}
		REQUIRE(filtered_scans == 1);
	}
	writer.Rollback();
	result = RunQuery(writer, "SELECT id FROM rocks.main.t WHERE value >= 90");
	REQUIRE(result->RowCount() == 1);
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
	result = RunQuery(writer, "SELECT count(*) FROM rocks.main.t WHERE value >= 1000");
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0);
	result = RunQuery(writer, "SELECT count(*) FROM rocks.main.t WHERE value IS NULL");
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
	result = RunQuery(writer, "SELECT id, id FROM rocks.main.t WHERE value >= 30 AND id < 5 ORDER BY id");
	REQUIRE(result->RowCount() == 3);
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
	REQUIRE(result->Collection().GetValue(1, 2).GetValue<int64_t>() == 4);
	result = RunQuery(writer, "SELECT count(*) FROM rocks.main.t WHERE value > id * 15 OR value IS NULL");
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 2);
	Execute(reader, "DEALLOCATE read_sum");
	result.reset();
	Execute(writer, "DETACH rocks");
	Execute(writer, "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)");
	result = RunQuery(writer, "SELECT count(*), sum(value) FROM rocks.main.t");
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 5);
	REQUIRE(result->Collection().GetValue(1, 0).GetValue<int64_t>() == 220);
	result.reset();
	Execute(writer, "DETACH rocks");
}

TEST_CASE("Rocks pushed filters match native SQL across types and empty batches", "[rocks_catalog][rocks_filters]") {
	bool cbo = false;
	SECTION("default optimizer") {
		cbo = false;
	}
	SECTION("CBO") {
		cbo = true;
	}
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "ATTACH " + SQLString::ToString(TestCreatePath(cbo ? "filters-cbo" : "filters-default")) +
	                        " AS rocks (TYPE rocksdb)");
	Execute(connection, "SET debug_enable_cbo=" + string(cbo ? "true" : "false"));
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, s VARCHAR, d DOUBLE, b BOOLEAN)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &native = catalog.TransactionFor(*connection.context);
	native.SetReadWrite();
	auto &storage = native.Storage();
	const auto schema = storage.CatalogName(0, "main");
	const auto table = storage.CatalogName(*schema, "t");
	REQUIRE(table);
	auto &allocator = BufferManager::GetBufferManager(*db.instance).GetBufferAllocator();
	const vector<uint32_t> columns {1, 2, 3, 4};
	for (idx_t first = 0; first < STANDARD_VECTOR_SIZE + 2; first += STANDARD_VECTOR_SIZE) {
		const auto count = first == 0 ? idx_t(STANDARD_VECTOR_SIZE) : idx_t(2);
		DataChunk chunk;
		chunk.Initialize(allocator,
		                 {LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::DOUBLE, LogicalType::BOOLEAN});
		{
			auto ids = FlatVector::Writer<int64_t>(chunk.data[0], count);
			auto strings = FlatVector::Writer<string_t>(chunk.data[1], count);
			auto doubles = FlatVector::Writer<double>(chunk.data[2], count);
			auto booleans = FlatVector::Writer<bool>(chunk.data[3], count);
			for (idx_t row = 0; row < count; ++row) {
				ids.WriteValue(int64_t(first + row));
				if (first && row == 1) {
					strings.WriteNull();
					doubles.WriteNull();
					booleans.WriteNull();
				} else {
					strings.WriteValue(first ? "z" : "a");
					doubles.WriteValue(first ? 4.25 : 1.25);
					booleans.WriteValue(first != 0);
				}
			}
		}
		storage.BeginStatement();
		storage.Stage(*table, 1, MutationKind::INSERT, chunk, columns, {},
		              first ? InsertStorage::DELTA : InsertStorage::BASE);
		storage.FinishStatement();
	}
	connection.Commit();
	Execute(connection, "CREATE TABLE control AS SELECT i::BIGINT id, "
	                    "CASE WHEN i=2049 THEN NULL WHEN i=2048 THEN 'z' ELSE 'a' END::VARCHAR s, "
	                    "CASE WHEN i=2049 THEN NULL WHEN i=2048 THEN 4.25 ELSE 1.25 END::DOUBLE d, "
	                    "CASE WHEN i=2049 THEN NULL ELSE i=2048 END::BOOLEAN b FROM range(2050) r(i)");
	const vector<string> predicates {"b",
	                                 "NOT b",
	                                 "b IS NULL",
	                                 "s='z'",
	                                 "s IS NOT NULL",
	                                 "s IN ('a','z')",
	                                 "s LIKE 'z%'",
	                                 "d >= 4 AND d < 5",
	                                 "d IS NULL",
	                                 "d > 0 AND id > 2047",
	                                 "d > id OR s IS NULL",
	                                 "(s='z' AND b) OR (s IS NULL AND d IS NULL)",
	                                 "id=2049",
	                                 "id > 3000"};
	for (const auto &predicate : predicates) {
		INFO(predicate);
		const auto rocks = "SELECT id, id, s, d, b FROM rocks.main.t WHERE " + predicate;
		const auto control = "SELECT id, id, s, d, b FROM control WHERE " + predicate;
		auto difference = RunQuery(connection, "SELECT count(*) FROM ((" + rocks + " EXCEPT ALL " + control +
		                                           ") UNION ALL (" + control + " EXCEPT ALL " + rocks + ")) q");
		REQUIRE(difference->Collection().GetValue(0, 0).GetValue<int64_t>() == 0);
	}
	auto count = RunQuery(connection, "SELECT count(*) FROM rocks.main.t WHERE b");
	REQUIRE(count->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
}

TEST_CASE("Rocks old SQL snapshots survive table drop and name reuse", "[rocks_catalog][rocks_catalog_lifetime]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection writer(db);
	Connection reader(db);
	Execute(writer,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	const auto root = TestCreatePath("native-catalog-drop-lifetime");
	Execute(writer, "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)");
	Execute(writer, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	writer.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*writer.context, "rocks").Cast<RocksCatalog>();
	auto &native = catalog.TransactionFor(*writer.context);
	native.SetReadWrite();
	auto &storage = native.Storage();
	const auto schema = storage.CatalogName(0, "main");
	const auto original = storage.CatalogName(*schema, "t");
	REQUIRE(original);
	auto &allocator = BufferManager::GetBufferManager(*db.instance).GetBufferAllocator();
	Insert(storage, *original, allocator, InsertStorage::BASE, {{1, 10}, {2, 20}});
	writer.Commit();
	reader.BeginTransaction();
	Execute(reader, "PREPARE old_read AS SELECT sum(value) FROM rocks.main.t");
	auto old = RunQuery(reader, "EXECUTE old_read");
	REQUIRE(old->Collection().GetValue(0, 0).GetValue<int64_t>() == 30);
	Execute(writer, "DROP TABLE rocks.main.t");
	auto missing = writer.Query("SELECT * FROM rocks.main.t");
	missing->Complete();
	REQUIRE(missing->HasError());
	old = RunQuery(reader, "EXECUTE old_read");
	REQUIRE(old->Collection().GetValue(0, 0).GetValue<int64_t>() == 30);
	Execute(writer, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	writer.BeginTransaction();
	auto &replacement_native = catalog.TransactionFor(*writer.context);
	replacement_native.SetReadWrite();
	auto &replacement = replacement_native.Storage();
	const auto new_table = replacement.CatalogName(*schema, "t");
	REQUIRE(new_table);
	REQUIRE(*new_table != *original);
	Insert(replacement, *new_table, allocator, InsertStorage::DELTA, {{1, 99}});
	writer.Commit();
	old = RunQuery(reader, "SELECT sum(value) FROM rocks.main.t");
	REQUIRE(old->Collection().GetValue(0, 0).GetValue<int64_t>() == 30);
	reader.Commit();
	auto current = RunQuery(reader, "EXECUTE old_read");
	REQUIRE(current->Collection().GetValue(0, 0).GetValue<int64_t>() == 99);
	Execute(reader, "DEALLOCATE old_read");
	old.reset();
	current.reset();
	missing.reset();
	Execute(writer, "DETACH rocks");
	Execute(writer, "ATTACH " + SQLString::ToString(root) + " AS renamed (TYPE rocksdb)");
	current = RunQuery(reader, "SELECT sum(value) FROM renamed.main.t");
	REQUIRE(current->Collection().GetValue(0, 0).GetValue<int64_t>() == 99);
}

TEST_CASE("Rocks read-only open preserves files and excludes native writers", "[rocks_catalog][rocks_readonly]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	DuckDB other_db(nullptr, &config);
	Connection connection(db);
	Connection other(other_db);
	const auto load =
	    "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension");
	Execute(connection, load);
	Execute(other, load);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto missing = TestCreatePath("native-readonly-missing");
	REQUIRE_FALSE(fs.DirectoryExists(missing));
	auto failed = connection.Query("ATTACH " + SQLString::ToString(missing) + " AS rocks (TYPE rocksdb, READ_ONLY)");
	failed->Complete();
	REQUIRE(failed->HasError());
	REQUIRE_FALSE(fs.DirectoryExists(missing));
	const auto root = TestCreatePath("native-readonly-existing");
	const auto attach = "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb";
	Execute(connection, attach + ")");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &native = catalog.TransactionFor(*connection.context);
	native.SetReadWrite();
	auto &storage = native.Storage();
	const auto schema = storage.CatalogName(0, "main");
	const auto table = storage.CatalogName(*schema, "t");
	REQUIRE(table);
	auto &allocator = BufferManager::GetBufferManager(*db.instance).GetBufferAllocator();
	Insert(storage, *table, allocator, InsertStorage::BASE, {{1, 10}, {2, 20}});
	Insert(storage, *table, allocator, InsertStorage::DELTA, {{3, 30}});
	connection.Commit();
	failed = other.Query(attach + ", READ_ONLY)");
	failed->Complete();
	REQUIRE(failed->HasError());
	REQUIRE(StringUtil::Lower(failed->GetError()).find("lock") != string::npos);
	Execute(connection, "DETACH rocks");
	std::map<string, string> before;
	CaptureDirectory(fs, root, before);
	Execute(connection, attach + ", READ_ONLY)");
	auto rows = RunQuery(connection, "SELECT count(*), sum(value) FROM rocks.main.t");
	REQUIRE(rows->Collection().GetValue(0, 0).GetValue<int64_t>() == 3);
	REQUIRE(rows->Collection().GetValue(1, 0).GetValue<int64_t>() == 60);
	connection.BeginTransaction();
	auto &readonly_catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	REQUIRE(readonly_catalog.Domain()->Options().read_only);
	REQUIRE(readonly_catalog.Domain()->Metrics().write_attempts == 0);
	auto &readonly_transaction = readonly_catalog.TransactionFor(*connection.context).Storage();
	REQUIRE_THROWS_MATCHES(readonly_transaction.BeginStatement(), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Read-only")));
	REQUIRE_THROWS_MATCHES(readonly_transaction.TransactionId(), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Read-only")));
	REQUIRE_THROWS_MATCHES(readonly_catalog.Domain()->Flush(), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Read-only")));
	connection.Rollback();
	rows.reset();
	failed.reset();
	Execute(connection, "DETACH rocks");
	std::map<string, string> after;
	CaptureDirectory(fs, root, after);
	REQUIRE(before == after);
	// A competing writable open may create its own diagnostic log before native lock acquisition fails.
	Execute(connection, attach + ", READ_ONLY)");
	failed = other.Query(attach + ")");
	failed->Complete();
	REQUIRE(failed->HasError());
	REQUIRE(StringUtil::Lower(failed->GetError()).find("lock") != string::npos);
	failed.reset();
	Execute(connection, "DETACH rocks");
	Execute(other, attach + ")");
	rows = RunQuery(other, "SELECT sum(value) FROM rocks.main.t");
	REQUIRE(rows->Collection().GetValue(0, 0).GetValue<int64_t>() == 60);
}
