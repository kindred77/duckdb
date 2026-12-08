#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/net/Socket.h"
#include "common/proto/MySqlResultSet.h"
#include "dbclient/session/QueryEvents.h"

namespace dbclient {
namespace session {

class MySqlConnection {
public:
	MySqlConnection() = default;
	~MySqlConnection();

	MySqlConnection(const MySqlConnection &) = delete;
	MySqlConnection &operator=(const MySqlConnection &) = delete;

	// 连接 + 握手 + 认证；失败返回 false 并填充 error。
	bool Connect(const std::string &host, uint16_t port, const std::string &user, const std::string &password,
	             const std::string &database, std::string *error, int numericConnectTimeoutMs = 0);

	// 同步执行查询；结果以有界行批交付，consumer 回调与本调用同线程。
	QueryOutcome ExecuteQuery(const std::string &sql, ResultConsumer &consumer);

	void Quit();
	bool Connected() const {
		return socket_.Valid();
	}

	// Positive connect timeout requires a numeric host; the monitor reuses this actual peer.
	const std::string &PeerHost() const {
		return peerHost_;
	}

	const std::string &ServerVersion() const {
		return serverVersion_;
	}

	uint32_t ConnectionId() const {
		return connectionId_;
	}

	void SetCommandTimeouts(int recvTimeoutMs, int sendTimeoutMs) {
		socket_.SetTimeouts(recvTimeoutMs, sendTimeoutMs);
	}

private:
	bool SendCommand(uint8_t command, const std::string &payload);
	bool ReadPacket(std::vector<uint8_t> *out, uint8_t *expectedSeq, std::string *error,
	                QueryError::Origin *errorOrigin);

	dbserver::net::Socket socket_;
	bool deprecateEof_ = true;
	uint32_t connectionId_ = 0;
	std::string serverVersion_;
	std::string peerHost_;
};

} // namespace session
} // namespace dbclient
