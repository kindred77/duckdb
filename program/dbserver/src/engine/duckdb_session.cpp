#include "dbserver/engine/duckdb_session.hpp"
#include "dbserver/engine/mysql_type_mapping.hpp"
#include "duckdb/main/query_result_stream.hpp"
#include "duckdb/parser/statement/set_statement.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/common/string_util.hpp"
#include <system_error>

namespace dbserver::engine {
DuckDbSession::DuckDbSession(duckdb::DuckDB &database) : connection(database) {
	// A connection-local native macro preserves DATABASE() without rewriting user SELECT statements.
	// The body reads this connection's real selected schema each time it binds.
	DiscardResults discard;
	auto setup = Execute("CREATE TEMP MACRO DATABASE() AS current_schema()", discard);
	if (!setup.ok) {
		throw duckdb::InvalidInputException(setup.error);
	}
}
namespace {
ExecuteStatus Failure(const duckdb::ErrorData &error) {
	return {false, error.Type() == duckdb::ExceptionType::INTERRUPT, error.Message()};
}
} // namespace

ExecuteStatus DuckDbSession::Execute(const std::string &sql, ResultConsumer &consumer, bool allow_multiple_statements) {
	try {
		auto statements = connection.ExtractStatements(sql);
		if (!allow_multiple_statements && statements.size() > 1) {
			return {false, false, "multiple statements were not negotiated"};
		}
		if (statements.empty()) {
			consumer.OnCommandOk(0, false);
		}
		for (size_t index = 0; index < statements.size(); ++index) {
			consumer.ThrowIfCancelled();
			bool more = index + 1 < statements.size();
			if (statements[index]->type == duckdb::StatementType::SET_STATEMENT) {
				auto &setting = statements[index]->Cast<duckdb::SetStatement>();
				if (setting.name == "autocommit" && setting.scope != duckdb::SetScope::VARIABLE) {
					if (setting.scope != duckdb::SetScope::AUTOMATIC && setting.scope != duckdb::SetScope::SESSION) {
						throw duckdb::InvalidInputException("autocommit supports only session scope");
					}
					bool enabled = true;
					if (setting.set_type == duckdb::SetType::SET) {
						auto &value = static_cast<duckdb::SetVariableStatement &>(setting).value;
						if (value->GetExpressionClass() != duckdb::ExpressionClass::CONSTANT) {
							throw duckdb::InvalidInputException("autocommit requires a literal boolean or 0/1");
						}
						auto text =
						    duckdb::StringUtil::Lower(value->Cast<duckdb::ConstantExpression>().GetLiteral().text);
						if (text == "1" || text == "true" || text == "on")
							enabled = true;
						else if (text == "0" || text == "false" || text == "off")
							enabled = false;
						else
							throw duckdb::InvalidInputException("autocommit requires a literal boolean or 0/1");
					}
					if (enabled && !configured_auto_commit) {
						if (connection.HasActiveTransaction())
							connection.Commit();
						connection.SetAutoCommit(true);
					} else if (!enabled) {
						connection.SetAutoCommit(false);
					}
					configured_auto_commit = enabled;
					consumer.OnCommandOk(0, more);
					continue;
				}
			}
			if (!configured_auto_commit && connection.IsAutoCommit()) {
				connection.SetAutoCommit(false);
			}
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
	} catch (const std::system_error &) {
		// A result callback may have sent part of a wire frame. Its transport
		// failure is terminal: the owner must close, never append a SQL ERR.
		throw;
	} catch (const std::exception &error) {
		return Failure(duckdb::ErrorData(error));
	}
}
void DuckDbSession::Interrupt() {
	connection.Interrupt();
}
bool DuckDbSession::IsAutoCommit() {
	return configured_auto_commit;
}
bool DuckDbSession::HasActiveTransaction() {
	return connection.HasActiveTransaction();
}
duckdb::Connection &DuckDbSession::Connection() {
	return connection;
}
} // namespace dbserver::engine
