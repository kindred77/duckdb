#include "catch.hpp"
#include "dbserver/server/mysql_server.hpp"
#include "duckdb/main/database.hpp"
#include "wire_client.hpp"
#include <chrono>
#include <future>
#include <thread>

using namespace dbserver::server;
using mysql_test::WireClient;

namespace {
struct Fixture {
	duckdb::DuckDB database {nullptr};
	MySqlServer server;
	explicit Fixture(uint64_t timeout_ms = 0, uint64_t packet_bytes = 64 * 1024 * 1024)
	    : server(database, Options(timeout_ms, packet_bytes)) {
		server.Start();
		REQUIRE(server.BoundPort() > 0);
	}
	static ServerOptions Options(uint64_t timeout_ms, uint64_t packet_bytes = 64 * 1024 * 1024) {
		ServerOptions options;
		options.port = 0;
		options.password_hash = dbserver::proto::StoredHashForPassword("secret");
		options.query_timeout_ms = timeout_ms;
		options.max_packet_bytes = packet_bytes;
		options.send_timeout_ms = 1000;
		return options;
	}
};

SessionSnapshot WaitActive(MySqlServer &server, uint32_t id) {
	auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	while (std::chrono::steady_clock::now() < deadline) {
		for (const auto &snapshot : server.Snapshots("root")) {
			if (snapshot.connection_id == id && snapshot.active) {
				return snapshot;
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	throw std::runtime_error("query did not become active");
}
const char *LONG_QUERY = "SELECT sum(a.i * b.i) FROM range(1000000000) a(i), range(1000) b(i)";
} // namespace

TEST_CASE("MySQL server authenticates and supports both EOF negotiations", "[mysql_server]") {
	Fixture fixture;
	WireClient bad;
	REQUIRE_FALSE(bad.Connect(fixture.server.BoundPort(), "wrong"));
	REQUIRE(bad.auth_error.code == 1045);
	REQUIRE(bad.auth_error.sqlState == "28000");
	for (bool eof : {false, true}) {
		WireClient client;
		REQUIRE(client.Connect(fixture.server.BoundPort(), "secret", eof));
		auto replies = client.Query("SELECT 42, NULL, ''");
		REQUIRE(replies.size() == 1);
		REQUIRE(replies[0].error == 0);
		REQUIRE(replies[0].rows[0][0] == "42");
		REQUIRE_FALSE(replies[0].rows[0][1]);
		REQUIRE(replies[0].rows[0][2] == "");
		client.Send(0x0e);
		REQUIRE(client.ReadReplies()[0].error == 0);
	}
}

TEST_CASE("MySQL server uses native schema and persistent autocommit mode", "[mysql_server]") {
	Fixture fixture;
	WireClient client, other;
	REQUIRE(client.Connect(fixture.server.BoundPort()));
	REQUIRE(other.Connect(fixture.server.BoundPort()));
	REQUIRE(client.Query("CREATE SCHEMA work; CREATE TABLE work.t(i INTEGER)").back().error == 0);
	client.Send(2, "work");
	REQUIRE(client.ReadReplies()[0].error == 0);
	REQUIRE(client.Query("SELECT current_schema()")[0].rows[0][0] == "work");
	REQUIRE(other.Query("SELECT current_schema()")[0].rows[0][0] == "main");
	REQUIRE(client.Query("SET autocommit=0; INSERT INTO t VALUES (1)").back().error == 0);
	REQUIRE(other.Query("SELECT count(*) FROM work.t")[0].rows[0][0] == "0");
	REQUIRE(client.Query("COMMIT")[0].error == 0);
	REQUIRE(other.Query("SELECT count(*) FROM work.t")[0].rows[0][0] == "1");
	REQUIRE(client.Query("INSERT INTO t VALUES (2)")[0].error == 0);
	REQUIRE(other.Query("SELECT count(*) FROM work.t")[0].rows[0][0] == "1");
	REQUIRE(client.Query("ROLLBACK; SET autocommit=1").back().error == 0);
	REQUIRE(client.Query("SET definitely_unknown_setting=1")[0].error != 0);
	REQUIRE(client.Query("SELECT DATABASE()")[0].error == 0);
	REQUIRE(client.Query("SELECT DATABASE()")[0].rows[0][0] == "work");
}

TEST_CASE("MySQL server handles multiple results and later error then reuses session", "[mysql_server]") {
	Fixture fixture;
	WireClient client;
	REQUIRE(client.Connect(fixture.server.BoundPort()));
	auto replies = client.Query("SELECT 1; SELECT 2; SELECT CAST('bad' AS INTEGER)");
	REQUIRE(replies.size() == 3);
	REQUIRE(replies[0].rows[0][0] == "1");
	REQUIRE(replies[1].rows[0][0] == "2");
	REQUIRE(replies[2].error != 0);
	REQUIRE(client.Query("SELECT 3")[0].rows[0][0] == "3");
}

TEST_CASE("MySQL server cancellation validates owner and query generation", "[mysql_server]") {
	Fixture fixture;
	WireClient query, control;
	REQUIRE(query.Connect(fixture.server.BoundPort()));
	REQUIRE(control.Connect(fixture.server.BoundPort()));
	query.Send(3, LONG_QUERY);
	auto first = WaitActive(fixture.server, query.connection_id);
	REQUIRE(fixture.server.Cancel("someone_else", query.connection_id, first.generation) == CancelResult::Unauthorized);
	REQUIRE(control
	            .Query("KILL QUERY " + std::to_string(query.connection_id) + " QUERY_ID " +
	                   std::to_string(first.generation))[0]
	            .error == 0);
	REQUIRE(query.ReadReplies().back().error == 1317);
	REQUIRE(query.Query("SELECT 7")[0].rows[0][0] == "7");
	query.Send(3, LONG_QUERY);
	auto next = WaitActive(fixture.server, query.connection_id);
	REQUIRE(next.generation != first.generation);
	REQUIRE(fixture.server.Cancel("root", query.connection_id, first.generation) == CancelResult::Stale);
	REQUIRE(fixture.server.Cancel("root", query.connection_id, next.generation) == CancelResult::Cancelled);
	REQUIRE(query.ReadReplies().back().error == 1317);
	REQUIRE(query.Query("SELECT 8")[0].rows[0][0] == "8");
}

TEST_CASE("MySQL server deadline interrupts native work and keeps connection reusable", "[mysql_server]") {
	Fixture fixture(30);
	WireClient client;
	REQUIRE(client.Connect(fixture.server.BoundPort()));
	REQUIRE(client.Query(LONG_QUERY).back().error == 1317);
	REQUIRE(client.Query("SELECT 9")[0].rows[0][0] == "9");
}

TEST_CASE("MySQL server disconnect rolls back transaction and releases active query", "[mysql_server]") {
	Fixture fixture;
	WireClient client, other;
	REQUIRE(client.Connect(fixture.server.BoundPort()));
	REQUIRE(other.Connect(fixture.server.BoundPort()));
	REQUIRE(client.Query("CREATE TABLE t(i INTEGER); BEGIN; INSERT INTO t VALUES (1)").back().error == 0);
	client.Send(3, LONG_QUERY);
	WaitActive(fixture.server, client.connection_id);
	client.socket.Close();
	auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	bool removed = false;
	while (std::chrono::steady_clock::now() < deadline) {
		removed = true;
		for (const auto &snapshot : fixture.server.Snapshots("root")) {
			if (snapshot.connection_id == client.connection_id) {
				removed = false;
			}
		}
		if (removed) {
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(removed);
	REQUIRE(other.Query("SELECT count(*) FROM t")[0].rows[0][0] == "0");
}

TEST_CASE("MySQL server slow reader does not block another session and stop joins workers", "[mysql_server]") {
	Fixture fixture;
	WireClient slow, other;
	REQUIRE(slow.Connect(fixture.server.BoundPort()));
	REQUIRE(other.Connect(fixture.server.BoundPort()));
	slow.Send(3, "SELECT repeat('x', 4096) FROM range(1000000)");
	WaitActive(fixture.server, slow.connection_id);
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	REQUIRE(other.Query("SELECT 10")[0].rows[0][0] == "10");
	fixture.server.Stop();
	REQUIRE(fixture.server.Snapshots("root").empty());
}

TEST_CASE("MySQL server honors negotiated statement capabilities and actual status flags", "[mysql_server]") {
	Fixture fixture;
	WireClient client;
	REQUIRE(client.Connect(fixture.server.BoundPort(), "secret", true, "", false));
	REQUIRE((client.server_capabilities & 0x800) == 0); // TLS is not implemented or advertised.
	REQUIRE((client.server_capabilities & dbserver::proto::kCapabilityFoundRows) == 0);
	REQUIRE(client.Query("CREATE TABLE not_created(i INTEGER); SELECT 1")[0].error != 0);
	REQUIRE(client.Query("SELECT * FROM not_created")[0].error != 0);
	REQUIRE(client.Query("SELECT 1")[0].status == 2);
	REQUIRE(client.Query("BEGIN")[0].status == 3);
	REQUIRE(client.Query("ROLLBACK")[0].status == 2);
	REQUIRE(client.Query("SET autocommit=0")[0].status == 1);
	REQUIRE(client.Query("COMMIT")[0].status == 0);
	REQUIRE(client.Query("SELECT 2")[0].status == 1);
	REQUIRE(client.Query("SET autocommit=1")[0].status == 2);
	REQUIRE(client.Query("SET autocommit=2")[0].error != 0);
	REQUIRE(client.Query("SELECT 3")[0].status == 2);
}

TEST_CASE("MySQL server exposes actual progress and requires rollback of invalid native transaction",
          "[mysql_server]") {
	Fixture fixture;
	WireClient client, control;
	REQUIRE(client.Connect(fixture.server.BoundPort()));
	REQUIRE(control.Connect(fixture.server.BoundPort()));
	REQUIRE(client.Query("CREATE TABLE bad(i VARCHAR); INSERT INTO bad VALUES ('bad')").back().error == 0);
	client.Send(3, LONG_QUERY);
	auto active = WaitActive(fixture.server, client.connection_id);
	auto list = control.Query("SHOW YIHUDB PROCESSLIST");
	REQUIRE(list[0].columns.size() == 6);
	REQUIRE(list[0].columns[5].name == "ProgressPercent");
	REQUIRE(fixture.server.Snapshots("someone_else").empty());
	REQUIRE(fixture.server.Cancel("root", client.connection_id, active.generation) == CancelResult::Cancelled);
	REQUIRE(client.ReadReplies().back().error == 1317);
	REQUIRE(client.Query("SHOW YIHUDB PROCESSLIST")[0].error == 0);
	REQUIRE(client.Query("BEGIN; SELECT CAST(i AS INTEGER) FROM bad").back().error != 0);
	REQUIRE(client.Query("SELECT 1")[0].error != 0);
	REQUIRE(client.Query("ROLLBACK")[0].error == 0);
	REQUIRE(client.Query("SELECT 1")[0].rows[0][0] == "1");
}

TEST_CASE("MySQL server stop releases its listening port", "[mysql_server]") {
	Fixture fixture;
	auto port = fixture.server.BoundPort();
	fixture.server.Stop();
	REQUIRE_THROWS(dbserver::net::ConnectTcp("127.0.0.1", port, 200));
}

TEST_CASE("MySQL server rejects a second listener on the same endpoint", "[mysql_server]") {
	Fixture fixture;
	auto options = Fixture::Options(0);
	options.port = fixture.server.BoundPort();
	MySqlServer second(fixture.database, options);
	REQUIRE_THROWS(second.Start());
}

TEST_CASE("MySQL server accepts a row exactly at its logical packet limit", "[mysql_server]") {
	Fixture fixture(0, 1024);
	WireClient client;
	REQUIRE(client.Connect(fixture.server.BoundPort()));
	auto replies = client.Query("SELECT repeat('x', 1021)");
	REQUIRE(replies[0].error == 0);
	REQUIRE(replies[0].rows[0][0]->size() == 1021);
	REQUIRE(client.Query("SELECT repeat('x', 1022)")[0].error != 0);
	REQUIRE(client.Query("SELECT 1")[0].rows[0][0] == "1");
}

TEST_CASE("MySQL server bounds unauthenticated payloads before allocating their body", "[mysql_server]") {
	Fixture fixture;
	auto socket = dbserver::net::ConnectTcp("127.0.0.1", fixture.server.BoundPort(), 1000);
	socket.SetTimeouts(400, 1000);
	uint8_t sequence = 0;
	dbserver::proto::FrameReader(socket, 65536).Read(sequence);
	uint8_t header[] = {0xff, 0xff, 0xff, 1};
	socket.WriteAll(header, sizeof(header));
	bool closed = false;
	try {
		char byte;
		closed = socket.Read(&byte, 1) == 0;
	} catch (const std::system_error &error) {
		closed = error.code() != std::make_error_code(std::errc::timed_out);
	}
	REQUIRE(closed);
}

TEST_CASE("MySQL server connection limit releases admission after disconnect", "[mysql_server]") {
	duckdb::DuckDB database(nullptr);
	auto options = Fixture::Options(0);
	options.max_connections = 1;
	MySqlServer server(database, options);
	server.Start();
	WireClient first, rejected;
	REQUIRE(first.Connect(server.BoundPort()));
	REQUIRE_FALSE(rejected.Connect(server.BoundPort()));
	first.socket.Close();
	auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
	while (!server.Snapshots("root").empty() && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	WireClient next;
	REQUIRE(next.Connect(server.BoundPort()));
	REQUIRE(next.Query("SELECT 11")[0].rows[0][0] == "11");
}
