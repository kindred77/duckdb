#pragma once

#include <cstddef>
#include <atomic>
#include <cstdint>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// Keep Windows min/max macros out of the public C++ interface.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#else
#include <sys/socket.h>
#endif

namespace dbserver {
namespace net {

// 跨平台原生 socket 句柄：Windows = SOCKET，POSIX = int。
#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;
#endif

// 进程级 Winsock 初始化（POSIX 无操作）；任何 Socket 创建前调用一次即可。
void EnsureNetworkingInitialized();

class Socket {
public:
	Socket();
	explicit Socket(NativeSocket native);
	~Socket();

	Socket(const Socket &) = delete;
	Socket &operator=(const Socket &) = delete;

	Socket(Socket &&other) noexcept;
	Socket &operator=(Socket &&other) noexcept;

	// 读至多 size 字节；返回实际读到的字节数，0 = 对端已关闭/关断。
	// 出错抛 std::system_error。
	size_t Read(void *buf, size_t size);
	// 写完整 size 字节；出错抛 std::system_error（含对端关闭）。
	void WriteAll(const void *buf, size_t size);
	// 禁止收发；供优雅停机从其它线程打断阻塞中的读/写。
	void Shutdown();
	// 关闭并置为无效（幂等）。
	void Close();

	bool Valid() const {
		return native_ != kInvalidSocket;
	}
	NativeSocket Native() const {
		return native_;
	}

	// SO_RCVTIMEO / SO_SNDTIMEO，毫秒；0 = 禁用超时。
	void SetTimeouts(int recvTimeoutMs, int sendTimeoutMs);
	// TCP_NODELAY：结果集为大量小包，关闭 Nagle 降低交互延迟。
	void SetNoDelay(bool enabled);
	// Nonblocking liveness probe. Call only when no other thread reads this socket.
	bool PeerClosed() const;
	std::string PeerHost() const;

	// 释放所有权，返回原生句柄（调用方负责关闭）。
	NativeSocket Release();

private:
	NativeSocket native_;
	std::atomic<bool> shutdown_requested_ {false};
	int recv_timeout_ms_ = 0;
	int send_timeout_ms_ = 0;
};

// 客户端方向：TCP 连接对端（POSIX/Winsock 双实现，getaddrinfo 支持域名）；
// 失败抛 std::system_error。返回已连接 Socket（未设置读写超时）。
Socket ConnectTcp(const std::string &host, uint16_t port);

// 数据面方向：仅接受数值型 IPv4/IPv6，并把 connect 墙钟限制在 timeoutMs 内；
// 避免 DNS/NSS 和阻塞 connect 令查询取消或停机失去时间上界。
Socket ConnectTcp(const std::string &host, uint16_t port, int timeoutMs);

} // namespace net
} // namespace dbserver
