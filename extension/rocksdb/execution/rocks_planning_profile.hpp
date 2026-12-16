#pragma once

#include "duckdb/common/profiler.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/logging/log_type.hpp"

#include <array>

namespace duckdb::rocks_storage {

class PlanningCallbackProfiler {
public:
	PlanningCallbackProfiler(ClientContext &context, const char *scope)
	    : logger(Logger::Get(context)), scope(scope),
	      enabled(logger.ShouldLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG)) {
		if (enabled) {
			timer.Start();
		}
	}
	~PlanningCallbackProfiler() {
		if (enabled) {
			try {
				logger.WriteLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG,
				                "Rocks planning %s p0_ns=%llu p1_ns=%llu total_ns=%llu", scope, marks[0], marks[1],
				                timer.ElapsedNanos());
			} catch (...) {
			}
		}
	}
	void Mark(idx_t index) {
		if (enabled) {
			marks[index] = timer.ElapsedNanos();
		}
	}

private:
	Logger &logger;
	const char *scope;
	bool enabled;
	Profiler timer;
	std::array<idx_t, 2> marks {};
};

} // namespace duckdb::rocks_storage
