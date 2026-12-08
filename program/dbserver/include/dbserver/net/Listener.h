#pragma once

#include <atomic>
#include <cstdint>
#include <string>

#include "common/net/Socket.h"

namespace dbserver {
namespace net {

class Listener {
public:
	// bind + listen；失败抛 std::system_error。host 为空则监听所有网卡。
	void Start(const std::string &host, uint16_t port, int backlog = 128);
	// 停止接受新连接（幂等，可跨线程调用）；已接受的连接不受影响。
	void Stop();
	// Only the owner calls Close after the accept loop has joined.
	void Close();
	// 阻塞等待新连接；Stop() 后返回无效 Socket（Valid() == false）。
	Socket Accept();
	uint16_t Port() const {
		return port_;
	}

private:
	Socket listenSocket_;
	std::atomic<bool> stopped_ {false};
	uint16_t port_ {0};
};

} // namespace net
} // namespace dbserver
