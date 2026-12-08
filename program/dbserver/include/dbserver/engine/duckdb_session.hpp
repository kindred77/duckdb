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
	virtual void OnResultSetBegin(const std::vector<proto::ColumnDefinition> &columns, bool more_results) = 0;
	virtual void OnChunk(const duckdb::DataChunk &chunk) = 0;
	virtual void OnResultSetEnd(bool more_results) = 0;
	virtual void OnCommandOk(uint64_t affected_rows, bool more_results) = 0;
};

class DuckDbSession {
public:
	explicit DuckDbSession(duckdb::DuckDB &database);
	ExecuteStatus Execute(const std::string &sql, ResultConsumer &consumer);
	void Interrupt();
	bool IsAutoCommit();
	bool HasActiveTransaction();
	duckdb::Connection &Connection();

private:
	duckdb::Connection connection;
};
} // namespace dbserver::engine
