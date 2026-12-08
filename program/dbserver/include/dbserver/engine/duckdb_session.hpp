#pragma once

#include "common/proto/MySqlType.h"
#include "duckdb/main/connection.hpp"
#include <string>
#include <vector>

namespace dbserver::engine {
struct ExecuteStatus {
	bool ok = false;
	bool interrupted = false;
	std::string error;
};

// Callbacks borrow one native chunk at a time. They must finish using it before returning.
class ResultConsumer {
public:
	virtual ~ResultConsumer() = default;
	virtual void ThrowIfCancelled() {
	}
	virtual void OnResultSetBegin(const std::vector<proto::ColumnDefinition> &columns, bool more_results) = 0;
	virtual void OnChunk(const duckdb::DataChunk &chunk) = 0;
	virtual void OnResultSetEnd(bool more_results) = 0;
	virtual void OnCommandOk(uint64_t affected_rows, bool more_results) = 0;
};

// Explicitly drains internal setup commands without producing wire output.
class DiscardResults final : public ResultConsumer {
public:
	void OnResultSetBegin(const std::vector<proto::ColumnDefinition> &, bool) override {
	}
	void OnChunk(const duckdb::DataChunk &) override {
	}
	void OnResultSetEnd(bool) override {
	}
	void OnCommandOk(uint64_t, bool) override {
	}
};

class DuckDbSession {
public:
	explicit DuckDbSession(duckdb::DuckDB &database);
	ExecuteStatus Execute(const std::string &sql, ResultConsumer &consumer, bool allow_multiple_statements = true);
	void Interrupt();
	bool IsAutoCommit();
	bool HasActiveTransaction();
	duckdb::Connection &Connection();

private:
	duckdb::Connection connection;
	// MySQL's session setting persists across COMMIT; native Connection's transaction mode does not.
	bool configured_auto_commit = true;
};
} // namespace dbserver::engine
