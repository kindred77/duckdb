#include "dbclient/session/MySqlConnection.h"

#include <limits>
#include <span>
#include <stdexcept>
#include <system_error>
#include <string>

#include "common/proto/MySqlAuth.h"
#include "common/proto/MySqlCommand.h"
#include "common/proto/MySqlError.h"
#include "common/proto/MySqlHandshake.h"
#include "common/proto/MySqlPacket.h"
#include "common/proto/MySqlFrames.h"

namespace dbclient {
namespace session {
using namespace dbserver;

namespace {

constexpr uint32_t kClientCapabilities = proto::kCapabilityProtocol41 | proto::kCapabilitySecureConnection |
                                         proto::kCapabilityPluginAuth | proto::kCapabilityConnectWithDb |
                                         proto::kCapabilityTransactions | proto::kCapabilityMultiStatements |
                                         proto::kCapabilityMultiResults | proto::kCapabilityDeprecateEof;

constexpr size_t kMaxLogicalPacketBytes = 64ULL * 1024 * 1024;
constexpr size_t kRowBatchRows = 256;
constexpr size_t kRowBatchBytes = 1ULL * 1024 * 1024;

bool IsResultTerminator(const std::vector<uint8_t> &payload) {
	// 0xFE is also the 8-byte lenenc marker for a legal first cell. Such a
	// text-row packet carries a first cell of at least 0x1000000 bytes.
	return !payload.empty() && payload[0] == 0xFE && payload.size() < proto::kMaxPayloadPerFrame;
}

size_t RowBytes(const TextRow &row) {
	size_t bytes = 0;
	for (const auto &cell : row) {
		if (cell) {
			bytes += cell->size();
		}
	}
	return bytes;
}

QueryOutcome Failure(QueryError::Origin origin, std::string message, bool connectionReusable = false, uint16_t code = 0,
                     std::string sqlState = {}) {
	QueryOutcome outcome;
	outcome.error = QueryError {origin, code, std::move(sqlState), std::move(message), connectionReusable};
	return outcome;
}

} // namespace

MySqlConnection::~MySqlConnection() {
	if (socket_.Valid()) {
		SendCommand(static_cast<uint8_t>(proto::MySqlCommand::Quit), "");
	}
}

bool MySqlConnection::Connect(const std::string &host, uint16_t port, const std::string &user,
                              const std::string &password, const std::string &database, std::string *error,
                              int numericConnectTimeoutMs) {
	const auto fail = [&]() {
		socket_.Close();
		return false;
	};
	try {
		socket_ = numericConnectTimeoutMs > 0 ? net::ConnectTcp(host, port, numericConnectTimeoutMs)
		                                      : net::ConnectTcp(host, port);
		peerHost_ = socket_.PeerHost();
		int setupTimeout = numericConnectTimeoutMs > 0 ? numericConnectTimeoutMs : 30000;
		socket_.SetTimeouts(setupTimeout, setupTimeout);
		socket_.SetNoDelay(true);

		std::vector<uint8_t> payload;
		uint8_t expectedSeq = 0;
		if (!ReadPacket(&payload, &expectedSeq, error, nullptr)) {
			return fail();
		}
		proto::ServerHandshake handshake;
		if (!proto::ParseHandshakePayload(payload, &handshake)) {
			*error = "bad handshake packet";
			return fail();
		}
		deprecateEof_ = (handshake.capabilities & proto::kCapabilityDeprecateEof) != 0;
		connectionId_ = handshake.connectionId;
		serverVersion_ = handshake.serverVersion;

		proto::ClientHandshakeResponse response;
		response.capabilities = kClientCapabilities & handshake.capabilities;
		response.username = user;
		if (password.empty()) {
			// server 约定（MySQL 行为）：空密码发空 auth response，不发 token。
			response.authResponse.clear();
		} else {
			const auto token = proto::ComputeNativeToken(password, handshake.scramble);
			response.authResponse.assign(reinterpret_cast<const char *>(token.data()), token.size());
		}
		response.database = database;
		response.authPlugin = "mysql_native_password";
		proto::BuildHandshakeResponsePayload(response, &payload);
		uint8_t authSequence = expectedSeq;
		proto::FrameWriter(socket_).Write(payload, authSequence);

		expectedSeq = 2;
		if (!ReadPacket(&payload, &expectedSeq, error, nullptr)) {
			return fail();
		}
		if (payload.empty()) {
			*error = "empty authentication response";
			return fail();
		}
		if (payload[0] == 0xFF) {
			proto::MySqlError err;
			proto::ParseErrorPayload(payload, true, &err);
			*error =
			    err.message.empty() ? "authentication failed (code " + std::to_string(err.code) + ")" : err.message;
			return fail();
		}
		proto::OkPacket ok;
		if (payload[0] != 0 || !proto::ParseOkPayload(payload, &ok)) {
			*error = "invalid authentication acknowledgement";
			return fail();
		}
		// Setup timeout is separate from a streaming OLAP command's receive lifetime.
		socket_.SetTimeouts(0, 30000);
		return true;
	} catch (const std::exception &e) {
		*error = e.what();
		socket_ = net::Socket();
		return false;
	}
}

bool MySqlConnection::SendCommand(uint8_t command, const std::string &payload) {
	try {
		if (payload.size() >= kMaxLogicalPacketBytes)
			return false;
		std::vector<uint8_t> body;
		body.reserve(payload.size() + 1);
		body.push_back(command);
		body.insert(body.end(), payload.begin(), payload.end());
		uint8_t sequence = 0;
		proto::FrameWriter(socket_).Write(body, sequence);
		return true;
	} catch (const std::exception &) {
		return false;
	}
}

bool MySqlConnection::ReadPacket(std::vector<uint8_t> *out, uint8_t *expectedSeq, std::string *error,
                                 QueryError::Origin *errorOrigin) {
	if (errorOrigin)
		*errorOrigin = QueryError::Origin::Protocol;
	try {
		proto::FrameReader(socket_, kMaxLogicalPacketBytes).Read(*expectedSeq, *out);
		return true;
	} catch (const std::system_error &failure) {
		if (errorOrigin)
			*errorOrigin = QueryError::Origin::Network;
		*error = failure.what();
	} catch (const std::exception &failure) {
		*error = failure.what();
	}
	return false;
}

QueryOutcome MySqlConnection::ExecuteQuery(const std::string &sql, ResultConsumer &consumer) {
	if (!SendCommand(static_cast<uint8_t>(proto::MySqlCommand::Query), sql)) {
		socket_.Close();
		return Failure(QueryError::Origin::Network, "failed to send query");
	}

	std::vector<uint8_t> payload;
	std::string readError;
	QueryError::Origin readErrorOrigin = QueryError::Origin::Network;
	uint8_t expectedSeq = 1;
	size_t resultIndex = 0;
	bool discardRemaining = false;

	try {
		while (true) {
			if (!ReadPacket(&payload, &expectedSeq, &readError, &readErrorOrigin) || payload.empty()) {
				socket_.Close();
				return Failure(readErrorOrigin, readError.empty() ? "empty query response" : readError);
			}
			if (payload[0] == 0xFF) {
				proto::MySqlError err;
				if (!proto::ParseErrorPayload(payload, true, &err)) {
					socket_.Close();
					return Failure(QueryError::Origin::Protocol, "bad ERR packet");
				}
				auto outcome = Failure(QueryError::Origin::Server, err.message, true, err.code, err.sqlState);
				outcome.results = resultIndex;
				return outcome;
			}
			if (payload[0] == 0x00) {
				proto::OkPacket ok;
				if (!proto::ParseOkPayload(payload, &ok)) {
					socket_.Close();
					return Failure(QueryError::Origin::Protocol, "bad OK packet");
				}
				consumer.OnCommandOk(resultIndex, CommandOk {ok.affectedRows, ok.lastInsertId, ok.warnings,
				                                             ok.statusFlags, std::move(ok.info)});
				++resultIndex;
				if ((ok.statusFlags & proto::kServerStatusMoreResultsExists) != 0) {
					continue;
				}
				return QueryOutcome {true, resultIndex, std::nullopt};
			}

			size_t offset = 0;
			uint64_t columnCount = 0;
			if (!proto::ReadLenencInt(payload, &offset, &columnCount) || columnCount == 0 ||
			    columnCount > kMaxLogicalPacketBytes / sizeof(proto::ColumnDefinition)) {
				socket_.Close();
				return Failure(QueryError::Origin::Protocol, "bad column count packet");
			}
			std::vector<proto::ColumnDefinition> columns;
			columns.reserve(static_cast<size_t>(columnCount));
			for (uint64_t i = 0; i < columnCount; ++i) {
				if (!ReadPacket(&payload, &expectedSeq, &readError, &readErrorOrigin)) {
					socket_.Close();
					return Failure(readErrorOrigin, readError);
				}
				proto::ColumnDefinition column;
				if (!proto::ParseColumnDefinitionPayload(payload, &column)) {
					socket_.Close();
					return Failure(QueryError::Origin::Protocol, "bad column definition packet");
				}
				columns.push_back(std::move(column));
			}
			consumer.OnResultSetBegin(resultIndex, columns);

			if (!ReadPacket(&payload, &expectedSeq, &readError, &readErrorOrigin) || payload.empty()) {
				socket_.Close();
				return Failure(readErrorOrigin, readError);
			}
			if (!deprecateEof_) {
				uint16_t warnings = 0;
				uint16_t status = 0;
				if (!IsResultTerminator(payload) || !proto::ParseEofPayload(payload, &warnings, &status)) {
					socket_.Close();
					return Failure(QueryError::Origin::Protocol, "missing column-definition EOF");
				}
				if (!ReadPacket(&payload, &expectedSeq, &readError, &readErrorOrigin) || payload.empty()) {
					socket_.Close();
					return Failure(readErrorOrigin, readError);
				}
			}

			std::vector<TextRow> batch;
			batch.reserve(kRowBatchRows);
			size_t batchBytes = 0;
			uint64_t rows = 0;
			const auto flushBatch = [&]() -> bool {
				if (batch.empty()) {
					return true;
				}
				if (!discardRemaining) {
					const auto action = consumer.OnRowBatch(resultIndex, batch);
					if (action == RowBatchAction::AbortConnection) {
						return false;
					}
					discardRemaining = action == RowBatchAction::DiscardRemaining;
				}
				batch.clear();
				batchBytes = 0;
				return true;
			};

			while (true) {
				if (payload[0] == 0xFF) {
					if (!flushBatch()) {
						socket_.Close();
						return Failure(QueryError::Origin::Consumer, "result consumer aborted");
					}
					proto::MySqlError err;
					if (!proto::ParseErrorPayload(payload, true, &err)) {
						socket_.Close();
						return Failure(QueryError::Origin::Protocol, "bad ERR packet");
					}
					auto outcome = Failure(QueryError::Origin::Server, err.message, true, err.code, err.sqlState);
					outcome.results = resultIndex;
					return outcome;
				}
				if (IsResultTerminator(payload)) {
					if (!flushBatch()) {
						socket_.Close();
						return Failure(QueryError::Origin::Consumer, "result consumer aborted");
					}
					uint16_t warnings = 0;
					uint16_t status = 0;
					if (!proto::ParseEofPayload(payload, &warnings, &status)) {
						socket_.Close();
						return Failure(QueryError::Origin::Protocol, "bad result terminator");
					}
					consumer.OnResultSetEnd(resultIndex, ResultSetEnd {rows, warnings, status});
					++resultIndex;
					if ((status & proto::kServerStatusMoreResultsExists) != 0) {
						break;
					}
					return QueryOutcome {true, resultIndex, std::nullopt};
				}

				TextRow row;
				if (!proto::ParseTextRowPayload(payload, static_cast<size_t>(columnCount), &row)) {
					socket_.Close();
					return Failure(QueryError::Origin::Protocol, "bad text row packet");
				}
				++rows;
				if (!discardRemaining) {
					batchBytes += RowBytes(row);
					batch.push_back(std::move(row));
					if (batch.size() >= kRowBatchRows || batchBytes >= kRowBatchBytes) {
						if (!flushBatch()) {
							socket_.Close();
							return Failure(QueryError::Origin::Consumer, "result consumer aborted");
						}
					}
				}
				if (!ReadPacket(&payload, &expectedSeq, &readError, &readErrorOrigin) || payload.empty()) {
					socket_.Close();
					return Failure(readErrorOrigin, readError);
				}
			}
		}
	} catch (const std::exception &e) {
		socket_.Close();
		return Failure(QueryError::Origin::Consumer, e.what());
	}
}

void MySqlConnection::Quit() {
	if (socket_.Valid()) {
		SendCommand(static_cast<uint8_t>(proto::MySqlCommand::Quit), "");
		socket_.Close();
	}
}

} // namespace session
} // namespace dbclient
