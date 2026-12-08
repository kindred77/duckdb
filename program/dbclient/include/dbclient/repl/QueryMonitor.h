#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace dbclient::repl {

struct QueryMonitorOptions {
	std::string host;
	uint16_t port = 21108;
	std::string user;
	std::string password;
	std::string database;
	uint32_t connectionId = 0;
	// Zero disables the client-side deadline. A positive value reuses the
	// control connection and server-side QueryId cancellation path.
	std::chrono::milliseconds queryTimeout {0};
	// Read only by the monitor thread. The signal/console handler merely sets
	// a signal-safe flag; protocol I/O always stays in normal thread context.
	std::function<bool()> cancellationRequested;
	// Animation is opt-in and only valid for the actual stderr TTY. Batch and
	// redirected output keep monitoring/cancellation but emit no periodic UI.
	bool terminalOutput = false;
	bool colorOutput = false;
};

std::string FormatElapsed(std::chrono::milliseconds elapsed);

enum class ProgressMode { Indeterminate, Determinate, Finalizing };

struct QueryProgressView {
	uint64_t queryId = 0;
	std::string_view state;
	std::chrono::milliseconds elapsed {0};
	int64_t rowsOutput = 0;
	double progressPercent = -1;
};

ProgressMode ClassifyProgress(const QueryProgressView &view);
std::string FormatProgressDetails(const QueryProgressView &view, size_t terminalWidth);

class QueryMonitor {
public:
	QueryMonitor(QueryMonitorOptions options, std::ostream &output);
	~QueryMonitor();

	QueryMonitor(const QueryMonitor &) = delete;
	QueryMonitor &operator=(const QueryMonitor &) = delete;

	void Start();
	void Silence();
	void Stop();
	uint64_t QueryId() const;
	std::chrono::milliseconds Elapsed() const;
	bool TimedOut() const;

private:
	class Renderer;

	void Run();
	void Render(uint64_t queryId, std::string_view state, int64_t rowsOutput, double progressPercent);
	void ClearLine();

	QueryMonitorOptions options_;
	std::ostream &output_;
	std::chrono::steady_clock::time_point started_ {};
	std::chrono::milliseconds elapsed_ {0};
	std::atomic<bool> stop_ {false};
	std::atomic<bool> silent_ {false};
	std::atomic<uint64_t> queryId_ {0};
	std::atomic<bool> timedOut_ {false};
	std::thread worker_;
	mutable std::mutex mutex_;
	std::condition_variable wake_;
	std::mutex outputMutex_;
	std::unique_ptr<Renderer> renderer_;
};

} // namespace dbclient::repl
