#include "storage_test_helpers.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/rocksdb/rocks_catalog.hpp"
#include "duckdb/optimizer/cbo/cost_based_optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"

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
