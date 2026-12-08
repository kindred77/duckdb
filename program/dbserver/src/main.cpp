#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include "dbserver/server/mysql_server.hpp"
#include "duckdb/main/database.hpp"
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>

namespace {
std::atomic<bool> stop_requested {false};
static_assert(std::atomic<bool>::is_always_lock_free, "signal flag must be lock free");

void SignalStop(int) {
	stop_requested.store(true, std::memory_order_relaxed);
}
#ifdef _WIN32
BOOL WINAPI ConsoleStop(DWORD event) {
	if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) {
		return FALSE;
	}
	stop_requested.store(true, std::memory_order_relaxed);
	return TRUE;
}
#endif

uint64_t Number(const std::string &text, uint64_t minimum, uint64_t maximum, const char *name) {
	uint64_t result = 0;
	auto parsed = std::from_chars(text.data(), text.data() + text.size(), result);
	if (parsed.ec != std::errc() || parsed.ptr != text.data() + text.size() || result < minimum || result > maximum) {
		throw std::invalid_argument(std::string(name) + " is out of range");
	}
	return result;
}

std::array<uint8_t, 20> PasswordHash(const std::string &text) {
	if (text.size() != 40) {
		throw std::invalid_argument("password hash must contain 40 hexadecimal characters");
	}
	std::array<uint8_t, 20> result;
	for (size_t index = 0; index < result.size(); ++index) {
		unsigned byte = 0;
		auto parsed = std::from_chars(text.data() + index * 2, text.data() + index * 2 + 2, byte, 16);
		if (parsed.ec != std::errc() || parsed.ptr != text.data() + index * 2 + 2) {
			throw std::invalid_argument("password hash must contain 40 hexadecimal characters");
		}
		result[index] = uint8_t(byte);
	}
	return result;
}

void Help() {
	std::cout << "dbserver: native DuckDB SQL over the MySQL text protocol\n"
	             "usage: dbserver [--host IPv4] [--port 0..65535] [--max-connections N]\n"
	             "                [--database FILE | --data-dir DIR] [--user USER]\n"
	             "                [--password VALUE | --password-hash HEX40] [--protocol mysql]\n"
	             "                [--query-timeout-ms N] [--send-timeout-ms N] [--max-packet-bytes N]\n"
	             "Defaults: 127.0.0.1:21108, 32 connections, data/yihudb.duckdb, root, empty password.\n"
	             "Use --database :memory: for a temporary database; Ctrl+C stops the server.\n";
}

struct Options {
	dbserver::server::ServerOptions server;
	std::string database;
	std::string data_dir = "data";
	bool database_given = false;
	bool directory_given = false;
	bool password_given = false;
	bool hash_given = false;
};

Options Parse(const std::vector<std::string> &arguments) {
	Options options;
	for (size_t index = 1; index < arguments.size(); ++index) {
		const auto &argument = arguments[index];
		auto value = [&]() -> const std::string & {
			if (++index >= arguments.size())
				throw std::invalid_argument("option requires a value");
			return arguments[index];
		};
		if (argument == "--host")
			options.server.host = value();
		else if (argument == "--port")
			options.server.port = uint16_t(Number(value(), 0, 65535, "port"));
		else if (argument == "--max-connections")
			options.server.max_connections = size_t(Number(value(), 1, 4096, "connection limit"));
		else if (argument == "--query-timeout-ms")
			options.server.query_timeout_ms = Number(value(), 0, std::numeric_limits<int32_t>::max(), "query timeout");
		else if (argument == "--send-timeout-ms")
			options.server.send_timeout_ms =
			    int(Number(value(), 1, std::numeric_limits<int32_t>::max(), "send timeout"));
		else if (argument == "--max-packet-bytes")
			options.server.max_packet_bytes = Number(value(), 1024, 1024ULL * 1024 * 1024, "packet limit");
		else if (argument == "--user")
			options.server.user = value();
		else if (argument == "--password") {
			options.password_given = true;
			options.server.password_hash = dbserver::proto::StoredHashForPassword(value());
		} else if (argument == "--password-hash") {
			options.hash_given = true;
			options.server.password_hash = PasswordHash(value());
		} else if (argument == "--database") {
			options.database_given = true;
			options.database = value();
		} else if (argument == "--data-dir") {
			options.directory_given = true;
			options.data_dir = value();
		} else if (argument == "--protocol") {
			if (value() != "mysql")
				throw std::invalid_argument("supported protocol: mysql");
		} else
			throw std::invalid_argument("unknown option; use --help");
	}
	if (options.password_given && options.hash_given)
		throw std::invalid_argument("choose password or password hash");
	if (options.database_given && options.directory_given)
		throw std::invalid_argument("choose database or data directory");
	if (options.server.user.empty() || (options.database_given ? options.database.empty() : options.data_dir.empty()))
		throw std::invalid_argument("user and database location must not be empty");
	return options;
}

int Run(const std::vector<std::string> &arguments) {
	if (arguments.size() == 2 && (arguments[1] == "--help" || arguments[1] == "-h")) {
		Help();
		return 0;
	}
	Options options;
	try {
		options = Parse(arguments);
	} catch (const std::invalid_argument &error) {
		std::cerr << "dbserver: " << error.what() << '\n';
		return 2;
	}
	try {
		if (!options.database_given) {
			auto directory = std::filesystem::u8path(options.data_dir);
			std::filesystem::create_directories(directory);
			auto file = (directory / "yihudb.duckdb").u8string();
			options.database.assign(reinterpret_cast<const char *>(file.data()), file.size());
		}
#ifdef _WIN32
		if (!SetConsoleCtrlHandler(ConsoleStop, TRUE)) {
			throw std::runtime_error("cannot install console stop handler");
		}
#endif
		std::signal(SIGINT, SignalStop);
		std::signal(SIGTERM, SignalStop);
		duckdb::DuckDB database(options.database == ":memory:" ? nullptr : options.database.c_str());
		dbserver::server::MySqlServer server(database, options.server);
		server.Start();
		std::cerr << "dbserver listening on " << options.server.host << ':' << server.BoundPort() << '\n';
		while (!stop_requested.load(std::memory_order_relaxed) && server.Running()) {
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
		bool requested = stop_requested.load(std::memory_order_relaxed);
		server.Stop();
		return requested ? 0 : 1;
	} catch (const std::exception &error) {
		std::cerr << "dbserver: " << error.what() << '\n';
		return 1;
	}
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
	std::vector<std::string> arguments;
	for (int index = 0; index < argc; ++index) {
		int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, argv[index], -1, nullptr, 0, nullptr, nullptr);
		if (count <= 0)
			return 2;
		std::string value(size_t(count), '\0');
		if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, argv[index], -1, value.data(), count, nullptr, nullptr))
			return 2;
		value.pop_back();
		arguments.push_back(std::move(value));
	}
	return Run(arguments);
}
#else
int main(int argc, char **argv) {
	return Run(std::vector<std::string>(argv, argv + argc));
}
#endif
