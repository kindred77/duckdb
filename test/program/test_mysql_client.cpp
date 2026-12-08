#include "catch.hpp"
#include "dbclient/session/MySqlConnection.h"
#include "dbclient/repl/QueryMonitor.h"
#include "dbserver/server/mysql_server.hpp"
#include "dbserver/net/Listener.h"
#include "duckdb/main/database.hpp"
#include "common/proto/MySqlFrames.h"
#include "common/proto/MySqlHandshake.h"
#include <future>
#include <sstream>

namespace {
struct ClientServer {
	duckdb::DuckDB database {nullptr};
	dbserver::server::MySqlServer server;
	explicit ClientServer(uint64_t timeout = 0) : server(database, Options(timeout)) {
		server.Start();
	}
	static dbserver::server::ServerOptions Options(uint64_t timeout) {
		dbserver::server::ServerOptions options;
		options.port = 0;
		options.password_hash = dbserver::proto::StoredHashForPassword("secret");
		options.query_timeout_ms = timeout;
		return options;
	}
	void Connect(dbclient::session::MySqlConnection &connection) {
		std::string error;
		REQUIRE(connection.Connect("127.0.0.1", server.BoundPort(), "root", "secret", "", &error));
	}
};

struct ClientCapture final : dbclient::session::ResultConsumer {
	size_t begins = 0, ends = 0, commands = 0, batches = 0;
	uint64_t rows = 0;
	size_t max_batch_rows = 0;
	dbclient::session::RowBatchAction action = dbclient::session::RowBatchAction::Continue;
	void OnResultSetBegin(size_t, std::span<const dbserver::proto::ColumnDefinition>) override {
		++begins;
	}
	dbclient::session::RowBatchAction OnRowBatch(size_t, std::span<const dbclient::session::TextRow> batch) override {
		++batches;
		max_batch_rows = std::max(max_batch_rows, batch.size());
		return action;
	}
	void OnResultSetEnd(size_t, const dbclient::session::ResultSetEnd &end) override {
		++ends;
		rows += end.rows;
	}
	void OnCommandOk(size_t, const dbclient::session::CommandOk &) override {
		++commands;
	}
};

template <class BODY>
auto FakeServer(dbserver::net::Listener &listener, BODY body) {
	return std::async(std::launch::async, [&listener, body] {
		using namespace dbserver::proto;
		auto socket = listener.Accept();
		socket.SetTimeouts(5000, 5000);
		uint8_t sequence = 0;
		std::vector<uint8_t> payload;
		BuildHandshakePayload("5.7.0-fixture", 1, "0123456789abcdefghij", &payload);
		FrameWriter(socket).Write(payload, sequence);
		FrameReader(socket, 65536).Read(sequence);
		body(socket, sequence);
	});
}
} // namespace

TEST_CASE("MySQL client streams bounded batches and drains discard before reuse", "[mysql_client]") {
	ClientServer fixture;
	dbclient::session::MySqlConnection connection;
	fixture.Connect(connection);
	ClientCapture all;
	REQUIRE(connection.ExecuteQuery("SELECT * FROM range(5000); SELECT 42", all).ok);
	REQUIRE(all.rows == 5001);
	REQUIRE(all.ends == 2);
	REQUIRE(all.max_batch_rows <= 256);
	ClientCapture discard;
	discard.action = dbclient::session::RowBatchAction::DiscardRemaining;
	REQUIRE(connection.ExecuteQuery("SELECT * FROM range(5000)", discard).ok);
	REQUIRE(discard.batches == 1);
	REQUIRE(discard.rows == 5000);
	ClientCapture next;
	REQUIRE(connection.ExecuteQuery("SELECT 1", next).ok);
}

TEST_CASE("MySQL client abort closes its transport and server errors remain reusable", "[mysql_client]") {
	ClientServer fixture;
	dbclient::session::MySqlConnection connection;
	fixture.Connect(connection);
	ClientCapture capture;
	auto error = connection.ExecuteQuery("SELECT 1; SELECT CAST('bad' AS BIGINT)", capture);
	REQUIRE_FALSE(error.ok);
	REQUIRE(error.error->origin == dbclient::session::QueryError::Origin::Server);
	REQUIRE(error.error->connectionReusable);
	REQUIRE(connection.ExecuteQuery("SELECT 2", capture).ok);
	capture.action = dbclient::session::RowBatchAction::AbortConnection;
	REQUIRE_FALSE(connection.ExecuteQuery("SELECT * FROM range(5000)", capture).ok);
	REQUIRE_FALSE(connection.Connected());
}

TEST_CASE("MySQL client rejects malformed authentication acknowledgement", "[mysql_client]") {
	dbserver::net::Listener listener;
	listener.Start("127.0.0.1", 0);
	auto peer = FakeServer(listener, [](dbserver::net::Socket &socket, uint8_t &sequence) {
		dbserver::proto::FrameWriter(socket).Write(std::vector<uint8_t> {0x42}, sequence);
	});
	dbclient::session::MySqlConnection connection;
	std::string error;
	bool connected = connection.Connect("127.0.0.1", listener.Port(), "root", "secret", "", &error);
	peer.get();
	REQUIRE_FALSE(connected);
	REQUIRE_FALSE(connection.Connected());
}

TEST_CASE("MySQL client accepts a legal extended OK terminator", "[mysql_client]") {
	dbserver::net::Listener listener;
	listener.Start("127.0.0.1", 0);
	auto peer = FakeServer(listener, [](dbserver::net::Socket &socket, uint8_t &sequence) {
		using namespace dbserver::proto;
		std::vector<uint8_t> payload;
		BuildAuthOkPayload(&payload);
		FrameWriter(socket).Write(payload, sequence);
		sequence = 0;
		FrameReader(socket, 65536).Read(sequence);
		BuildColumnCountPayload(1, &payload);
		FrameWriter(socket).Write(payload, sequence);
		ColumnDefinition column;
		column.name = "value";
		BuildColumnDefinitionPayload(column, &payload);
		FrameWriter(socket).Write(payload, sequence);
		BuildTextRowPayload({std::string("value")}, &payload);
		FrameWriter(socket).Write(payload, sequence);
		BuildEofPayload(0, 2, true, &payload);
		payload.insert(payload.end(), 20, 'x');
		FrameWriter(socket).Write(payload, sequence);
	});
	dbclient::session::MySqlConnection connection;
	std::string error;
	REQUIRE(connection.Connect("127.0.0.1", listener.Port(), "root", "secret", "", &error));
	ClientCapture capture;
	auto result = connection.ExecuteQuery("SELECT value", capture);
	peer.get();
	REQUIRE(result.ok);
	REQUIRE(capture.rows == 1);
}

TEST_CASE("MySQL client deadline uses real native query generation and connection remains reusable", "[mysql_client]") {
	// Native deadline is an independent safety bound; TimedOut only records an acknowledged client cancel.
	ClientServer fixture(1000);
	dbclient::session::MySqlConnection connection;
	fixture.Connect(connection);
	dbclient::repl::QueryMonitorOptions options;
	options.host = "127.0.0.1";
	options.port = fixture.server.BoundPort();
	options.user = "root";
	options.password = "secret";
	options.connectionId = connection.ConnectionId();
	options.queryTimeout = std::chrono::milliseconds(30);
	std::ostringstream diagnostics;
	dbclient::repl::QueryMonitor monitor(options, diagnostics);
	monitor.Start();
	ClientCapture capture;
	auto result = connection.ExecuteQuery("SELECT sum(a.i*b.i) FROM range(1000000000) a(i), range(1000) b(i)", capture);
	monitor.Stop();
	REQUIRE_FALSE(result.ok);
	REQUIRE(result.error->code == 1317);
	REQUIRE(monitor.TimedOut());
	REQUIRE(connection.ExecuteQuery("SELECT 3", capture).ok);
	REQUIRE(diagnostics.str().find('\x1b') == std::string::npos);
}

TEST_CASE("MySQL client cancellation flag uses generation and permits next command", "[mysql_client]") {
	ClientServer fixture(1000);
	dbclient::session::MySqlConnection connection;
	fixture.Connect(connection);
	dbclient::repl::QueryMonitorOptions options;
	options.host = connection.PeerHost();
	options.port = fixture.server.BoundPort();
	options.user = "root";
	options.password = "secret";
	options.connectionId = connection.ConnectionId();
	options.cancellationRequested = [] {
		return true;
	};
	std::ostringstream diagnostics;
	dbclient::repl::QueryMonitor monitor(options, diagnostics);
	monitor.Start();
	ClientCapture capture;
	auto result = connection.ExecuteQuery("SELECT sum(a.i*b.i) FROM range(1000000000) a(i), range(1000) b(i)", capture);
	monitor.Stop();
	REQUIRE_FALSE(result.ok);
	REQUIRE(result.error->code == 1317);
	REQUIRE_FALSE(monitor.TimedOut());
	REQUIRE(monitor.QueryId() > 0);
	REQUIRE(diagnostics.str().find("Cancel requested for query") != std::string::npos);
	REQUIRE(connection.ExecuteQuery("SELECT 4", capture).ok);
}
