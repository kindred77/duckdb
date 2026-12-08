#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "common/proto/MySqlType.h"

namespace dbclient::session {

using TextCell = std::optional<std::string>;
using TextRow = std::vector<TextCell>;

struct ResultSetEnd {
	uint64_t rows = 0;
	uint16_t warnings = 0;
	uint16_t statusFlags = 0;
};

struct CommandOk {
	uint64_t affectedRows = 0;
	uint64_t lastInsertId = 0;
	uint16_t warnings = 0;
	uint16_t statusFlags = 0;
	std::string info;
};

struct QueryError {
	enum class Origin {
		Server,
		Network,
		Protocol,
		Consumer,
	};

	Origin origin = Origin::Protocol;
	uint16_t code = 0;
	std::string sqlState;
	std::string message;
	bool connectionReusable = false;
};

enum class RowBatchAction {
	Continue,
	DiscardRemaining,
	AbortConnection,
};

class ResultConsumer {
public:
	virtual ~ResultConsumer() = default;

	virtual void OnResultSetBegin(size_t index, std::span<const dbserver::proto::ColumnDefinition> columns) = 0;
	virtual RowBatchAction OnRowBatch(size_t index, std::span<const TextRow> rows) = 0;
	virtual void OnResultSetEnd(size_t index, const ResultSetEnd &end) = 0;
	virtual void OnCommandOk(size_t index, const CommandOk &ok) = 0;
};

struct QueryOutcome {
	bool ok = false;
	size_t results = 0;
	std::optional<QueryError> error;
};

} // namespace dbclient::session
