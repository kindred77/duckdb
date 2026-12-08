#include "dbserver/net/Listener.h"

#include <cerrno>
#include <cstring>
#include <system_error>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <cerrno>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#endif

namespace dbserver {
namespace net {

namespace {

int LastSocketError() {
#ifdef _WIN32
	return WSAGetLastError();
#else
	return errno;
#endif
}

// 阻塞式多路复用等待可读；返回 true = 可 accept，false = 超时/被中断。
bool WaitReadable(NativeSocket native, int timeoutMs) {
#ifdef _WIN32
	WSAPOLLFD pfd;
	pfd.fd = native;
	pfd.events = POLLIN;
	pfd.revents = 0;
	const int rc = WSAPoll(&pfd, 1, timeoutMs);
#else
	pollfd pfd;
	pfd.fd = native;
	pfd.events = POLLIN;
	pfd.revents = 0;
	const int rc = ::poll(&pfd, 1, timeoutMs);
#endif
	if (rc > 0) {
		return true;
	}
	if (rc == 0) {
		return false;
	}
#ifdef _WIN32
	if (WSAGetLastError() == WSAEINTR)
#else
	if (errno == EINTR)
#endif
	{
		return false;
	}
	throw std::system_error(LastSocketError(), std::generic_category(), "poll failed");
}

} // namespace

void Listener::Start(const std::string &host, uint16_t port, int backlog) {
	EnsureNetworkingInitialized();

	if (listenSocket_.Valid()) {
		throw std::system_error(EINVAL, std::generic_category(), "listener already started");
	}

#ifdef _WIN32
	NativeSocket native = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
	NativeSocket native = ::socket(AF_INET, SOCK_STREAM, 0);
#endif
	if (native == kInvalidSocket) {
		throw std::system_error(LastSocketError(), std::generic_category(), "socket failed");
	}
	listenSocket_ = Socket(native);

	int one = 1;
#ifdef _WIN32
	const int reuse_option = SO_EXCLUSIVEADDRUSE;
#else
	const int reuse_option = SO_REUSEADDR;
#endif
	if (setsockopt(native, SOL_SOCKET, reuse_option, reinterpret_cast<const char *>(&one), sizeof(one))) {
		throw std::system_error(LastSocketError(), std::generic_category(), "set listener address ownership failed");
	}

	sockaddr_in addr;
	std::memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	const std::string bindHost = host.empty() ? "0.0.0.0" : host;
	if (bindHost == "0.0.0.0" || bindHost == "*") {
		addr.sin_addr.s_addr = htonl(INADDR_ANY);
	} else if (bindHost == "127.0.0.1" || bindHost == "localhost") {
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	} else {
#ifdef _WIN32
		if (inet_pton(AF_INET, bindHost.c_str(), &addr.sin_addr) != 1)
#else
		if (::inet_pton(AF_INET, bindHost.c_str(), &addr.sin_addr) != 1)
#endif
		{
			throw std::system_error(EINVAL, std::generic_category(), "invalid listen address: " + bindHost);
		}
	}

	if (::bind(native, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
		throw std::system_error(LastSocketError(), std::generic_category(),
		                        "bind failed on port " + std::to_string(port));
	}
	if (::listen(native, backlog) != 0) {
		throw std::system_error(LastSocketError(), std::generic_category(), "listen failed");
	}

	if (0 == port) {
		sockaddr_in bound;
#ifdef _WIN32
		int boundLen = sizeof(bound);
#else
		socklen_t boundLen = sizeof(bound);
#endif
		std::memset(&bound, 0, sizeof(bound));
		if (::getsockname(native, reinterpret_cast<sockaddr *>(&bound), &boundLen) != 0) {
			throw std::system_error(LastSocketError(), std::generic_category(),
			                        "getsockname failed for ephemeral listener");
		}
		port_ = ntohs(bound.sin_port);
	} else {
		port_ = port;
	}
	stopped_.store(false);
}

void Listener::Stop() {
	stopped_.store(true);
}

void Listener::Close() {
	Stop();
	listenSocket_.Close();
}

Socket Listener::Accept() {
	while (!stopped_.load()) {
		if (!listenSocket_.Valid()) {
			return Socket();
		}
		if (!WaitReadable(listenSocket_.Native(), 200)) {
			continue;
		}

		sockaddr_storage peer;
#ifdef _WIN32
		int peerLen = sizeof(peer);
#else
		socklen_t peerLen = sizeof(peer);
#endif
		const NativeSocket client = ::accept(listenSocket_.Native(), reinterpret_cast<sockaddr *>(&peer), &peerLen);
		if (client == kInvalidSocket) {
			const int err = LastSocketError();
#ifdef _WIN32
			if (err == WSAEINTR || err == WSAECONNABORTED)
#else
			if (err == EINTR || err == ECONNABORTED)
#endif
			{
				continue;
			}
			throw std::system_error(err, std::generic_category(), "accept failed");
		}
		return Socket(client);
	}
	return Socket();
}

} // namespace net
} // namespace dbserver
