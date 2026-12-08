#include "dbserver/engine/duckdb_session.hpp"
#include "dbserver/engine/mysql_type_mapping.hpp"
#include "duckdb/main/query_result_stream.hpp"

namespace dbserver::engine {
DuckDbSession::DuckDbSession(duckdb::DuckDB &database) : connection(database) {
}
namespace {
ExecuteStatus Failure(const duckdb::ErrorData &error) {
	return {false, error.Type() == duckdb::ExceptionType::INTERRUPT, error.Message()};
}
} // namespace

ExecuteStatus DuckDbSession::Execute(const std::string &sql, ResultConsumer &consumer) {
	try {
		auto statements = connection.ExtractStatements(sql);
		if (statements.empty()) {
			consumer.OnCommandOk(0, false);
		}
		for (size_t index = 0; index < statements.size(); ++index) {
			bool more = index + 1 < statements.size();
			auto result = connection.Submit(std::move(statements[index]));
			if (result->HasError()) {
				return Failure(result->GetErrorObject());
			}
			duckdb::QueryResultStream<duckdb::ChunkFormat> stream(std::move(result));
			while (!stream.MetadataAvailable() && !stream.HasError()) {
				auto state = stream.ExecuteTask();
				if (state == duckdb::QueryResultState::BLOCKED ||
				    state == duckdb::QueryResultState::NO_TASKS_AVAILABLE) {
					stream.WaitForTask();
				}
				if (duckdb::IsTerminal(state)) {
					break;
				}
			}
			if (stream.HasError()) {
				return Failure(stream.GetErrorObject());
			}
			auto return_type = stream.GetStatementProperties().return_type;
			bool returns_rows = return_type == duckdb::StatementReturnType::QUERY_RESULT;
			if (returns_rows) {
				std::vector<proto::ColumnDefinition> columns;
				for (duckdb::idx_t col = 0; col < stream.ColumnCount(); ++col) {
					columns.push_back(ToMySqlColumn(stream.GetTypes()[col], stream.GetNames()[col]));
				}
				consumer.OnResultSetBegin(columns, more);
			}
			uint64_t affected = 0;
			while (auto chunk = stream.Fetch()) {
				if (returns_rows) {
					consumer.OnChunk(*chunk);
				} else if (return_type == duckdb::StatementReturnType::CHANGED_ROWS && chunk->size()) {
					affected += chunk->GetValue(0, 0).GetValue<uint64_t>();
				}
			}
			if (stream.HasError()) {
				return Failure(stream.GetErrorObject());
			}
			// Draining is the commit/completion boundary, including statements that return no visible rows.
			if (returns_rows) {
				consumer.OnResultSetEnd(more);
			} else {
				consumer.OnCommandOk(affected, more);
			}
		}
		return {true, false, {}};
	} catch (const std::exception &error) {
		return Failure(duckdb::ErrorData(error));
	}
}
void DuckDbSession::Interrupt() {
	connection.Interrupt();
}
bool DuckDbSession::IsAutoCommit() {
	return connection.IsAutoCommit();
}
bool DuckDbSession::HasActiveTransaction() {
	return connection.HasActiveTransaction();
}
duckdb::Connection &DuckDbSession::Connection() {
	return connection;
}
} // namespace dbserver::engine
