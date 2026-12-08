#include "dbserver/server/mysql_server.hpp"
#include "dbserver/engine/duckdb_session.hpp"
#include "dbserver/engine/mysql_type_mapping.hpp"
#include "dbserver/net/Listener.h"
#include "common/proto/MySqlCommand.h"
#include "common/proto/MySqlError.h"
#include "common/proto/MySqlFrames.h"
#include "common/proto/MySqlHandshake.h"
#include "common/proto/MySqlPacket.h"
#include "common/proto/MySqlResultSet.h"
#include "duckdb/main/database.hpp"

#include <atomic>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>

namespace dbserver::server {
namespace {
using Clock = std::chrono::steady_clock;

std::string QuoteIdentifier(const std::string &name) {
	std::string result = "\"";
	for (char byte : name) {
		result += byte;
		if (byte == '"')
			result += '"';
	}
	return result + '"';
}

struct LiveSession {
	LiveSession(net::Socket socket, uint32_t id) : socket(std::move(socket)), id(id) {
	}
	// Serializes generation transitions, cancellation, liveness probes and final socket close.
	std::mutex control;
	net::Socket socket;
	const uint32_t id;
	std::unique_ptr<engine::DuckDbSession> engine;
	std::string user;
	bool authenticated = false;
	bool active = false;
	uint64_t generation = 0;
	Clock::time_point started;
	std::atomic<bool> cancelled {false};
	std::atomic<uint64_t> rows {0};
	std::atomic<bool> done {false};
};

class WireResults final : public engine::ResultConsumer {
public:
	WireResults(LiveSession &live, const ServerOptions &options, uint8_t &sequence, bool eof)
	    : live(live), options(options), sequence(sequence), deprecate_eof(eof) {
	}
	void ThrowIfCancelled() override {
		if (live.cancelled.load())
			throw duckdb::InterruptException();
	}
	uint16_t Status(bool more) {
		return (live.engine->IsAutoCommit() ? proto::kServerStatusAutocommit : 0) |
		       (live.engine->HasActiveTransaction() ? 1 : 0) | (more ? proto::kServerStatusMoreResultsExists : 0);
	}
	void Send(const std::vector<uint8_t> &bytes) {
		if (bytes.size() > options.max_packet_bytes)
			throw proto::FrameError("result packet exceeds max_packet_bytes");
		proto::FrameWriter(live.socket).Write(bytes, sequence);
	}
	void OnResultSetBegin(const std::vector<proto::ColumnDefinition> &columns, bool) override {
		ThrowIfCancelled();
		proto::BuildColumnCountPayload(columns.size(), &payload);
		Send(payload);
		for (const auto &column : columns) {
			proto::BuildColumnDefinitionPayload(column, &payload);
			Send(payload);
		}
		if (!deprecate_eof) {
			proto::BuildEofPayload(0, Status(false), false, &payload);
			Send(payload);
		}
	}
	void OnChunk(const duckdb::DataChunk &chunk) override {
		for (duckdb::idx_t row = 0; row < chunk.size(); ++row) {
			ThrowIfCancelled();
			payload.clear();
			for (duckdb::idx_t col = 0; col < chunk.ColumnCount(); ++col) {
				auto cell = engine::ToMySqlText(chunk.GetValue(col, row));
				if (!cell) {
					payload.push_back(0xfb);
				} else {
					// Use the encoder's own prefix-size rule to bound growth without rejecting valid edge packets.
					if (payload.size() > options.max_packet_bytes ||
					    cell->size() > options.max_packet_bytes - payload.size() ||
					    options.max_packet_bytes - payload.size() - cell->size() < proto::LenencIntSize(cell->size())) {
						throw proto::FrameError("result row exceeds max_packet_bytes");
					}
					proto::AppendLenencString(*cell, &payload);
				}
			}
			Send(payload);
			++live.rows;
		}
	}
	void Complete(bool more) {
		if (!more) {
			std::lock_guard<std::mutex> lock(live.control);
			live.active = false;
		}
	}
	void OnResultSetEnd(bool more) override {
		Complete(more);
		proto::BuildEofPayload(0, Status(more), deprecate_eof, &payload);
		Send(payload);
	}
	void OnCommandOk(uint64_t affected, bool more) override {
		Complete(more);
		proto::BuildOkPayload(affected, 0, Status(more), 0, "", &payload);
		Send(payload);
	}
	void Error(uint16_t code, const std::string &message) {
		const char *state = "HY000";
		switch (code) {
		case 1045:
			state = "28000";
			break;
		case 1049:
		case 1064:
			state = "42000";
			break;
		case 1047:
			state = "08S01";
			break;
		case 1317:
			state = "70100";
			break;
		default:
			break;
		}
		proto::BuildErrorPayload({code, state, message}, true, &payload);
		Send(payload);
	}
	void TextRow(const std::vector<std::optional<std::string>> &row) {
		proto::BuildTextRowPayload(row, &payload);
		Send(payload);
	}

private:
	LiveSession &live;
	const ServerOptions &options;
	uint8_t &sequence;
	bool deprecate_eof;
	std::vector<uint8_t> payload;
};

// This private control grammar consumes a complete command. Ordinary SQL uses the native parser.
std::vector<std::string> ControlTokens(std::string sql) {
	auto end = sql.find_last_not_of(" \t\r\n");
	if (end != std::string::npos && sql[end] == ';')
		sql.erase(end, 1);
	std::istringstream input(sql);
	std::vector<std::string> tokens;
	for (std::string token; input >> token;) {
		for (char &byte : token) {
			if (byte >= 'a' && byte <= 'z')
				byte -= 'a' - 'A';
		}
		tokens.push_back(std::move(token));
	}
	return tokens;
}

uint64_t ParseUnsigned(const std::string &text) {
	uint64_t value = 0;
	auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
	if (parsed.ec != std::errc() || parsed.ptr != text.data() + text.size() || !value)
		throw std::invalid_argument("control target must be a positive integer");
	return value;
}
} // namespace

class MySqlServer::Impl {
public:
	Impl(duckdb::DuckDB &database, ServerOptions options) : database(database), options(std::move(options)) {
		if (!this->options.max_connections || this->options.send_timeout_ms <= 0 ||
		    this->options.max_packet_bytes < 1024)
			throw std::invalid_argument("invalid server connection, timeout or packet limit");
	}
	~Impl() {
		Stop();
	}
	void Start() {
		if (started)
			throw std::logic_error("server can only be started once");
		listener.Start(options.host, options.port);
		started = true;
		stopping.store(false);
		try {
			watcher = std::thread([this] { Watch(); });
			acceptor = std::thread([this] { Accept(); });
		} catch (...) {
			Stop();
			throw;
		}
	}
	void Shutdown(const std::shared_ptr<LiveSession> &live) {
		std::lock_guard<std::mutex> lock(live->control);
		live->cancelled.store(true);
		if (live->engine && live->active)
			live->engine->Interrupt();
		live->socket.Shutdown();
	}
	std::vector<std::shared_ptr<LiveSession>> Sessions() {
		std::lock_guard<std::mutex> lock(registry_mutex);
		std::vector<std::shared_ptr<LiveSession>> copy;
		for (const auto &entry : registry)
			copy.push_back(entry.second);
		return copy;
	}
	void Stop() {
		stopping.store(true);
		listener.Stop();
		wake.notify_all();
		if (acceptor.joinable())
			acceptor.join();
		listener.Close();
		for (const auto &live : Sessions())
			Shutdown(live);
		if (watcher.joinable())
			watcher.join();
		for (auto &worker : workers) {
			if (worker.thread.joinable())
				worker.thread.join();
		}
		workers.clear();
		std::lock_guard<std::mutex> lock(registry_mutex);
		registry.clear();
	}
	std::vector<SessionSnapshot> Snapshots(const std::string &user) {
		std::vector<SessionSnapshot> snapshots;
		for (const auto &live : Sessions()) {
			std::lock_guard<std::mutex> lock(live->control);
			if (!live->authenticated || user != live->user)
				continue;
			SessionSnapshot snapshot;
			snapshot.connection_id = live->id;
			snapshot.generation = live->generation;
			snapshot.active = live->active;
			snapshot.rows_output = live->rows.load();
			if (live->active) {
				snapshot.elapsed_ms =
				    std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - live->started).count();
				snapshot.progress_percent = live->engine->Connection().GetQueryProgress();
			}
			snapshots.push_back(snapshot);
		}
		return snapshots;
	}
	CancelResult Cancel(const std::string &user, uint32_t id, uint64_t generation) {
		std::shared_ptr<LiveSession> live;
		{
			std::lock_guard<std::mutex> lock(registry_mutex);
			auto found = registry.find(id);
			if (found == registry.end())
				return CancelResult::NotFound;
			live = found->second;
		}
		// Generation check and Interrupt share the same lock as Begin/End and owner destruction.
		std::lock_guard<std::mutex> lock(live->control);
		if (!live->authenticated)
			return CancelResult::NotFound;
		if (user != live->user)
			return CancelResult::Unauthorized;
		if (!live->active)
			return CancelResult::NotFound;
		if (generation && generation != live->generation)
			return CancelResult::Stale;
		live->cancelled.store(true);
		live->engine->Interrupt();
		return CancelResult::Cancelled;
	}
	uint16_t Port() const {
		return listener.Port();
	}
	bool Running() const {
		return started && !stopping.load();
	}

private:
	void Watch() {
		while (!stopping.load()) {
			for (const auto &live : Sessions()) {
				std::lock_guard<std::mutex> lock(live->control);
				if (live->active && live->socket.PeerClosed()) {
					live->cancelled.store(true);
					live->engine->Interrupt();
					live->socket.Shutdown();
				}
			}
			std::unique_lock<std::mutex> lock(wake_mutex);
			wake.wait_for(lock, std::chrono::milliseconds(50), [this] { return stopping.load(); });
		}
	}
	void Accept() {
		try {
			while (!stopping.load()) {
				auto socket = listener.Accept();
				if (!socket.Valid())
					break;
				for (auto worker = workers.begin(); worker != workers.end();) {
					if (worker->live->done.load()) {
						worker->thread.join();
						worker = workers.erase(worker);
					} else
						++worker;
				}
				socket.SetTimeouts(30000, options.send_timeout_ms);
				socket.SetNoDelay(true);
				bool full;
				{
					std::lock_guard<std::mutex> lock(registry_mutex);
					full = registry.size() >= options.max_connections ||
					       next_connection > std::numeric_limits<uint32_t>::max();
				}
				if (full) {
					std::vector<uint8_t> payload;
					proto::BuildErrorPayload({1040, "08004", "too many connections"}, true, &payload);
					uint8_t sequence = 0;
					try {
						proto::FrameWriter(socket).Write(payload, sequence);
					} catch (const std::exception &) {
					}
					continue;
				}
				auto live = std::make_shared<LiveSession>(std::move(socket), uint32_t(next_connection++));
				// Allocate bookkeeping before starting a joinable thread, including allocation-failure paths.
				workers.emplace_back();
				workers.back().live = live;
				{
					std::lock_guard<std::mutex> lock(registry_mutex);
					registry.emplace(live->id, live);
				}
				workers.back().thread = std::thread([this, live] { Worker(live); });
			}
		} catch (const std::exception &error) {
			std::cerr << "dbserver accept failed: " << error.what() << '\n';
			stopping.store(true);
			for (const auto &live : Sessions())
				Shutdown(live);
		}
	}
	void Worker(const std::shared_ptr<LiveSession> &live) {
		try {
			Serve(*live);
		} catch (const std::exception &) {
			// Transport/protocol failures are terminal. Release the native result and transaction owners here.
		}
		{
			std::lock_guard<std::mutex> lock(live->control);
			live->active = false;
			live->authenticated = false;
			live->engine.reset();
			live->socket.Close();
		}
		{
			std::lock_guard<std::mutex> lock(registry_mutex);
			registry.erase(live->id);
		}
		live->done.store(true);
	}
	bool Control(LiveSession &live, const std::string &sql, WireResults &output) {
		auto tokens = ControlTokens(sql);
		if (tokens == std::vector<std::string> {"SHOW", "YIHUDB", "PROCESSLIST"}) {
			std::vector<proto::ColumnDefinition> columns;
			for (const char *name :
			     {"ConnectionId", "QueryId", "State", "ElapsedMs", "RowsOutput", "ProgressPercent"}) {
				proto::ColumnDefinition column;
				column.name = name;
				columns.push_back(std::move(column));
			}
			output.OnResultSetBegin(columns, false);
			for (const auto &snapshot : Snapshots(live.user)) {
				output.TextRow({std::to_string(snapshot.connection_id), std::to_string(snapshot.generation),
				                snapshot.active ? "running" : "sleep", std::to_string(snapshot.elapsed_ms),
				                std::to_string(snapshot.rows_output), std::to_string(snapshot.progress_percent)});
			}
			output.OnResultSetEnd(false);
			return true;
		}
		if (tokens.size() >= 2 && tokens[0] == "KILL" && tokens[1] == "QUERY") {
			try {
				if (tokens.size() != 3 && !(tokens.size() == 5 && tokens[3] == "QUERY_ID"))
					throw std::invalid_argument("expected KILL QUERY connection_id [QUERY_ID generation]");
				auto id = ParseUnsigned(tokens[2]);
				if (id > std::numeric_limits<uint32_t>::max())
					throw std::invalid_argument("connection_id exceeds UINT32_MAX");
				auto result = Cancel(live.user, uint32_t(id), tokens.size() == 5 ? ParseUnsigned(tokens[4]) : 0);
				if (result == CancelResult::Cancelled)
					output.OnCommandOk(0, false);
				else
					output.Error(result == CancelResult::Unauthorized ? 1095 : 1094,
					             result == CancelResult::Stale ? "query generation is stale"
					                                           : "target query is not available");
			} catch (const std::invalid_argument &error) {
				output.Error(1064, error.what());
			}
			return true;
		}
		return false;
	}
	void Query(LiveSession &live, const std::string &sql, WireResults &output, bool multiple = true) {
		if (Control(live, sql, output))
			return;
		uint64_t generation;
		{
			std::lock_guard<std::mutex> lock(registry_mutex);
			if (next_generation == std::numeric_limits<uint64_t>::max())
				throw std::runtime_error("query generation exhausted");
			generation = next_generation++;
		}
		{
			std::lock_guard<std::mutex> lock(live.control);
			if (stopping.load()) {
				throw duckdb::InterruptException();
			}
			live.generation = generation;
			live.cancelled.store(false);
			live.rows.store(0);
			live.started = Clock::now();
			live.active = true;
		}
		auto outcome = live.engine->Execute(sql, output, multiple);
		{
			std::lock_guard<std::mutex> lock(live.control);
			live.active = false;
		}
		if (!outcome.ok)
			output.Error(outcome.interrupted ? 1317 : 1105, outcome.error);
	}
	void Serve(LiveSession &live) {
		uint8_t sequence = 0;
		std::vector<uint8_t> payload;
		auto scramble = proto::GenerateScramble();
		proto::BuildHandshakePayload("5.7.0-yihudb-DuckDB", live.id, scramble, &payload);
		proto::FrameWriter(live.socket).Write(payload, sequence);
		// Authentication has its own small bound, before a native connection or large payload body is allocated.
		payload =
		    proto::FrameReader(live.socket, std::min<uint64_t>(options.max_packet_bytes, 64 * 1024)).Read(sequence);
		proto::ClientHandshakeResponse response;
		if (!proto::ParseHandshakeResponse(payload, &response) ||
		    !(response.capabilities & proto::kCapabilityProtocol41))
			throw proto::FrameError("invalid MySQL handshake response");
		bool eof = (response.capabilities & proto::kServerCapabilities & proto::kCapabilityDeprecateEof) != 0;
		WireResults output(live, options, sequence, eof);
		if (response.username != options.user ||
		    (!response.authPlugin.empty() && response.authPlugin != "mysql_native_password") ||
		    !proto::VerifyNativePasswordHash(options.password_hash, scramble, response.authResponse)) {
			output.Error(1045, "access denied");
			return;
		}
		{
			std::lock_guard<std::mutex> lock(live.control);
			live.engine.reset(new engine::DuckDbSession(database));
		}
		engine::DiscardResults ignored;
		if (options.query_timeout_ms) {
			auto result =
			    live.engine->Execute("SET max_execution_time=" + std::to_string(options.query_timeout_ms), ignored);
			if (!result.ok) {
				output.Error(1105, result.error);
				return;
			}
		}
		if (!response.database.empty()) {
			auto result = live.engine->Execute("USE " + QuoteIdentifier(response.database), ignored);
			if (!result.ok) {
				output.Error(1049, result.error);
				return;
			}
		}
		{
			std::lock_guard<std::mutex> lock(live.control);
			live.user = response.username;
			live.authenticated = true;
		}
		output.OnCommandOk(0, false);
		live.socket.SetTimeouts(0, options.send_timeout_ms);
		while (!stopping.load()) {
			sequence = 0;
			payload = proto::FrameReader(live.socket, options.max_packet_bytes).Read(sequence);
			if (payload.empty())
				throw proto::FrameError("empty command packet");
			{
				std::lock_guard<std::mutex> lock(live.control);
				if (stopping.load())
					return;
				live.cancelled.store(false);
			}
			auto command = static_cast<proto::MySqlCommand>(payload[0]);
			std::string body(payload.begin() + 1, payload.end());
			switch (command) {
			case proto::MySqlCommand::Quit:
				return;
			case proto::MySqlCommand::Ping:
				output.OnCommandOk(0, false);
				break;
			case proto::MySqlCommand::InitDb:
				Query(live, "USE " + QuoteIdentifier(body), output);
				break;
			case proto::MySqlCommand::Query:
				Query(live, body, output, (response.capabilities & proto::kCapabilityMultiStatements) != 0);
				break;
			default:
				output.Error(1047, "unsupported MySQL command");
				break;
			}
		}
	}
	struct WorkerThread {
		std::thread thread;
		std::shared_ptr<LiveSession> live;
	};
	duckdb::DuckDB &database;
	ServerOptions options;
	net::Listener listener;
	bool started = false;
	std::atomic<bool> stopping {true};
	uint64_t next_connection = 1;
	uint64_t next_generation = 1;
	std::mutex registry_mutex;
	std::map<uint32_t, std::shared_ptr<LiveSession>> registry;
	std::thread acceptor, watcher;
	std::vector<WorkerThread> workers;
	std::mutex wake_mutex;
	std::condition_variable wake;
};

MySqlServer::MySqlServer(duckdb::DuckDB &database, ServerOptions options)
    : impl(new Impl(database, std::move(options))) {
}
MySqlServer::~MySqlServer() = default;
void MySqlServer::Start() {
	impl->Start();
}
void MySqlServer::Stop() {
	impl->Stop();
}
uint16_t MySqlServer::BoundPort() const {
	return impl->Port();
}
bool MySqlServer::Running() const {
	return impl->Running();
}
std::vector<SessionSnapshot> MySqlServer::Snapshots(const std::string &user) {
	return impl->Snapshots(user);
}
CancelResult MySqlServer::Cancel(const std::string &user, uint32_t id, uint64_t generation) {
	return impl->Cancel(user, id, generation);
}
} // namespace dbserver::server
