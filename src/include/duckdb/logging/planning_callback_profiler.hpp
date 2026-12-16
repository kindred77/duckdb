#pragma once

#include "duckdb/common/profiler.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/logging/log_type.hpp"

#include <array>

namespace duckdb {

template <idx_t MARK_COUNT = 2>
class PlanningCallbackProfiler {
public:
	PlanningCallbackProfiler(ClientContext &context, const char *scope, const char *prefix)
	    : logger(Logger::Get(context)), scope(scope), prefix(prefix),
	      enabled(logger.ShouldLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG)) {
		if (enabled) {
			timer.Start();
		}
	}
	~PlanningCallbackProfiler() {
		if (enabled) {
			try {
				const auto elapsed = timer.ElapsedNanos();
				auto message = StringUtil::Format("%s %s", prefix, scope);
				for (idx_t index = 0; index < MARK_COUNT; ++index) {
					message += StringUtil::Format(" p%llu_ns=%llu", index, marks[index]);
				}
				message += StringUtil::Format(" total_ns=%llu", elapsed);
				logger.WriteLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG, message.c_str());
			} catch (...) {
			}
		}
	}
	void Mark(idx_t index) {
		D_ASSERT(index < MARK_COUNT);
		if (enabled) {
			marks[index] = timer.ElapsedNanos();
		}
	}

private:
	Logger &logger;
	const char *scope;
	const char *prefix;
	bool enabled;
	Profiler timer;
	std::array<idx_t, MARK_COUNT> marks {};
};

} // namespace duckdb
