#include "storage_test_helpers.hpp"
#include "../program/wire_client.hpp"
#include "dbserver/server/mysql_server.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/main/config.hpp"

using namespace duckdb;

TEST_CASE("MySQL Rocks SQL writes use the same atomic native backend", "[rocks_mysql][rocks_dml]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB database(nullptr, &config);
	Connection setup(database);
	auto loaded = setup.Query(
	    "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	loaded->Complete();
	INFO((loaded->HasError() ? loaded->GetError() : string()));
	REQUIRE_FALSE(loaded->HasError());
	dbserver::server::ServerOptions options;
	options.port = 0;
	options.password_hash = dbserver::proto::StoredHashForPassword("secret");
	dbserver::server::MySqlServer server(database, options);
	server.Start();
	mysql_test::WireClient writer, reader;
	REQUIRE(writer.Connect(server.BoundPort()));
	REQUIRE(reader.Connect(server.BoundPort()));
	auto execute = [&](mysql_test::WireClient &client, const string &sql) {
		auto replies = client.Query(sql);
		REQUIRE(replies.size() == 1);
		INFO(replies[0].message);
		REQUIRE(replies[0].error == 0);
		return replies[0];
	};
	execute(writer, "ATTACH " + SQLString::ToString(TestCreatePath("mysql-rocks-dml")) + " AS rocks (TYPE rocksdb)");
	execute(writer, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, n BIGINT)");
	execute(writer, "INSERT INTO rocks.main.t VALUES (1,10),(2,20)");
	execute(writer, "BEGIN");
	execute(writer, "INSERT INTO rocks.main.t VALUES (1,100),(3,30) ON CONFLICT(id) DO UPDATE SET n=excluded.n");
	REQUIRE(execute(writer, "SELECT sum(n) FROM rocks.main.t").rows[0][0] == "150");
	REQUIRE(execute(reader, "SELECT sum(n) FROM rocks.main.t").rows[0][0] == "30");
	execute(writer, "ROLLBACK");
	execute(writer, "SET debug_enable_cbo=true");
	execute(writer, "UPDATE rocks.main.t SET n=n+1");
	REQUIRE(execute(reader, "SELECT sum(n) FROM rocks.main.t").rows[0][0] == "32");
	auto failed = writer.Query("INSERT INTO rocks.main.t VALUES (4,40),(1,999)");
	REQUIRE(failed.size() == 1);
	REQUIRE(failed[0].error != 0);
	REQUIRE(execute(writer, "SELECT count(*) FROM rocks.main.t").rows[0][0] == "2");
	writer.socket.Close();
	reader.socket.Close();
	server.Stop();
}
