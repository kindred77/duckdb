#include "storage_test_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/rocksdb/rocks_catalog.hpp"

#include <chrono>
#include <condition_variable>
#include <future>

using namespace duckdb;

TEST_CASE("Rocks nested writes reject waiting on their own active statement", "[rocks_dml_identity]") {
	bool independent = false;
	SECTION("inherited transaction") {
	}
	SECTION("independent connection on the same execution thread") {
		independent = true;
	}
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB database(nullptr, &config);
	Connection connection(database);
	auto execute = [&](const string &sql) {
		auto result = connection.Query(sql);
		result->Complete();
		return result->HasError() ? result->GetError() : string();
	};
	REQUIRE(execute("LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"))
	            .empty());
	const auto root = TestCreatePath(independent ? "rocks-nested-independent" : "rocks-nested-write");
	REQUIRE(execute("ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)").empty());
	REQUIRE(execute("CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, n BIGINT)").empty());
	ScalarFunction nested("rocks_nested_write", {LogicalType::BIGINT}, LogicalType::BIGINT,
	                      [independent](DataChunk &args, ExpressionState &state, Vector &result) {
		                      auto &context = state.GetClientContext();
		                      auto child =
		                          independent ? Connection(*context.db) : Connection::CreateInTransaction(context);
		                      if (independent) {
			                      auto deadline = child.Query("SET max_execution_time=1000");
			                      deadline->Complete();
			                      if (deadline->HasError()) {
				                      deadline->GetErrorObject().Throw();
			                      }
		                      }
		                      auto written = child.Query("INSERT INTO rocks.main.t VALUES (2,20)");
		                      written->Complete();
		                      if (written->HasError()) {
			                      written->GetErrorObject().Throw();
		                      }
		                      result.Reference(args.data[0]);
	                      });
	nested.SetStability(FunctionStability::VOLATILE);
	CreateScalarFunctionInfo info(std::move(nested));
	connection.context->RunFunctionInTransaction(
	    [&] { Catalog::GetSystemCatalog(*connection.context).CreateFunction(*connection.context, info); });
	REQUIRE(execute("SET max_execution_time=2000").empty());
	const auto error = execute("INSERT INTO rocks.main.t VALUES (1,rocks_nested_write(10))");
	INFO(error);
	REQUIRE(error.find("own active statement") != string::npos);
	if (independent) {
		REQUIRE(execute("CREATE TABLE rocks.main.u(id BIGINT PRIMARY KEY, n BIGINT)").empty());
		REQUIRE(execute("INSERT INTO rocks.main.u VALUES (1,rocks_nested_write(10))").empty());
		auto other = connection.Query("SELECT n FROM rocks.main.u WHERE id=1");
		other->Complete();
		REQUIRE_FALSE(other->HasError());
		REQUIRE(other->Collection().GetValue(0, 0).GetValue<int64_t>() == 10);
	}
	REQUIRE(execute("INSERT INTO rocks.main.t VALUES (3,30)").empty());
	auto result = connection.Query("SELECT count(*), sum(n) FROM rocks.main.t");
	result->Complete();
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == (independent ? 2 : 1));
	REQUIRE(result->Collection().GetValue(1, 0).GetValue<int64_t>() == (independent ? 50 : 30));
}

TEST_CASE("Rocks inherited connections serialize overlapping write statements", "[rocks_dml_identity]") {
	bool update = false;
	bool merge = false;
	SECTION("MERGE captures input after shared admission") {
		update = true;
		merge = true;
	}
	bool prepared = false, cte = false, removing = false, insert_select = false, subquery = false;
	bool fresh_target = false;
	SECTION("an admitted update observes a preceding insert into an empty table") {
		update = fresh_target = true;
	}
	SECTION("CBO prepared update replans an empty input after a preceding insert") {
		update = fresh_target = prepared = true;
	}
	SECTION("prepared updates capture input after admission") {
		update = prepared = true;
	}
	SECTION("data modifying CTE captures input after admission") {
		update = cte = true;
	}
	SECTION("delete predicates capture input after admission") {
		update = removing = true;
	}
	SECTION("insert select captures input after admission") {
		update = insert_select = true;
	}
	SECTION("scalar subqueries capture input after admission") {
		update = subquery = true;
	}
	bool cancel = false;
	bool ddl = false;
	SECTION("waiter cancellation releases admission") {
		cancel = true;
	}
	SECTION("DDL waits for a preceding shared write") {
		ddl = true;
	}
	SECTION("independent inserts") {
	}
	SECTION("updates read the preceding shared statement") {
		update = true;
	}
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB database(nullptr, &config);
	Connection first(database);
	auto execute = [](Connection &connection, const string &sql) {
		auto result = connection.Query(sql);
		result->Complete();
		return result->HasError() ? result->GetError() : string();
	};
	REQUIRE(execute(first,
	                "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"))
	            .empty());
	REQUIRE(
	    execute(first, "ATTACH " +
	                       SQLString::ToString(TestCreatePath(
	                           fresh_target ? (prepared ? "rocks-shared-fresh-prepared" : "rocks-shared-fresh-update")
	                           : prepared   ? "rocks-shared-prepared"
	                           : cte        ? "rocks-shared-cte"
	                           : removing   ? "rocks-shared-delete"
	                           : insert_select ? "rocks-shared-insert-select"
	                           : subquery      ? "rocks-shared-subquery"
	                           : merge         ? "rocks-shared-merge"
	                           : update        ? "rocks-shared-updates"
	                           : cancel        ? "rocks-shared-cancel"
	                           : ddl           ? "rocks-shared-ddl"
	                                           : "rocks-shared-writes")) +
	                       " AS rocks (TYPE rocksdb)")
	        .empty());
	REQUIRE(execute(first, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, n BIGINT)").empty());
	if (fresh_target && prepared) {
		REQUIRE(execute(first, "SET debug_enable_cbo=true").empty());
	}
	if (update && !fresh_target) {
		REQUIRE(execute(first, "INSERT INTO rocks.main.t VALUES (1,10)").empty());
	}
	struct Gate {
		std::mutex lock;
		std::condition_variable changed;
		bool entered = false;
		bool released = false;
	};
	auto gate = make_shared_ptr<Gate>();
	ScalarFunction pause(
	    "rocks_write_gate", {LogicalType::BIGINT}, LogicalType::BIGINT,
	    [gate](DataChunk &args, ExpressionState &, Vector &result) {
		    std::unique_lock<std::mutex> guard(gate->lock);
		    gate->entered = true;
		    gate->changed.notify_all();
		    if (!gate->changed.wait_for(guard, std::chrono::seconds(5), [&] { return gate->released; })) {
			    throw InvalidInputException("Rocks shared-write test gate timed out");
		    }
		    result.Reference(args.data[0]);
	    });
	pause.SetStability(FunctionStability::VOLATILE);
	CreateScalarFunctionInfo info(std::move(pause));
	first.context->RunFunctionInTransaction(
	    [&] { Catalog::GetSystemCatalog(*first.context).CreateFunction(*first.context, info); });
	REQUIRE(execute(first, "BEGIN").empty());
	auto second = Connection::CreateInTransaction(*first.context);
	if (fresh_target && prepared) {
		REQUIRE(execute(second, "SET debug_enable_cbo=true").empty());
	}
	if (prepared) {
		REQUIRE(execute(second, "PREPARE shared_update AS UPDATE rocks.main.t SET n=n+1").empty());
	}
	if (cancel) {
		REQUIRE(execute(second, "SET max_execution_time=50").empty());
	}
	auto writing = std::async(std::launch::async, [&] {
		return execute(first, fresh_target ? "INSERT INTO rocks.main.t VALUES (1,rocks_write_gate(10))"
		                      : merge  ? "INSERT INTO rocks.main.t VALUES (1,rocks_write_gate(10)) ON CONFLICT(id) DO "
		                                 "UPDATE SET n=excluded.n+1"
		                      : update ? "UPDATE rocks.main.t SET n=rocks_write_gate(n)+1"
		                               : "INSERT INTO rocks.main.t VALUES (1, rocks_write_gate(10))");
	});
	bool entered;
	{
		std::unique_lock<std::mutex> guard(gate->lock);
		entered = gate->changed.wait_for(guard, std::chrono::seconds(3), [&] { return gate->entered; });
	}
	auto other = std::async(std::launch::async, [&] {
		return execute(second, prepared        ? "EXECUTE shared_update"
		                       : cte           ? "WITH changed AS (UPDATE rocks.main.t SET n=n+1) SELECT * FROM changed"
		                       : removing      ? "DELETE FROM rocks.main.t WHERE n=11"
		                       : insert_select ? "INSERT INTO rocks.main.t SELECT 2,n+1 FROM rocks.main.t"
		                       : subquery      ? "UPDATE rocks.main.t SET n=(SELECT max(n) FROM rocks.main.t)+1"
		                       : merge  ? "INSERT INTO rocks.main.t VALUES (1,0) ON CONFLICT(id) DO UPDATE SET n=t.n+1"
		                       : update ? "UPDATE rocks.main.t SET n=n+1"
		                       : ddl    ? "CREATE TABLE rocks.main.other(id BIGINT PRIMARY KEY)"
		                                : "INSERT INTO rocks.main.t VALUES (2,20)");
	});
	const auto waiter_status = other.wait_for(std::chrono::milliseconds(cancel ? 500 : 100));
	{
		std::lock_guard<std::mutex> guard(gate->lock);
		gate->released = true;
	}
	gate->changed.notify_all();
	const auto first_error = writing.get();
	const auto second_error = other.get();
	INFO(first_error);
	INFO(second_error);
	REQUIRE(entered);
	if (cancel) {
		REQUIRE(waiter_status == std::future_status::ready);
		REQUIRE(second_error.find("maximum execution time") != string::npos);
		REQUIRE(execute(first, "ROLLBACK").empty());
		auto result = first.Query("SELECT count(*) FROM rocks.main.t");
		result->Complete();
		REQUIRE_FALSE(result->HasError());
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0);
		return;
	}
	REQUIRE(waiter_status == std::future_status::timeout);
	REQUIRE(first_error.empty());
	REQUIRE(second_error.empty());
	auto result = first.Query("SELECT count(*), coalesce(sum(n),0) FROM rocks.main.t");
	result->Complete();
	REQUIRE_FALSE(result->HasError());
	const int64_t expected_rows = removing ? 0 : insert_select ? 2 : update || ddl ? 1 : 2;
	const int64_t expected_sum = removing ? 0 : insert_select ? 23 : fresh_target ? 11 : update ? 12 : ddl ? 10 : 30;
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == expected_rows);
	REQUIRE(result->Collection().GetValue(1, 0).GetValue<int64_t>() == expected_sum);
	REQUIRE(execute(first, "ROLLBACK").empty());
}

TEST_CASE("Rocks planning admission releases without starting a storage statement", "[rocks_dml_admission]") {
	bool strict = false;
	SECTION("native syntactic-error recovery preserves the storage transaction") {
	}
	SECTION("native default invalidation still requires rollback") {
		strict = true;
	}
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB database(nullptr, &config);
	Connection first(database);
	auto execute = [](Connection &connection, const string &sql) {
		auto result = connection.Query(sql);
		result->Complete();
		return result->HasError() ? result->GetError() : string();
	};
	REQUIRE(execute(first,
	                "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"))
	            .empty());
	REQUIRE(execute(first, "ATTACH " +
	                           SQLString::ToString(TestCreatePath(strict ? "rocks-planning-admission-strict"
	                                                                     : "rocks-planning-admission")) +
	                           " AS rocks (TYPE rocksdb)")
	            .empty());
	REQUIRE(execute(first, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, n BIGINT)").empty());
	if (!strict) {
		REQUIRE(
		    execute(first, "SET default_transaction_invalidation_policy='SYNTACTIC_ERRORS_DO_NOT_INVALIDATE'").empty());
	}
	REQUIRE(execute(first, "BEGIN").empty());
	REQUIRE(execute(first, "INSERT INTO rocks.main.t VALUES (1,10)").empty());
	REQUIRE_FALSE(execute(first, "UPDATE rocks.main.t SET unknown_column=1").empty());
	if (strict) {
		const auto read_error = execute(first, "SELECT * FROM rocks.main.t");
		REQUIRE(read_error.find("aborted") != string::npos);
		REQUIRE(execute(first, "ROLLBACK").empty());
		auto result = first.Query("SELECT count(*) FROM rocks.main.t");
		result->Complete();
		REQUIRE_FALSE(result->HasError());
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0);
		REQUIRE(execute(first, "INSERT INTO rocks.main.t VALUES (2,20)").empty());
		return;
	}
	const auto prepared_error = execute(first, "PREPARE planned_write AS UPDATE rocks.main.t SET n=n+1");
	INFO(prepared_error);
	REQUIRE(prepared_error.empty());
	REQUIRE(execute(first, "EXPLAIN UPDATE rocks.main.t SET n=n+1").empty());
	auto second = Connection::CreateInTransaction(*first.context);
	REQUIRE(execute(second, "SET max_execution_time=1000").empty());
	REQUIRE(execute(second, "UPDATE rocks.main.t SET n=n+1").empty());
	REQUIRE(execute(first, "EXECUTE planned_write").empty());
	auto result = first.Query("SELECT n FROM rocks.main.t");
	result->Complete();
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 12);
	REQUIRE(execute(first, "ROLLBACK").empty());
	result = first.Query("SELECT count(*) FROM rocks.main.t");
	result->Complete();
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0);
	REQUIRE(execute(first, "CREATE TABLE native_t AS SELECT 42 AS n").empty());
	REQUIRE(execute(first, "WITH x AS (SELECT n FROM native_t) SELECT * FROM x UNION ALL SELECT (SELECT 7)").empty());
	REQUIRE(
	    execute(first, "WITH RECURSIVE x(n) AS (SELECT 1 UNION ALL SELECT n+1 FROM x WHERE n<3) SELECT sum(n) FROM x")
	        .empty());
	REQUIRE(execute(first, "SELECT * FROM (PIVOT native_t ON n USING count(*))").empty());
	REQUIRE(execute(first, "SHOW TABLES").empty());
	REQUIRE(execute(first, "DESCRIBE native_t").empty());
}

TEST_CASE("Rocks statement snapshots retain private Base and Delta after transaction rollback",
          "[rocks_dml_identity]") {
	using namespace duckdb::rocks_storage;
	using namespace duckdb::rocks_storage::test_support;
	DuckDB database(nullptr);
	auto &manager = BufferManager::GetBufferManager(*database.instance);
	auto &fs = FileSystem::GetFileSystem(*database.instance);
	StorageDomain domain(fs, manager, TestCreatePath("rocks-private-base-view"), 1);
	const auto table = Seed(domain);
	const auto baseline = manager.GetUsedMemory();
	{
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		transaction->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		const auto object = transaction->AllocateObjectId();
		transaction->SetCatalogRecord(object, "original");
		transaction->SetCatalogName(0, "original", object);
		transaction->FinishStatement();
		auto frozen = make_uniq<StorageSnapshot>(*transaction);
		auto targets = transaction->Read(table, 1, 1, 0, 2, BOTH, true);
		transaction->BeginStatement();
		DataChunk empty;
		transaction->Stage(table, 1, MutationKind::DELETE, empty, {},
		                   std::span<const RowTarget>(targets.targets.data(), 1));
		transaction->SetCatalogRecord(object, "changed");
		transaction->SetCatalogName(0, "original", std::nullopt);
		transaction->FinishStatement();
		REQUIRE(transaction->Read(table, 1, 1, 0, 2, BOTH).data.size() == 1);
		transaction->Rollback();
		transaction.reset();
		REQUIRE(frozen->CatalogName(0, "original") == object);
		REQUIRE(frozen->CatalogRecord(object) == "original");
		REQUIRE(frozen->RowGroup(table, 1).row_count == 2);
		auto retained = frozen->Read(table, 1, 1, 0, 2, BOTH);
		REQUIRE(retained.data.size() == 2);
		REQUIRE(retained.data.GetValue(1, 0).GetValue<int64_t>() == 10);
		REQUIRE(retained.data.GetValue(1, 1).GetValue<int64_t>() == 20);
		frozen.reset();
		REQUIRE(retained.data.GetValue(1, 0).GetValue<int64_t>() == 10);
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Rocks shared readers keep one overlay while other connections finish writes",
          "[rocks_dml_identity][rocks_shared_read_view]") {
	using namespace duckdb::rocks_storage;
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB database(nullptr, &config);
	Connection writer(database);
	auto execute = [](Connection &connection, const string &sql) {
		auto result = connection.Query(sql);
		result->Complete();
		INFO((result->HasError() ? result->GetError() : string()));
		REQUIRE_FALSE(result->HasError());
	};
	execute(writer,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	execute(writer,
	        "ATTACH " + SQLString::ToString(TestCreatePath("rocks-shared-read-view")) + " AS rocks (TYPE rocksdb)");
	execute(writer, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, n BIGINT)");
	execute(writer, "BEGIN");
	execute(writer, "INSERT INTO rocks.main.t SELECT i,0 FROM range(3000) t(i)");
	auto reader = Connection::CreateInTransaction(*writer.context);
	auto &catalog = Catalog::GetCatalog(*reader.context, "rocks").Cast<RocksCatalog>();
	auto &native = catalog.TransactionFor(*reader.context);
	auto &storage = native.Storage();
	const auto schema = storage.CatalogName(0, "main");
	REQUIRE(schema);
	const auto table = storage.CatalogName(*schema, "t");
	REQUIRE(table);
	auto entry = catalog.Table(native, catalog.Schema(native, *schema), *table);
	unique_ptr<FunctionData> bind;
	auto function = entry->GetScanFunction(*reader.context, bind);
	TableFunctionInitInput initialize(bind.get(), vector<column_t> {0, 1}, vector<idx_t> {}, nullptr);
	auto state = function.init_global(*reader.context, initialize);
	ThreadContext thread(*reader.context);
	ExecutionContext execution(*reader.context, thread, nullptr);
	auto local = function.init_local(execution, initialize, state.get());
	DataChunk output;
	output.Initialize(BufferManager::GetBufferManager(*database.instance).GetBufferAllocator(),
	                  {LogicalType::BIGINT, LogicalType::BIGINT});
	TableFunctionInput input(bind.get(), local.get(), state.get());
	function.function(*reader.context, input, output);
	const auto first_count = output.size();
	REQUIRE(first_count > 0);
	REQUIRE(first_count < 3000);
	execute(writer, "UPDATE rocks.main.t SET n=n+10");
	idx_t count = first_count;
	while (true) {
		output.Reset();
		function.function(*reader.context, input, output);
		if (!output.size()) {
			break;
		}
		for (auto value : output.data[1].Values<int64_t>()) {
			REQUIRE(value.GetValue() == 0);
		}
		count += output.size();
	}
	REQUIRE(count == 3000);
	local.reset();
	state.reset();
	bind.reset();
	native.RefreshReadView(*reader.context);
	auto result = reader.Query("SELECT sum(n) FROM rocks.main.t");
	result->Complete();
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 30000);
	execute(writer, "ROLLBACK");
}

TEST_CASE("Prepared DML refreshes private targets after rollback and duplicate targets stay statement local",
          "[rocks_dml_private_target_lifetime]") {
	for (const bool cbo : {false, true}) {
		INFO("CBO enabled " << cbo);
		DBConfig config;
		config.SetOptionByName("allow_unsigned_extensions", true);
		DuckDB database(nullptr, &config);
		Connection connection(database);
		const auto query = [&](const string &sql) {
			auto result = connection.Query(sql);
			result->Complete();
			INFO(sql);
			INFO((result->HasError() ? result->GetError() : string()));
			REQUIRE_FALSE(result->HasError());
			return result;
		};
		query("LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
		query("SET debug_enable_cbo=" + string(cbo ? "true" : "false"));
		query("ATTACH " + SQLString::ToString(TestCreatePath(cbo ? "private-target-cbo" : "private-target-native")) +
		      " AS rocks (TYPE rocksdb)");
		query("CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,n BIGINT)");
		query("BEGIN");
		query("INSERT INTO rocks.main.t VALUES(1,10)");
		auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<rocks_storage::RocksCatalog>();
		auto &initial = catalog.TransactionFor(*connection.context).Storage();
		const auto table = *initial.CatalogName(*initial.CatalogName(0, "main"), "t");
		const auto discarded = *initial.Lookup(table, 1, rocks_storage::EncodePrimaryKey(int64_t(1)));
		auto prepared = connection.Prepare("UPDATE rocks.main.t SET n=n+1 WHERE id=1");
		REQUIRE_FALSE(prepared->HasError());
		query("ROLLBACK");
		query("BEGIN");
		query("INSERT INTO rocks.main.t VALUES(1,100),(2,200)");
		auto &current = catalog.TransactionFor(*connection.context).Storage();
		const auto fresh = *current.Lookup(table, 1, rocks_storage::EncodePrimaryKey(int64_t(1)));
		REQUIRE(fresh.location == discarded.location);
		auto frozen = make_uniq<rocks_storage::StorageSnapshot>(current);
		const auto execute_prepared = [&] {
			auto result = prepared->Execute();
			result->Complete();
			INFO((result->HasError() ? result->GetError() : string()));
			REQUIRE_FALSE(result->HasError());
			REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
		};
		execute_prepared();
		REQUIRE(query("SELECT n FROM rocks.main.t WHERE id=1")->Collection().GetValue(0, 0).GetValue<int64_t>() == 101);
		REQUIRE(frozen
		            ->Read(table, 1, fresh.location.row_group_id, fresh.location.ordinal, 1,
		                   rocks_storage::test_support::VALUE_ONLY)
		            .data.GetValue(0, 0)
		            .GetValue<int64_t>() == 100);
		query("COMMIT");
		execute_prepared();
		REQUIRE(query("SELECT n FROM rocks.main.t WHERE id=1")->Collection().GetValue(0, 0).GetValue<int64_t>() == 102);
		const auto erase = "DELETE FROM rocks.main.t USING (VALUES(1),(1)) src(id) WHERE t.id=src.id";
		query("BEGIN");
		REQUIRE(query(erase)->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
		query("ROLLBACK");
		REQUIRE(query("SELECT n FROM rocks.main.t WHERE id=1")->Collection().GetValue(0, 0).GetValue<int64_t>() == 102);
		REQUIRE(query(erase)->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
		auto remaining = query("SELECT id,n FROM rocks.main.t");
		REQUIRE(remaining->RowCount() == 1);
		REQUIRE(remaining->Collection().GetValue(0, 0).GetValue<int64_t>() == 2);
		REQUIRE(remaining->Collection().GetValue(1, 0).GetValue<int64_t>() == 200);
		REQUIRE(frozen
		            ->Read(table, 1, fresh.location.row_group_id, fresh.location.ordinal, 1,
		                   rocks_storage::test_support::VALUE_ONLY)
		            .data.GetValue(0, 0)
		            .GetValue<int64_t>() == 100);
	}
}
