#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <vector>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#include "dbclient/repl/ResultPrinter.h"
#include "dbclient/repl/TerminalStyle.h"
#include "dbclient/repl/LineEditor.h"
#include "dbclient/repl/QueryMonitor.h"
#include "dbclient/repl/SqlStatementAccumulator.h"
#include "dbclient/session/MySqlConnection.h"

#include <indicators/terminal_size.hpp>

namespace {

static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> g_queryInterruptRequested {false};

#ifdef _WIN32
BOOL WINAPI HandleQueryConsoleControl(DWORD controlType) {
	if (controlType != CTRL_C_EVENT) {
		return FALSE;
	}
	g_queryInterruptRequested.store(true);
	return TRUE;
}
#else
void HandleQueryInterrupt(int) {
	g_queryInterruptRequested.store(true);
}
#endif

class QueryInterruptScope {
public:
	explicit QueryInterruptScope(bool enabled) : enabled_(enabled) {
		if (!enabled_)
			return;
		g_queryInterruptRequested.store(false);
#ifdef _WIN32
		enabled_ = SetConsoleCtrlHandler(HandleQueryConsoleControl, TRUE) != 0;
#else
		previous_ = std::signal(SIGINT, HandleQueryInterrupt);
		enabled_ = previous_ != SIG_ERR;
#endif
	}

	~QueryInterruptScope() {
		if (!enabled_)
			return;
#ifdef _WIN32
		SetConsoleCtrlHandler(HandleQueryConsoleControl, FALSE);
#else
		std::signal(SIGINT, previous_);
#endif
		g_queryInterruptRequested.store(false);
	}

	QueryInterruptScope(const QueryInterruptScope &) = delete;
	QueryInterruptScope &operator=(const QueryInterruptScope &) = delete;

private:
	bool enabled_;
#ifndef _WIN32
	using SignalHandler = void (*)(int);
	SignalHandler previous_ = SIG_DFL;
#endif
};

class MonitoredConsumer final : public dbclient::session::ResultConsumer {
public:
	MonitoredConsumer(dbclient::session::ResultConsumer &delegate, dbclient::repl::QueryMonitor *monitor)
	    : delegate_(delegate), monitor_(monitor) {
	}

	void OnResultSetBegin(size_t index, std::span<const dbserver::proto::ColumnDefinition> columns) override {
		delegate_.OnResultSetBegin(index, columns);
	}

	dbclient::session::RowBatchAction OnRowBatch(size_t index,
	                                             std::span<const dbclient::session::TextRow> rows) override {
		monitor_->Silence();
		return delegate_.OnRowBatch(index, rows);
	}

	void OnResultSetEnd(size_t index, const dbclient::session::ResultSetEnd &end) override {
		monitor_->Silence();
		delegate_.OnResultSetEnd(index, end);
	}

	void OnCommandOk(size_t index, const dbclient::session::CommandOk &ok) override {
		monitor_->Silence();
		delegate_.OnCommandOk(index, ok);
	}

private:
	dbclient::session::ResultConsumer &delegate_;
	dbclient::repl::QueryMonitor *monitor_;
};

struct Options {
	std::string host = "127.0.0.1";
	uint16_t port = 21108;
	std::string user = "root";
	std::string password;
	std::string database;
	std::string command;
	std::string inputFile;
	dbclient::repl::PrinterOptions printer;
	bool formatExplicit = false;
	bool promptPassword = false;
	bool commandSet = false;
	bool inputFileSet = false;
	dbclient::repl::ColorMode color = dbclient::repl::ColorMode::Auto;
	std::chrono::milliseconds queryTimeout {0};
};

enum class ExitCode : int {
	Success = 0,
	Connection = 1,
	Usage = 2,
	Server = 3,
	Protocol = 4,
	LocalOutput = 5,
};

bool IsTerminal(int descriptor) {
#ifdef _WIN32
	return ::_isatty(descriptor) != 0;
#else
	return ::isatty(descriptor) != 0;
#endif
}

void ConfigureTerminalEncoding() {
#ifdef _WIN32
	if (IsTerminal(0))
		SetConsoleCP(CP_UTF8);
	if (IsTerminal(1) || IsTerminal(2))
		SetConsoleOutputCP(CP_UTF8);
#endif
}

void PrintUsage() {
	std::cout << "usage: dbclient [connection options] [-c sql | -f file]\n"
	          << "  -h, --host HOST          server host (default 127.0.0.1)\n"
	          << "  -P, --port PORT          server port (default 21108)\n"
	          << "  -u, --user USER          user (default root)\n"
	          << "  -p[PASSWORD]             password; omit PASSWORD to prompt\n"
	          << "      --password PASSWORD  password (visible to process listing)\n"
	          << "  -D, --database DATABASE  initial database\n"
	          << "  -c, --command SQL        execute SQL and exit\n"
	          << "  -f, --file PATH          execute SQL file and exit\n"
	          << "      --query-timeout-ms N cancel a query after N ms (0 disables)\n"
	          << "      --format FORMAT      table, tsv or csv\n"
	          << "      --color MODE         auto, always or never (terminal output only)\n"
	          << "      --headers on|off     print column names\n";
}

bool ParseArgs(int argc, char **argv, Options *options, std::string *error) {
	for (int i = 1; i < argc; ++i) {
		const std::string arg = argv[i];
		const auto next = [&](std::string *value) {
			if (i + 1 >= argc) {
				*error = "missing value for " + arg;
				return false;
			}
			*value = argv[++i];
			return true;
		};
		std::string value;
		if (arg == "-h" || arg == "--host") {
			if (!next(&options->host))
				return false;
		} else if (arg == "-P" || arg == "--port") {
			if (!next(&value))
				return false;
			unsigned port = 0;
			auto parsed = std::from_chars(value.data(), value.data() + value.size(), port);
			if (parsed.ec != std::errc {} || parsed.ptr != value.data() + value.size() || port == 0 ||
			    port > std::numeric_limits<uint16_t>::max()) {
				*error = "port must be between 1 and 65535";
				return false;
			}
			options->port = static_cast<uint16_t>(port);
		} else if (arg == "-u" || arg == "--user") {
			if (!next(&options->user))
				return false;
		} else if (arg == "-p") {
			if (i + 1 < argc && argv[i + 1][0] != '-') {
				options->password = argv[++i];
			} else {
				options->promptPassword = true;
			}
		} else if (arg.starts_with("-p") && arg.size() > 2) {
			options->password = arg.substr(2);
		} else if (arg == "--password") {
			if (!next(&options->password))
				return false;
		} else if (arg == "-D" || arg == "--database") {
			if (!next(&options->database))
				return false;
		} else if (arg == "-c" || arg == "--command") {
			if (!next(&options->command))
				return false;
			options->commandSet = true;
		} else if (arg == "-f" || arg == "--file") {
			if (!next(&options->inputFile))
				return false;
			options->inputFileSet = true;
		} else if (arg == "--query-timeout-ms") {
			if (!next(&value))
				return false;
			uint64_t milliseconds = 0;
			const auto parsed = std::from_chars(value.data(), value.data() + value.size(), milliseconds);
			if (value.empty() || parsed.ec != std::errc {} || parsed.ptr != value.data() + value.size() ||
			    milliseconds > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
				*error = "--query-timeout-ms expects a non-negative integer";
				return false;
			}
			options->queryTimeout = std::chrono::milliseconds(static_cast<int64_t>(milliseconds));
		} else if (arg == "--color") {
			if (!next(&value))
				return false;
			if (!dbclient::repl::ParseColorMode(value, &options->color)) {
				*error = "--color expects auto, always or never";
				return false;
			}
		} else if (arg == "--format") {
			if (!next(&value))
				return false;
			if (!dbclient::repl::ParseOutputFormat(value, &options->printer.format)) {
				*error = "unknown output format: " + value;
				return false;
			}
			options->formatExplicit = true;
		} else if (arg == "--headers") {
			if (!next(&value))
				return false;
			if (value != "on" && value != "off") {
				*error = "--headers expects on or off";
				return false;
			}
			options->printer.headers = value == "on";
		} else if (arg == "--version") {
			std::cout << "dbclient (yihudb) 0.2.0\n";
			std::exit(static_cast<int>(ExitCode::Success));
		} else if (arg == "--help") {
			PrintUsage();
			std::exit(static_cast<int>(ExitCode::Success));
		} else {
			*error = "unknown argument: " + arg;
			return false;
		}
	}
	if (options->commandSet && options->inputFileSet) {
		*error = "-c and -f are mutually exclusive";
		return false;
	}
	return true;
}

// Read authoritative session state only after command-level OKs. A bounded
// consumer keeps prompt metadata out of result formatting and history.
bool RefreshDatabase(dbclient::session::MySqlConnection &connection, std::string *database) {
	class Consumer final : public dbclient::session::ResultConsumer {
	public:
		void OnResultSetBegin(size_t, std::span<const dbserver::proto::ColumnDefinition>) override {
		}
		dbclient::session::RowBatchAction OnRowBatch(size_t,
		                                             std::span<const dbclient::session::TextRow> rows) override {
			if (rows.size() != 1 || rows[0].size() != 1 || seen)
				return dbclient::session::RowBatchAction::AbortConnection;
			value = rows[0][0].value_or("");
			seen = true;
			return dbclient::session::RowBatchAction::Continue;
		}
		void OnResultSetEnd(size_t, const dbclient::session::ResultSetEnd &) override {
		}
		void OnCommandOk(size_t, const dbclient::session::CommandOk &) override {
		}
		std::string value;
		bool seen = false;
	} consumer;
	const auto outcome = connection.ExecuteQuery("SELECT current_database() || '.' || current_schema()", consumer);
	if (!outcome.ok || !consumer.seen) {
		// Do not display a stale database after a successful schema change.
		connection.Quit();
		return false;
	}
	*database = std::move(consumer.value);
	return true;
}

int ExecuteSql(dbclient::session::MySqlConnection *connection, const std::string &sql,
               const dbclient::repl::PrinterOptions &printerOptions,
               const dbclient::repl::QueryMonitorOptions *monitorOptions, std::string *database = nullptr) {
	QueryInterruptScope interruptScope(monitorOptions != nullptr);
	auto effectivePrinterOptions = printerOptions;
	if (effectivePrinterOptions.format == dbclient::repl::OutputFormat::Table && IsTerminal(1)) {
		effectivePrinterOptions.tableDisplayWidth = indicators::terminal_width(std::cout);
	}
	dbclient::repl::ResultPrinter printer(std::cout, std::cerr, effectivePrinterOptions);
	std::unique_ptr<dbclient::repl::QueryMonitor> monitor;
	std::unique_ptr<MonitoredConsumer> monitored;
	dbclient::session::ResultConsumer *consumer = &printer;
	if (monitorOptions != nullptr) {
		auto effectiveMonitorOptions = *monitorOptions;
		effectiveMonitorOptions.cancellationRequested = [] {
			return g_queryInterruptRequested.load();
		};
		monitor = std::make_unique<dbclient::repl::QueryMonitor>(std::move(effectiveMonitorOptions), std::cerr);
		monitor->Start();
		monitored = std::make_unique<MonitoredConsumer>(printer, monitor.get());
		consumer = monitored.get();
	}
	const auto outcome = connection->ExecuteQuery(sql, *consumer);
	if (monitor) {
		monitor->Stop();
		dbclient::repl::ScopedTextStyle summary(std::cerr, printerOptions.colorDiagnostics,
		                                        dbclient::repl::TextRole::Summary);
		std::cerr << "Query";
		if (monitor->QueryId() != 0) {
			std::cerr << ' ' << monitor->QueryId();
		}
		std::cerr << (outcome.ok ? " completed in " : " failed after ")
		          << dbclient::repl::FormatElapsed(monitor->Elapsed()) << '\n';
		if (monitor->TimedOut()) {
			dbclient::repl::ScopedTextStyle warning(std::cerr, printerOptions.colorDiagnostics,
			                                        dbclient::repl::TextRole::Warning);
			std::cerr << "Query exceeded client timeout of " << monitorOptions->queryTimeout.count() << " ms\n";
		}
	}
	if (outcome.ok) {
		if (database && printer.SawCommandOk() && !RefreshDatabase(*connection, database)) {
			std::cerr << "cannot refresh current database\n";
			return static_cast<int>(ExitCode::Protocol);
		}
		return static_cast<int>(ExitCode::Success);
	}
	const auto &error = *outcome.error;
	{
		dbclient::repl::ScopedTextStyle style(std::cerr, printerOptions.colorDiagnostics,
		                                      dbclient::repl::TextRole::Error);
		std::cerr << "ERROR";
	}
	if (error.code != 0) {
		std::cerr << ' ' << error.code;
	}
	if (!error.sqlState.empty()) {
		std::cerr << " [" << error.sqlState << ']';
	}
	std::cerr << ' ' << error.message << '\n';
	if (error.origin == dbclient::session::QueryError::Origin::Server) {
		return static_cast<int>(ExitCode::Server);
	}
	if (error.origin == dbclient::session::QueryError::Origin::Consumer) {
		return static_cast<int>(ExitCode::LocalOutput);
	}
	return static_cast<int>(ExitCode::Protocol);
}

std::string ReadAll(std::istream &input) {
	return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

std::string_view TrimAsciiWhitespace(std::string_view text) {
	const auto begin = text.find_first_not_of(" \t\r\n");
	if (begin == std::string_view::npos)
		return {};
	const auto end = text.find_last_not_of(" \t\r\n");
	return text.substr(begin, end - begin + 1);
}

std::optional<std::string> ExpandPlanMetaCommand(std::string_view command, std::string *error) {
	command = TrimAsciiWhitespace(command);
	for (const std::string_view name : {".explain", ".plan"}) {
		if (!command.starts_with(name))
			continue;
		if (command.size() > name.size() && command[name.size()] != ' ' && command[name.size()] != '\t') {
			continue;
		}
		const auto query = TrimAsciiWhitespace(command.substr(name.size()));
		if (query.empty()) {
			*error = std::string("usage: ") + std::string(name) + " <query>";
			return std::nullopt;
		}
		return std::string("EXPLAIN ") + std::string(query);
	}
	return std::nullopt;
}

} // namespace

int RunClient(int argc, char **argv) {
	ConfigureTerminalEncoding();
	Options options;
	std::string error;
	try {
		if (!ParseArgs(argc, argv, &options, &error)) {
			std::cerr << error << '\n';
			PrintUsage();
			return static_cast<int>(ExitCode::Usage);
		}
	} catch (const std::exception &e) {
		std::cerr << "invalid argument: " << e.what() << '\n';
		return static_cast<int>(ExitCode::Usage);
	}

	const bool interactive = !options.commandSet && !options.inputFileSet && IsTerminal(0);
	dbclient::repl::TerminalColors colors(options.color);
	options.printer.colorResults = colors.Output();
	options.printer.colorDiagnostics = colors.Diagnostics();
	if (!options.formatExplicit && !IsTerminal(1)) {
		options.printer.format = dbclient::repl::OutputFormat::Tsv;
	}

	std::optional<std::string> batchSql;
	if (options.commandSet) {
		batchSql = options.command;
	} else if (options.inputFileSet) {
		std::ifstream input(std::filesystem::u8path(options.inputFile), std::ios::binary);
		if (!input) {
			std::cerr << "cannot open input file: " << options.inputFile << '\n';
			return static_cast<int>(ExitCode::Usage);
		}
		batchSql = ReadAll(input);
	} else if (!interactive) {
		batchSql = ReadAll(std::cin);
		if (batchSql->empty()) {
			return static_cast<int>(ExitCode::Success);
		}
	}

	std::unique_ptr<dbclient::repl::LineEditor> lineEditor;
	try {
		if (interactive || options.promptPassword) {
			if (!IsTerminal(0)) {
				std::cerr << "password prompt requires a terminal\n";
				return static_cast<int>(ExitCode::Usage);
			}
			lineEditor = dbclient::repl::CreateLineEditor(true, std::cin, std::cerr);
		}
		if (options.promptPassword) {
			options.password = lineEditor->ReadSecret({"Password: ", false});
		}
	} catch (const std::exception &e) {
		std::cerr << "terminal input failed: " << e.what() << '\n';
		return static_cast<int>(ExitCode::LocalOutput);
	}

	dbclient::session::MySqlConnection connection;
	if (!connection.Connect(options.host, options.port, options.user, options.password, options.database, &error)) {
		std::cerr << "connect failed: " << error << '\n';
		return static_cast<int>(ExitCode::Connection);
	}

	if (batchSql) {
		std::optional<dbclient::repl::QueryMonitorOptions> timeoutMonitor;
		if (options.queryTimeout.count() > 0) {
			timeoutMonitor.emplace(dbclient::repl::QueryMonitorOptions {connection.PeerHost(), options.port, options.user,
			                                                            options.password, options.database,
			                                                            connection.ConnectionId()});
			timeoutMonitor->queryTimeout = options.queryTimeout;
		}
		return ExecuteSql(&connection, *batchSql, options.printer, timeoutMonitor ? &*timeoutMonitor : nullptr);
	}

	std::string currentDatabase = options.database;
	if (!RefreshDatabase(connection, &currentDatabase)) {
		std::cerr << "cannot read current database\n";
		return static_cast<int>(ExitCode::Protocol);
	}
	std::cerr << "yihudb dbclient 0.2.0, server " << connection.ServerVersion() << "\n";
	if (!lineEditor) {
		lineEditor = dbclient::repl::CreateLineEditor(true, std::cin, std::cerr);
	}
	dbclient::repl::SqlStatementAccumulator accumulator;
	dbclient::repl::QueryMonitorOptions monitorOptions {connection.PeerHost(), options.port,
	                                                    options.user,          options.password,
	                                                    options.database,      connection.ConnectionId()};
	monitorOptions.queryTimeout = options.queryTimeout;
	monitorOptions.terminalOutput = IsTerminal(2);
	monitorOptions.colorOutput = colors.Diagnostics();
	while (true) {
		const bool continuation = accumulator.NeedsContinuation();
		dbclient::repl::LineEvent event;
		try {
			event = lineEditor->Read(
			    {continuation
			         ? dbclient::repl::StyledText("   ...> ", dbclient::repl::TextRole::Accent, colors.Diagnostics())
			         : dbclient::repl::DatabasePrompt(currentDatabase, colors.Diagnostics()),
			     continuation});
		} catch (const std::exception &e) {
			std::cerr << "terminal input failed: " << e.what() << '\n';
			return static_cast<int>(ExitCode::LocalOutput);
		}
		if (event.kind == dbclient::repl::LineEvent::Kind::Error) {
			std::cerr << "terminal input failed\n";
			return static_cast<int>(ExitCode::LocalOutput);
		}
		if (event.kind == dbclient::repl::LineEvent::Kind::EndOfInput) {
			break;
		}
		if (event.kind == dbclient::repl::LineEvent::Kind::Interrupt) {
			accumulator.Clear();
			continue;
		}
		if (event.kind == dbclient::repl::LineEvent::Kind::MetaCommand) {
			const auto command = TrimAsciiWhitespace(event.text);
			if (command == ".quit" || command == ".exit") {
				break;
			}
			if (command == ".help") {
				std::cerr << ".explain <query>  show the GPORCA plan\n"
				          << ".plan <query>     alias for .explain\n"
				          << ".quit / .exit     exit dbclient\n";
				continue;
			}
			std::string metaError;
			if (auto sql = ExpandPlanMetaCommand(command, &metaError)) {
				const int rc = ExecuteSql(&connection, *sql, options.printer, &monitorOptions, &currentDatabase);
				if (rc != static_cast<int>(ExitCode::Success) && !connection.Connected()) {
					return rc;
				}
				continue;
			}
			if (!metaError.empty()) {
				std::cerr << metaError << '\n';
				continue;
			}
			std::cerr << "unknown command: " << event.text << '\n';
			continue;
		}
		if (!continuation && (event.text == "quit" || event.text == "exit")) {
			break;
		}
		event.text.push_back('\n');
		const auto statements = accumulator.Append(event.text);
		for (const auto &statement : statements) {
			const int rc = ExecuteSql(&connection, statement, options.printer, &monitorOptions, &currentDatabase);
			if (rc != static_cast<int>(ExitCode::Success) && !connection.Connected()) {
				return rc;
			}
		}
	}
	return static_cast<int>(ExitCode::Success);
}

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
	std::vector<std::string> values;
	for (int i = 0; i < argc; ++i) {
		int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, argv[i], -1, nullptr, 0, nullptr, nullptr);
		if (count <= 0)
			return 2;
		std::string value(size_t(count), '\0');
		if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, argv[i], -1, value.data(), count, nullptr, nullptr))
			return 2;
		value.pop_back();
		values.push_back(std::move(value));
	}
	std::vector<char *> arguments;
	for (auto &value : values)
		arguments.push_back(value.data());
	return RunClient(argc, arguments.data());
}
#else
int main(int argc, char **argv) {
	return RunClient(argc, argv);
}
#endif
