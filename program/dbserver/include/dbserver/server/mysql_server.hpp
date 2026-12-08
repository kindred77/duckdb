#pragma once

#include "common/proto/MySqlAuth.h"
#include <memory>
#include <vector>

namespace duckdb {
class DuckDB;
}
namespace dbserver::server {
struct ServerOptions {
	std::string host = "127.0.0.1";
	uint16_t port = 21108;
	size_t max_connections = 32;
	std::string user = "root";
	std::array<uint8_t, 20> password_hash = proto::StoredHashForPassword("");
	uint64_t query_timeout_ms = 0;
	int send_timeout_ms = 5000;
	uint64_t max_packet_bytes = 64 * 1024 * 1024;
};
struct SessionSnapshot {
	uint32_t connection_id = 0;
	uint64_t generation = 0;
	bool active = false;
	uint64_t rows_output = 0;
	uint64_t elapsed_ms = 0;
	double progress_percent = -1;
};
enum class CancelResult { Cancelled, NotFound, Stale, Unauthorized };

// One instance is started once. Stop interrupts active work, shuts down sockets and joins all owned threads.
class MySqlServer {
public:
	MySqlServer(duckdb::DuckDB &database, ServerOptions options);
	~MySqlServer();
	MySqlServer(const MySqlServer &) = delete;
	MySqlServer &operator=(const MySqlServer &) = delete;
	void Start();
	void Stop();
	uint16_t BoundPort() const;
	bool Running() const;
	std::vector<SessionSnapshot> Snapshots(const std::string &user);
	CancelResult Cancel(const std::string &user, uint32_t connection_id, uint64_t expected_generation = 0);

private:
	class Impl;
	std::unique_ptr<Impl> impl;
};
} // namespace dbserver::server
