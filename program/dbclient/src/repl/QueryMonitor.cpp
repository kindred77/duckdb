#include "dbclient/repl/QueryMonitor.h"
#include "dbclient/repl/TerminalStyle.h"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cmath>
#include <stdexcept>
#include <iomanip>
#include <optional>
#include <ostream>
#include <span>
#include <sstream>
#include <utility>

#include "dbclient/session/MySqlConnection.h"

#include <indicators/indeterminate_progress_bar.hpp>
#include <indicators/progress_bar.hpp>
#include <indicators/terminal_size.hpp>

namespace dbclient::repl {
namespace {

struct ProcessSnapshot {
	bool found = false;
	bool active = false;
	uint64_t queryId = 0;
	std::string state;
	int64_t rowsOutput = 0;
	double progressPercent = -1;
};

template <typename T>
bool ParseInteger(const session::TextCell &cell, T *value) {
	if (!cell)
		return false;
	const auto result = std::from_chars(cell->data(), cell->data() + cell->size(), *value);
	return result.ec == std::errc {} && result.ptr == cell->data() + cell->size();
}

class ProcessSnapshotConsumer final : public session::ResultConsumer {
public:
	explicit ProcessSnapshotConsumer(uint32_t connectionId) : connectionId_(connectionId) {
	}

	void OnResultSetBegin(size_t, std::span<const dbserver::proto::ColumnDefinition> columns) override {
		valid_ = columns.size() == 6 && columns[0].name == "ConnectionId" && columns[1].name == "QueryId" &&
		         columns[2].name == "State" && columns[3].name == "ElapsedMs" && columns[4].name == "RowsOutput" &&
		         columns[5].name == "ProgressPercent";
	}

	session::RowBatchAction OnRowBatch(size_t, std::span<const session::TextRow> rows) override {
		if (!valid_)
			return session::RowBatchAction::AbortConnection;
		for (const auto &row : rows) {
			uint64_t connectionId = 0;
			if (row.size() != 6 || !ParseInteger(row[0], &connectionId) || connectionId != connectionId_) {
				continue;
			}
			snapshot_.found = true;
			ParseInteger(row[1], &snapshot_.queryId);
			snapshot_.state = row[2].value_or("unknown");
			snapshot_.active = snapshot_.state != "sleep";
			ParseInteger(row[4], &snapshot_.rowsOutput);
			if (!ParseInteger(row[5], &snapshot_.progressPercent) || !std::isfinite(snapshot_.progressPercent))
				snapshot_.progressPercent = -1;
		}
		return session::RowBatchAction::Continue;
	}

	void OnResultSetEnd(size_t, const session::ResultSetEnd &) override {
	}
	void OnCommandOk(size_t, const session::CommandOk &) override {
		valid_ = false;
	}

	const ProcessSnapshot &Snapshot() const {
		return snapshot_;
	}

private:
	uint32_t connectionId_;
	bool valid_ = false;
	ProcessSnapshot snapshot_;
};

class CommandConsumer final : public session::ResultConsumer {
public:
	void OnResultSetBegin(size_t, std::span<const dbserver::proto::ColumnDefinition>) override {
	}
	session::RowBatchAction OnRowBatch(size_t, std::span<const session::TextRow>) override {
		return session::RowBatchAction::DiscardRemaining;
	}
	void OnResultSetEnd(size_t, const session::ResultSetEnd &) override {
	}
	void OnCommandOk(size_t, const session::CommandOk &) override {
	}
};

std::optional<ProcessSnapshot> Poll(session::MySqlConnection *connection, uint32_t connectionId) {
	ProcessSnapshotConsumer consumer(connectionId);
	const auto outcome = connection->ExecuteQuery("SHOW YIHUDB PROCESSLIST", consumer);
	if (!outcome.ok || !consumer.Snapshot().found)
		return std::nullopt;
	return consumer.Snapshot();
}

} // namespace

ProgressMode ClassifyProgress(const QueryProgressView &view) {
	if (!std::isfinite(view.progressPercent) || view.progressPercent < 0)
		return ProgressMode::Indeterminate;
	return view.progressPercent >= 100 ? ProgressMode::Finalizing : ProgressMode::Determinate;
}

std::string FormatElapsed(std::chrono::milliseconds elapsed) {
	const int64_t milliseconds = std::max<int64_t>(0, elapsed.count());
	if (milliseconds < 1000) {
		return std::to_string(milliseconds) + " ms";
	}
	if (milliseconds < 60'000) {
		std::ostringstream out;
		out << std::fixed << std::setprecision(3) << static_cast<double>(milliseconds) / 1000.0 << " s";
		return out.str();
	}
	const int64_t totalSeconds = milliseconds / 1000;
	const int64_t seconds = totalSeconds % 60;
	const int64_t totalMinutes = totalSeconds / 60;
	std::ostringstream out;
	if (totalMinutes < 60) {
		out << totalMinutes << "m " << std::setw(2) << std::setfill('0') << seconds << 's';
		return out.str();
	}
	out << totalMinutes / 60 << "h " << std::setw(2) << std::setfill('0') << totalMinutes % 60 << "m " << std::setw(2)
	    << seconds << 's';
	return out.str();
}

std::string FormatProgressDetails(const QueryProgressView &view, size_t terminalWidth) {
	std::ostringstream out;
	const auto mode = ClassifyProgress(view);
	out << (mode == ProgressMode::Finalizing ? "finalizing" : view.state.empty() ? "running" : view.state);
	out << " | " << FormatElapsed(view.elapsed);
	if (mode == ProgressMode::Determinate)
		out << " | estimated " << std::fixed << std::setprecision(1) << view.progressPercent << '%';
	if (terminalWidth >= 100 && view.queryId)
		out << " | output " << view.rowsOutput;
	return out.str();
}

class QueryMonitor::Renderer {
public:
	Renderer(std::ostream &output, bool enabled, bool color) : output_(output), enabled_(enabled), color_(color) {
	}

	void Render(const QueryProgressView &view) {
		if (!enabled_)
			return;
		ScopedTextStyle style(output_, color_, TextRole::Accent);
		const auto width = (std::max<size_t>)(20, indicators::terminal_width(output_));
		const std::string prefix =
		    view.queryId == 0 || width < 60 ? "Query " : "Query " + std::to_string(view.queryId) + ' ';
		const std::string details = FormatProgressDetails(view, width);
		const auto mode = ClassifyProgress(view);
		const size_t fixed = prefix.size() + details.size() + 10;
		const size_t barWidth = (std::clamp<size_t>)(width > fixed ? width - fixed : 8, 8, 32);

		if (mode == ProgressMode::Determinate) {
			if (!determinate_ || barWidth_ != barWidth) {
				Clear();
				indeterminate_.reset();
				determinate_ = std::make_unique<indicators::ProgressBar>(
				    indicators::option::Stream {output_}, indicators::option::BarWidth {barWidth},
				    indicators::option::PrefixText {prefix}, indicators::option::ShowPercentage {true},
				    indicators::option::MaxProgress {100}, indicators::option::Fill {"="},
				    indicators::option::Lead {">"}, indicators::option::Remainder {" "});
				barWidth_ = barWidth;
			}
			determinate_->set_option(indicators::option::PrefixText {prefix});
			determinate_->set_option(indicators::option::PostfixText {details});
			determinate_->set_progress(static_cast<size_t>(std::clamp(view.progressPercent, 0.0, 99.0)));
		} else {
			if (!indeterminate_ || barWidth_ != barWidth) {
				Clear();
				determinate_.reset();
				indeterminate_ = std::make_unique<indicators::IndeterminateProgressBar>(
				    indicators::option::Stream {output_}, indicators::option::BarWidth {barWidth},
				    indicators::option::PrefixText {prefix}, indicators::option::Fill {"."},
				    indicators::option::Lead {"<=>"});
				barWidth_ = barWidth;
			}
			indeterminate_->set_option(indicators::option::PrefixText {prefix});
			indeterminate_->set_option(indicators::option::PostfixText {details});
			indeterminate_->tick();
		}
		rendered_ = true;
	}

	void Clear() {
		if (!enabled_ || !rendered_)
			return;
		const auto width = (std::max<size_t>)(20, indicators::terminal_width(output_));
		// Do not write the last column: Windows consoles may wrap immediately
		// when it is touched, turning one final clear into an extra row.
		output_ << '\r' << std::string(width - 1, ' ') << '\r' << std::flush;
		rendered_ = false;
	}

private:
	std::ostream &output_;
	bool enabled_;
	bool color_;
	bool rendered_ = false;
	size_t barWidth_ = 0;
	std::unique_ptr<indicators::ProgressBar> determinate_;
	std::unique_ptr<indicators::IndeterminateProgressBar> indeterminate_;
};

QueryMonitor::QueryMonitor(QueryMonitorOptions options, std::ostream &output)
    : options_(std::move(options)), output_(output),
      renderer_(std::make_unique<Renderer>(output_, options_.terminalOutput, options_.colorOutput)) {
}

QueryMonitor::~QueryMonitor() {
	Stop();
}

void QueryMonitor::Start() {
	if (worker_.joinable())
		throw std::logic_error("query monitor already started");
	queryId_.store(0);
	timedOut_.store(false);
	started_ = std::chrono::steady_clock::now();
	stop_.store(false);
	silent_.store(false);
	worker_ = std::thread([this] {
		try {
			Run();
		} catch (const std::exception &error) {
			ClearLine();
			std::lock_guard lock(outputMutex_);
			output_ << "Query monitoring failed: " << error.what() << '\n';
		}
	});
}

void QueryMonitor::Silence() {
	silent_.store(true);
	ClearLine();
	wake_.notify_all();
}

void QueryMonitor::Stop() {
	elapsed_ = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started_);
	if (!worker_.joinable())
		return;
	stop_.store(true);
	wake_.notify_all();
	worker_.join();
}

uint64_t QueryMonitor::QueryId() const {
	return queryId_.load();
}

std::chrono::milliseconds QueryMonitor::Elapsed() const {
	return elapsed_;
}

bool QueryMonitor::TimedOut() const {
	return timedOut_.load();
}

void QueryMonitor::Run() {
	session::MySqlConnection control;
	std::string error;
	const bool connected = control.Connect(options_.host, options_.port, options_.user, options_.password,
	                                       options_.database, &error, 1000);
	if (connected)
		control.SetCommandTimeouts(1000, 1000);
	bool cancelSent = false;
	while (!stop_.load()) {
		std::optional<ProcessSnapshot> snapshot;
		if (connected && control.Connected())
			snapshot = Poll(&control, options_.connectionId);
		if (snapshot && snapshot->active && snapshot->queryId) {
			if (!queryId_.load())
				queryId_.store(snapshot->queryId);
			if (snapshot->queryId == queryId_.load())
				Render(snapshot->queryId, snapshot->state, snapshot->rowsOutput, snapshot->progressPercent);
		}
		const auto elapsed =
		    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started_);
		const bool timeout = options_.queryTimeout.count() > 0 && elapsed >= options_.queryTimeout;
		const bool interrupted = options_.cancellationRequested && options_.cancellationRequested();
		if (!cancelSent && (timeout || interrupted)) {
			if (!connected || !control.Connected()) {
				cancelSent = true;
				ClearLine();
				std::lock_guard lock(outputMutex_);
				output_ << "Cancel request unavailable: control connection is not connected\n" << std::flush;
			} else if (queryId_.load()) {
				// Pin the first observed active generation. Never target a subsequent command.
				CommandConsumer consumer;
				auto outcome = control.ExecuteQuery("KILL QUERY " + std::to_string(options_.connectionId) +
				                                        " QUERY_ID " + std::to_string(queryId_.load()),
				                                    consumer);
				cancelSent = true;
				ClearLine();
				std::lock_guard lock(outputMutex_);
				if (outcome.ok) {
					timedOut_.store(timeout);
					output_ << "Cancel requested for query " << queryId_.load() << (timeout ? " (query timeout)" : "")
					        << '\n';
				} else
					output_ << "Cancel request failed: " << (outcome.error ? outcome.error->message : "unknown error")
					        << '\n';
			}
		}
		if ((!snapshot || !snapshot->active) && elapsed >= std::chrono::milliseconds(200))
			Render(0, "running", 0, -1);
		std::unique_lock lock(mutex_);
		wake_.wait_for(lock, std::chrono::milliseconds(50), [this] { return stop_.load(); });
	}
	ClearLine();
}

void QueryMonitor::Render(uint64_t queryId, std::string_view state, int64_t rowsOutput, double progressPercent) {
	if (silent_.load())
		return;
	const auto elapsed =
	    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started_);
	std::lock_guard lock(outputMutex_);
	if (silent_.load())
		return;
	renderer_->Render(QueryProgressView {queryId, state, elapsed, rowsOutput, progressPercent});
}

void QueryMonitor::ClearLine() {
	std::lock_guard lock(outputMutex_);
	renderer_->Clear();
}

} // namespace dbclient::repl
