#pragma once

#include "common/proto/MySqlAuth.h"
#include "common/proto/MySqlError.h"
#include "common/proto/MySqlFrames.h"
#include "common/proto/MySqlHandshake.h"
#include "common/proto/MySqlPacket.h"
#include "common/proto/MySqlResultSet.h"

namespace mysql_test {
struct Reply {
	std::vector<dbserver::proto::ColumnDefinition> columns;
	std::vector<std::vector<std::optional<std::string>>> rows;
	uint64_t affected = 0;
	uint16_t status = 0;
	uint16_t error = 0;
	std::string message;
};

// A small native Catch fixture, using the production codecs. It collects only small test replies.
class WireClient {
public:
	dbserver::net::Socket socket;
	uint32_t connection_id = 0;
	uint32_t server_capabilities = 0;
	dbserver::proto::MySqlError auth_error;
	bool deprecate_eof = true;
	bool Connect(uint16_t port, const std::string &password = "secret", bool eof = true,
	             const std::string &database = "", bool multiple_statements = true) {
		using namespace dbserver;
		socket = net::ConnectTcp("127.0.0.1", port, 3000);
		socket.SetTimeouts(5000, 5000);
		socket.SetNoDelay(true);
		uint8_t sequence = 0;
		auto payload = proto::FrameReader(socket, 64 * 1024 * 1024).Read(sequence);
		proto::ServerHandshake handshake;
		if (!proto::ParseHandshakePayload(payload, &handshake)) {
			return false;
		}
		connection_id = handshake.connectionId;
		server_capabilities = handshake.capabilities;
		proto::ClientHandshakeResponse response;
		response.capabilities = proto::kServerCapabilities;
		if (!multiple_statements) {
			response.capabilities &= ~proto::kCapabilityMultiStatements;
		}
		if (!eof) {
			response.capabilities &= ~proto::kCapabilityDeprecateEof;
		}
		deprecate_eof = eof;
		response.username = "root";
		response.authPlugin = "mysql_native_password";
		response.database = database;
		if (!password.empty()) {
			auto token = proto::ComputeNativeToken(password, handshake.scramble);
			response.authResponse.assign(reinterpret_cast<const char *>(token.data()), token.size());
		}
		proto::BuildHandshakeResponsePayload(response, &payload);
		proto::FrameWriter(socket).Write(payload, sequence);
		payload = proto::FrameReader(socket, 64 * 1024 * 1024).Read(sequence);
		if (!payload.empty() && payload[0] == 0xff) {
			proto::ParseErrorPayload(payload, true, &auth_error);
		}
		return !payload.empty() && payload[0] == 0;
	}

	void Send(uint8_t command, const std::string &sql = "") {
		std::vector<uint8_t> payload {command};
		payload.insert(payload.end(), sql.begin(), sql.end());
		uint8_t sequence = 0;
		dbserver::proto::FrameWriter(socket).Write(payload, sequence);
	}

	std::vector<Reply> ReadReplies() {
		using namespace dbserver::proto;
		uint8_t sequence = 1;
		auto read = [&] {
			return FrameReader(socket, 64 * 1024 * 1024).Read(sequence);
		};
		std::vector<Reply> replies;
		while (true) {
			Reply reply;
			auto payload = read();
			auto error = [&](const std::vector<uint8_t> &bytes) {
				MySqlError parsed;
				if (!ParseErrorPayload(bytes, true, &parsed)) {
					throw std::runtime_error("invalid test error reply");
				}
				reply.error = parsed.code;
				reply.message = parsed.message;
			};
			if (payload.empty()) {
				throw std::runtime_error("empty test reply");
			}
			if (payload[0] == 0xff) {
				error(payload);
			} else if (payload[0] == 0) {
				OkPacket ok;
				if (!ParseOkPayload(payload, &ok)) {
					throw std::runtime_error("invalid test OK reply");
				}
				reply.status = ok.statusFlags;
				reply.affected = ok.affectedRows;
			} else {
				size_t offset = 0;
				uint64_t count = 0;
				if (!ReadLenencInt(payload, &offset, &count) || count > 1000) {
					throw std::runtime_error("invalid test column count");
				}
				for (uint64_t col = 0; col < count; ++col) {
					ColumnDefinition column;
					if (!ParseColumnDefinitionPayload(read(), &column)) {
						throw std::runtime_error("invalid test column definition");
					}
					reply.columns.push_back(std::move(column));
				}
				if (!deprecate_eof) {
					uint16_t warnings;
					if (!ParseEofPayload(read(), &warnings, &reply.status)) {
						throw std::runtime_error("invalid metadata EOF");
					}
				}
				while (true) {
					payload = read();
					if (!payload.empty() && payload[0] == 0xff) {
						error(payload);
						break;
					}
					if (!payload.empty() && payload[0] == 0xfe && payload.size() < kMaxPayloadPerFrame) {
						uint16_t warnings;
						if (!ParseEofPayload(payload, &warnings, &reply.status)) {
							throw std::runtime_error("invalid result EOF");
						}
						break;
					}
					std::vector<std::optional<std::string>> row;
					if (reply.rows.size() >= 10000 || !ParseTextRowPayload(payload, count, &row)) {
						throw std::runtime_error("invalid or unbounded test rows");
					}
					reply.rows.push_back(std::move(row));
				}
			}
			bool more = !reply.error && (reply.status & kServerStatusMoreResultsExists);
			replies.push_back(std::move(reply));
			if (!more) {
				return replies;
			}
		}
	}
	std::vector<Reply> Query(const std::string &sql) {
		Send(3, sql);
		return ReadReplies();
	}
};
} // namespace mysql_test
