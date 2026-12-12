#include "catch.hpp"
#include "dbserver/engine/duckdb_session.hpp"
#include "dbserver/engine/mysql_type_mapping.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "test_helpers.hpp"
#include <functional>
#include <system_error>

using namespace dbserver::engine;

namespace {
struct Capture final : ResultConsumer {
	uint64_t rows = 0;
	uint64_t affected = 0;
	size_t chunks = 0;
	size_t begins = 0;
	size_t ends = 0;
	size_t commands = 0;
	std::vector<dbserver::proto::ColumnDefinition> columns;
	std::vector<bool> completed_more;
	std::vector<std::vector<std::optional<std::string>>> first_rows;
	std::function<void()> on_chunk;
	void OnResultSetBegin(const std::vector<dbserver::proto::ColumnDefinition> &value, bool) override {
		++begins;
		columns = value;
	}
	void OnChunk(const duckdb::DataChunk &chunk) override {
		++chunks;
		rows += chunk.size();
		for (duckdb::idx_t row = 0; row < chunk.size() && first_rows.size() < 8; ++row) {
			std::vector<std::optional<std::string>> cells;
			for (duckdb::idx_t col = 0; col < chunk.ColumnCount(); ++col) {
				cells.push_back(ToMySqlText(chunk.GetValue(col, row)));
			}
			first_rows.push_back(std::move(cells));
		}
		if (on_chunk) {
			on_chunk();
		}
	}
	void OnResultSetEnd(bool more) override {
		++ends;
		completed_more.push_back(more);
	}
	void OnCommandOk(uint64_t count, bool more) override {
		++commands;
		affected += count;
		completed_more.push_back(more);
	}
};
} // namespace

TEST_CASE("MySQL backend propagates transport failure instead of generating SQL error", "[mysql_session]") {
	duckdb::DuckDB database(nullptr);
	DuckDbSession session(database);
	Capture capture;
	capture.on_chunk = [] {
		throw std::system_error(std::make_error_code(std::errc::timed_out), "partial send");
	};
	REQUIRE_THROWS_AS(session.Execute("SELECT * FROM range(10000)", capture), std::system_error);
	REQUIRE(capture.ends == 0);
}

TEST_CASE("MySQL backend clients share live Rocks node defaults and retain table overrides",
          "[mysql_rocks_node_policy]") {
	duckdb::DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	duckdb::DuckDB database(nullptr, &config);
	DuckDbSession admin(database), worker(database);
	auto command = [](DuckDbSession &session, const std::string &sql) {
		Capture capture;
		const auto result = session.Execute(sql, capture);
		INFO(result.error);
		REQUIRE(result.ok);
	};
	command(admin, "LOAD " + duckdb::SQLString::ToString(duckdb::TestBuildDirectory() +
	                                                     "/extension/rocksdb/rocksdb.duckdb_extension"));
	command(admin, "ATTACH " + duckdb::SQLString::ToString(duckdb::TestCreatePath("mysql-node-base-policy")) +
	                   " AS rocks (TYPE rocksdb)");
	command(worker, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY)");
	command(worker, "INSERT INTO rocks.main.t VALUES (1)");
	command(admin, "SET GLOBAL rocksdb_base_policy = MAP {'base_l0_target_bytes':128, 'base_l0_max_bytes':256}");
	Capture defaults;
	REQUIRE(
	    worker
	        .Execute("SELECT map_extract_value(current_setting('rocksdb_base_policy'), 'base_l0_max_bytes')", defaults)
	        .ok);
	REQUIRE(defaults.first_rows.size() == 1);
	REQUIRE(defaults.first_rows[0][0] == "256");
	command(worker, "BEGIN");
	command(worker, "INSERT INTO rocks.main.t VALUES (2)");
	command(worker, "ROLLBACK");
	command(admin, "ALTER TABLE rocks.main.t SET (base_l0_target_bytes=524288, base_l0_max_bytes=1048576)");
	command(worker, "INSERT INTO rocks.main.t VALUES (2)");
	Capture rows;
	REQUIRE(worker.Execute("SELECT id FROM rocks.main.t ORDER BY id", rows).ok);
	REQUIRE(rows.first_rows.size() == 2);
	REQUIRE(rows.first_rows[0][0] == "1");
	REQUIRE(rows.first_rows[1][0] == "2");
	command(admin, "RESET GLOBAL rocksdb_base_policy");
	Capture definition;
	REQUIRE(worker
	            .Execute("SELECT sql FROM duckdb_tables() WHERE database_name='rocks' AND schema_name='main' "
	                     "AND table_name='t'",
	                     definition)
	            .ok);
	REQUIRE(definition.first_rows.size() == 1);
	REQUIRE(definition.first_rows[0][0]);
	REQUIRE(definition.first_rows[0][0]->find("base_l0_max_bytes") != std::string::npos);
	REQUIRE(definition.first_rows[0][0]->find("1048576") != std::string::npos);
	command(admin, "ALTER TABLE rocks.main.t RESET (base_l0_target_bytes, base_l0_max_bytes)");
	command(worker, "INSERT INTO rocks.main.t VALUES (3)");
}

TEST_CASE("MySQL backend uses native DuckDB statements and drains writes", "[mysql_session]") {
	duckdb::DuckDB database(nullptr);
	DuckDbSession session(database);
	Capture capture;
	REQUIRE(
	    session.Execute("CREATE TABLE t(i BIGINT); INSERT INTO t SELECT * FROM range(10000); SELECT * FROM t", capture)
	        .ok);
	REQUIRE(capture.commands == 2);
	REQUIRE(capture.affected == 10000);
	REQUIRE(capture.rows == 10000);
	REQUIRE(capture.chunks > 1);
	REQUIRE(capture.begins == 1);
	REQUIRE(capture.ends == 1);
	REQUIRE(capture.completed_more == std::vector<bool> {true, true, false});
	REQUIRE(capture.columns[0].type == dbserver::proto::MySqlType::LongLong);
}

TEST_CASE("MySQL backend sessions isolate transactions and schema settings", "[mysql_session]") {
	duckdb::DuckDB database(nullptr);
	DuckDbSession first(database), second(database);
	Capture setup;
	REQUIRE(first.Execute("CREATE TABLE t(i INTEGER); CREATE SCHEMA other", setup).ok);
	REQUIRE(first.Execute("BEGIN; INSERT INTO t VALUES (7); SET schema='other'", setup).ok);
	REQUIRE(first.HasActiveTransaction());
	Capture own, isolated;
	REQUIRE(first.Execute("SELECT * FROM main.t", own).ok);
	REQUIRE(own.rows == 1);
	REQUIRE(second.Execute("SELECT * FROM t", isolated).ok);
	REQUIRE(isolated.rows == 0);
	Capture schemas;
	REQUIRE(first.Execute("SELECT current_schema()", schemas).ok);
	REQUIRE(schemas.first_rows[0][0] == "other");
	Capture other_schema;
	REQUIRE(second.Execute("SELECT current_schema()", other_schema).ok);
	REQUIRE(other_schema.first_rows[0][0] == "main");
	REQUIRE(first.Execute("ROLLBACK", setup).ok);
	Capture final;
	REQUIRE(second.Execute("SELECT * FROM t", final).ok);
	REQUIRE(final.rows == 0);
}

TEST_CASE("MySQL backend failure never emits successful completion", "[mysql_session]") {
	duckdb::DuckDB database(nullptr);
	DuckDbSession session(database);
	Capture capture;
	auto outcome = session.Execute("SELECT CAST('bad' AS BIGINT)", capture);
	REQUIRE_FALSE(outcome.ok);
	REQUIRE_FALSE(outcome.error.empty());
	REQUIRE(capture.ends == 0);
	REQUIRE(capture.commands == 0);
	Capture good;
	REQUIRE(session.Execute("SELECT 42", good).ok);
	REQUIRE(good.first_rows[0][0] == "42");
}

TEST_CASE("MySQL backend streams without retaining the whole result and reuses connection after interrupt",
          "[mysql_session]") {
	duckdb::DuckDB database(nullptr);
	DuckDbSession session(database);
	Capture capture;
	capture.on_chunk = [&] {
		session.Interrupt();
	};
	auto outcome = session.Execute("SELECT i FROM range(100000000) r(i)", capture);
	REQUIRE_FALSE(outcome.ok);
	REQUIRE(outcome.interrupted);
	REQUIRE(capture.rows > 0);
	REQUIRE(capture.rows < 100000000);
	REQUIRE(capture.ends == 0);
	Capture next;
	REQUIRE(session.Execute("SELECT 123", next).ok);
	REQUIRE(next.first_rows[0][0] == "123");
}

TEST_CASE("MySQL backend preserves exact values and publishes truthful wire types", "[mysql_session]") {
	duckdb::DuckDB database(nullptr);
	DuckDbSession session(database);
	Capture capture;
	REQUIRE(session
	            .Execute("SELECT 18446744073709551615::UBIGINT u, 170141183460469231731687303715884105727::HUGEINT h, "
	                     "12345678901234567890.1234::DECIMAL(24,4) d, true b, NULL n, '' s, '\\x00\\xFF'::BLOB x, "
	                     "DATE '2026-12-08' dt, [1,2] nested",
	                     capture)
	            .ok);
	REQUIRE(capture.first_rows[0][0] == "18446744073709551615");
	REQUIRE((capture.columns[0].flags & 0x20) != 0);
	REQUIRE(capture.columns[0].type == dbserver::proto::MySqlType::LongLong);
	REQUIRE(capture.first_rows[0][1] == "170141183460469231731687303715884105727");
	REQUIRE(capture.columns[1].type == dbserver::proto::MySqlType::NewDecimal);
	REQUIRE(capture.first_rows[0][2] == "12345678901234567890.1234");
	REQUIRE(capture.columns[2].decimals == 4);
	REQUIRE(capture.first_rows[0][3] == "1");
	REQUIRE_FALSE(capture.first_rows[0][4].has_value());
	REQUIRE(capture.first_rows[0][5] == "");
	REQUIRE(capture.first_rows[0][6] == std::string("\0\xff", 2));
	REQUIRE(capture.columns[6].charset == 63);
	REQUIRE(capture.first_rows[0][7] == "2026-12-08");
	REQUIRE(capture.first_rows[0][8] == "[1, 2]");
	REQUIRE(capture.columns[8].type == dbserver::proto::MySqlType::VarString);
}

TEST_CASE("MySQL backend late execution errors do not send result success", "[mysql_session]") {
	duckdb::DuckDB database(nullptr);
	DuckDbSession session(database);
	Capture setup;
	// As in native chunk-boundary tests, force producer backpressure before the failing chunk.
	REQUIRE(
	    session.Execute("SET threads=1; SET max_streaming_buffer_size='1b'; SET enable_caching_operators=false", setup)
	        .ok);
	Capture capture;
	auto result = session.Execute(
	    "SELECT CAST(CASE WHEN i < 100000 THEN '1' ELSE 'bad' END AS INTEGER) FROM range(200000) r(i)", capture);
	REQUIRE_FALSE(result.ok);
	REQUIRE(capture.begins == 1);
	REQUIRE(capture.rows > 0);
	REQUIRE(capture.ends == 0);
	REQUIRE(capture.commands == 0);
}

TEST_CASE("MySQL backend abandoned returning write rolls back before publishing success", "[mysql_session]") {
	duckdb::DuckDB database(nullptr);
	DuckDbSession session(database);
	Capture setup;
	REQUIRE(session.Execute("CREATE TABLE t(i BIGINT)", setup).ok);
	Capture disconnected;
	disconnected.on_chunk = [] {
		throw std::runtime_error("consumer disconnected");
	};
	auto result = session.Execute("INSERT INTO t SELECT * FROM range(10000) RETURNING *", disconnected);
	REQUIRE_FALSE(result.ok);
	REQUIRE(disconnected.rows > 0);
	REQUIRE(disconnected.ends == 0);
	Capture check;
	REQUIRE(session.Execute("SELECT count(*) FROM t", check).ok);
	REQUIRE(check.first_rows[0][0] == "0");
}

TEST_CASE("MySQL backend temporal text preserves nanoseconds infinities and nested values", "[mysql_session]") {
	duckdb::DuckDB database(nullptr);
	DuckDbSession session(database);
	Capture capture;
	REQUIRE(session
	            .Execute("SELECT TIME '12:34:56.123456', TIMESTAMP_NS '2026-12-08 12:34:56.123456789', "
	                     "DATE 'infinity', INTERVAL '1 month 2 days', {'n':42}",
	                     capture)
	            .ok);
	for (const auto &column : capture.columns) {
		REQUIRE(column.type == dbserver::proto::MySqlType::VarString);
	}
	REQUIRE(capture.first_rows[0][0] == "12:34:56.123456");
	REQUIRE(capture.first_rows[0][1] == "2026-12-08 12:34:56.123456789");
	REQUIRE(capture.first_rows[0][2] == "infinity");
	REQUIRE(capture.first_rows[0][3] == "1 month 2 days");
	REQUIRE(capture.first_rows[0][4] == "{'n': 42}");
}

TEST_CASE("MySQL backend numeric family keeps signs widths and floating point values", "[mysql_session]") {
	duckdb::DuckDB database(nullptr);
	DuckDbSession session(database);
	Capture capture;
	REQUIRE(session
	            .Execute("SELECT '-128'::TINYINT, 255::UTINYINT, '-32768'::SMALLINT, 65535::USMALLINT, "
	                     "'-2147483648'::INTEGER, 4294967295::UINTEGER, '-9223372036854775808'::BIGINT, "
	                     "'340282366920938463463374607431768211455'::UHUGEINT, 1.5::FLOAT, -2.25::DOUBLE, "
	                     "-0.01::DECIMAL(3,2), NULL::BIGINT",
	                     capture)
	            .ok);
	const std::vector<std::optional<std::string>> expected {"-128",
	                                                        "255",
	                                                        "-32768",
	                                                        "65535",
	                                                        "-2147483648",
	                                                        "4294967295",
	                                                        "-9223372036854775808",
	                                                        "340282366920938463463374607431768211455",
	                                                        "1.5",
	                                                        "-2.25",
	                                                        "-0.01",
	                                                        std::nullopt};
	REQUIRE(capture.first_rows[0] == expected);
	for (size_t col : {1, 3, 5, 7}) {
		REQUIRE((capture.columns[col].flags & 0x20) != 0);
	}
	for (size_t col : {0, 2, 4, 6, 8, 9, 10, 11}) {
		REQUIRE((capture.columns[col].flags & 0x20) == 0);
	}
	REQUIRE(capture.columns[7].type == dbserver::proto::MySqlType::NewDecimal);
	REQUIRE(capture.columns[8].type == dbserver::proto::MySqlType::Float);
	REQUIRE(capture.columns[9].type == dbserver::proto::MySqlType::Double);
	REQUIRE(capture.columns[10].decimals == 2);
}
