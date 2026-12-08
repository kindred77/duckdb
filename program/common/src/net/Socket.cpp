#include "common/net/Socket.h"

#include <cstring>
#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>
#include <system_error>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <csignal>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <cstring>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <poll.h>
#endif

namespace dbserver {
namespace net {

namespace {

#ifdef _WIN32
// WSAStartup 进程级一次初始化；服务器生命周期内不 WSACleanup（进程退出即回收）。
void EnsureWsaStarted() {
	static std::once_flag flag;
	std::call_once(flag, []() {
		WSADATA data;
		const int rc = WSAStartup(MAKEWORD(2, 2), &data);
		if (rc != 0) {
			throw std::system_error(rc, std::generic_category(), "WSAStartup failed");
		}
	});
}
#endif

int LastSocketError() {
#ifdef _WIN32
	return WSAGetLastError();
#else
	return errno;
#endif
}

std::system_error MakeSocketError(const std::string &what) {
	return std::system_error(LastSocketError(), std::generic_category(), what);
}

// Parse strict IPv4/IPv6 literals without DNS/NSS. Hostnames and scoped IPv6
// addresses use getaddrinfo only in the unbounded hostname overload.
bool ParseNumericHost(const std::string &host, sockaddr_storage &storage, int &length) {
#ifdef _WIN32
	IN_ADDR v4;
	if (InetPtonA(AF_INET, host.c_str(), &v4) == 1) {
		auto *addr = reinterpret_cast<sockaddr_in *>(&storage);
		std::memset(addr, 0, sizeof(*addr));
		addr->sin_family = AF_INET;
		addr->sin_addr = v4;
		length = static_cast<int>(sizeof(*addr));
		return true;
	}
	IN6_ADDR v6;
	if (InetPtonA(AF_INET6, host.c_str(), &v6) == 1) {
		auto *addr = reinterpret_cast<sockaddr_in6 *>(&storage);
		std::memset(addr, 0, sizeof(*addr));
		addr->sin6_family = AF_INET6;
		addr->sin6_addr = v6;
		length = static_cast<int>(sizeof(*addr));
		return true;
	}
#else
	in_addr v4;
	if (inet_pton(AF_INET, host.c_str(), &v4) == 1) {
		auto *addr = reinterpret_cast<sockaddr_in *>(&storage);
		std::memset(addr, 0, sizeof(*addr));
		addr->sin_family = AF_INET;
		addr->sin_addr = v4;
		length = static_cast<int>(sizeof(*addr));
		return true;
	}
	in6_addr v6;
	if (inet_pton(AF_INET6, host.c_str(), &v6) == 1) {
		auto *addr = reinterpret_cast<sockaddr_in6 *>(&storage);
		std::memset(addr, 0, sizeof(*addr));
		addr->sin6_family = AF_INET6;
		addr->sin6_addr = v6;
		length = static_cast<int>(sizeof(*addr));
		return true;
	}
#endif
	return false;
}

void SetNumericPort(sockaddr_storage &storage, uint16_t port) {
	if (storage.ss_family == AF_INET) {
		reinterpret_cast<sockaddr_in *>(&storage)->sin_port = htons(port);
	} else if (storage.ss_family == AF_INET6) {
		reinterpret_cast<sockaddr_in6 *>(&storage)->sin6_port = htons(port);
	}
}

Socket ConnectNumericWithTimeout(const std::string &host, uint16_t port, int timeoutMs) {
	if (timeoutMs <= 0) {
		throw std::invalid_argument("connect timeout must be positive");
	}
	sockaddr_storage storage {};
	int length = 0;
	if (!ParseNumericHost(host, storage, length)) {
		throw std::invalid_argument("bounded TCP connect requires a numeric IPv4/IPv6 address");
	}
	SetNumericPort(storage, port);
	const auto *address = reinterpret_cast<const sockaddr *>(&storage);
#ifdef _WIN32
	SOCKET native = socket(storage.ss_family, SOCK_STREAM, IPPROTO_TCP);
	if (native == INVALID_SOCKET) {
		throw MakeSocketError("socket creation failed");
	}
	u_long nonblocking = 1;
	if (ioctlsocket(native, FIONBIO, &nonblocking) != 0) {
		const auto error = MakeSocketError("enable nonblocking connect failed");
		closesocket(native);
		throw error;
	}
	const int connectResult = ::connect(native, address, length);
	const int connectError = 0 == connectResult ? 0 : LastSocketError();
	const bool pending = connectError == WSAEWOULDBLOCK || connectError == WSAEINPROGRESS || connectError == WSAEINVAL;
#else
	int native = ::socket(storage.ss_family, SOCK_STREAM, IPPROTO_TCP);
	if (native < 0) {
		throw MakeSocketError("socket creation failed");
	}
	const int originalFlags = fcntl(native, F_GETFL, 0);
	if (originalFlags < 0 || fcntl(native, F_SETFL, originalFlags | O_NONBLOCK) < 0) {
		const auto error = MakeSocketError("enable nonblocking connect failed");
		::close(native);
		throw error;
	}
	const int connectResult = ::connect(native, address, static_cast<socklen_t>(length));
	const int connectError = 0 == connectResult ? 0 : LastSocketError();
	const bool pending = connectError == EINPROGRESS;
#endif
	int socketError = connectError;
	bool connected = 0 == connectResult;
	if (!connected && pending) {
		fd_set writeSet;
		fd_set errorSet;
		FD_ZERO(&writeSet);
		FD_ZERO(&errorSet);
		FD_SET(native, &writeSet);
		FD_SET(native, &errorSet);
		timeval timeout {timeoutMs / 1000, (timeoutMs % 1000) * 1000};
		const int selected = select(static_cast<int>(native + 1), nullptr, &writeSet, &errorSet, &timeout);
		if (selected > 0) {
#ifdef _WIN32
			int errorLength = sizeof(socketError);
			if (getsockopt(native, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&socketError), &errorLength) == 0)
#else
			socklen_t errorLength = sizeof(socketError);
			if (getsockopt(native, SOL_SOCKET, SO_ERROR, &socketError, &errorLength) == 0)
#endif
			{
				connected = 0 == socketError;
			}
		} else if (selected == 0) {
			socketError = static_cast<int>(std::errc::timed_out);
		} else {
			socketError = LastSocketError();
		}
	}
	if (connected) {
#ifdef _WIN32
		u_long blocking = 0;
		if (ioctlsocket(native, FIONBIO, &blocking) == 0)
#else
		if (fcntl(native, F_SETFL, originalFlags) == 0)
#endif
		{
			return Socket(native);
		}
		socketError = LastSocketError();
	}
#ifdef _WIN32
	closesocket(native);
#else
	::close(native);
#endif
	throw std::system_error(socketError, std::generic_category(),
	                        "bounded connect failed to " + host + ":" + std::to_string(port));
}

} // namespace

void EnsureNetworkingInitialized() {
#ifdef _WIN32
	EnsureWsaStarted();
#else
	static std::once_flag flag;
	std::call_once(flag, []() {
		struct sigaction action {};
		action.sa_handler = SIG_IGN;
		sigemptyset(&action.sa_mask);
		if (sigaction(SIGPIPE, &action, nullptr) != 0) {
			throw MakeSocketError("ignore SIGPIPE failed");
		}
	});
#endif
}

Socket ConnectTcp(const std::string &host, uint16_t port) {
	EnsureNetworkingInitialized();
	const std::string portStr = std::to_string(port);

	sockaddr_storage numericAddress;
	int numericLength = 0;
	if (ParseNumericHost(host, numericAddress, numericLength)) {
		SetNumericPort(numericAddress, port);
		const auto *address = reinterpret_cast<const sockaddr *>(&numericAddress);
#ifdef _WIN32
		SOCKET native = socket(numericAddress.ss_family, SOCK_STREAM, IPPROTO_TCP);
		if (native != INVALID_SOCKET && ::connect(native, address, numericLength) == 0) {
			return Socket(native);
		}
		if (native != INVALID_SOCKET) {
			closesocket(native);
		}
#else
		int native = ::socket(numericAddress.ss_family, SOCK_STREAM, IPPROTO_TCP);
		if (native >= 0 && ::connect(native, address, static_cast<socklen_t>(numericLength)) == 0) {
			return Socket(native);
		}
		if (native >= 0) {
			::close(native);
		}
#endif
		throw MakeSocketError("connect failed to " + host + ":" + portStr);
	}
#ifdef _WIN32
	addrinfo hints {};
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_protocol = IPPROTO_TCP;
	addrinfo *result = nullptr;
	const int rc = getaddrinfo(host.c_str(), portStr.c_str(), &hints, &result);
	if (rc != 0) {
		throw std::system_error(rc, std::generic_category(), "getaddrinfo failed for " + host);
	}
	SOCKET native = INVALID_SOCKET;
	for (addrinfo *ai = result; ai != nullptr; ai = ai->ai_next) {
		native = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (native == INVALID_SOCKET) {
			continue;
		}
		if (::connect(native, ai->ai_addr, static_cast<int>(ai->ai_addrlen)) == 0) {
			break;
		}
		closesocket(native);
		native = INVALID_SOCKET;
	}
	freeaddrinfo(result);
	if (native == INVALID_SOCKET) {
		throw std::system_error(LastSocketError(), std::generic_category(),
		                        "connect failed to " + host + ":" + portStr);
	}
	return Socket(native);
#else
	addrinfo hints {};
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	addrinfo *result = nullptr;
	const int rc = getaddrinfo(host.c_str(), portStr.c_str(), &hints, &result);
	if (rc != 0) {
		throw std::system_error(EINVAL, std::generic_category(),
		                        "getaddrinfo failed for " + host + ": " + gai_strerror(rc));
	}
	int native = -1;
	for (addrinfo *ai = result; ai != nullptr; ai = ai->ai_next) {
		native = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (native < 0) {
			continue;
		}
		if (::connect(native, ai->ai_addr, ai->ai_addrlen) == 0) {
			break;
		}
		::close(native);
		native = -1;
	}
	freeaddrinfo(result);
	if (native < 0) {
		throw std::system_error(LastSocketError(), std::generic_category(),
		                        "connect failed to " + host + ":" + portStr);
	}
	return Socket(native);
#endif
}

Socket ConnectTcp(const std::string &host, uint16_t port, int timeoutMs) {
	EnsureNetworkingInitialized();
	return ConnectNumericWithTimeout(host, port, timeoutMs);
}

Socket::Socket() : native_(kInvalidSocket) {
}

Socket::Socket(NativeSocket native) : native_(native) {
	try {
		SetTimeouts(0, 0);
	} catch (...) {
		Close();
		throw;
	}
}

Socket::~Socket() {
	Close();
}

Socket::Socket(Socket &&other) noexcept : native_(other.native_) {
	shutdown_requested_.store(other.shutdown_requested_.load());
	recv_timeout_ms_ = other.recv_timeout_ms_;
	send_timeout_ms_ = other.send_timeout_ms_;
	other.native_ = kInvalidSocket;
}

Socket &Socket::operator=(Socket &&other) noexcept {
	if (this != &other) {
		Close();
		native_ = other.native_;
		shutdown_requested_.store(other.shutdown_requested_.load());
		recv_timeout_ms_ = other.recv_timeout_ms_;
		send_timeout_ms_ = other.send_timeout_ms_;
		other.native_ = kInvalidSocket;
	}
	return *this;
}

size_t Socket::Read(void *buf, size_t size) {
	if (!Valid()) {
		throw std::system_error(EBADF, std::generic_category(), "read on closed socket");
	}
	if (size == 0) {
		return 0;
	}
	using Clock = std::chrono::steady_clock;
	auto deadline =
	    recv_timeout_ms_ ? Clock::now() + std::chrono::milliseconds(recv_timeout_ms_) : Clock::time_point::max();
	while (true) {
		if (shutdown_requested_.load()) {
			return 0;
		}
#ifdef _WIN32
		const int rc =
		    recv(native_, static_cast<char *>(buf), static_cast<int>(size > 0x7FFFFFFF ? 0x7FFFFFFF : size), 0);
#else
		const ssize_t rc = ::recv(native_, buf, size, 0);
#endif
		if (rc > 0) {
			return static_cast<size_t>(rc);
		}
		if (rc == 0) {
			return 0; // 对端关闭
		}
		const int err = LastSocketError();
#ifdef _WIN32
		if (err == WSAEINTR)
			continue;
		if (err == WSAEWOULDBLOCK || err == WSAETIMEDOUT)
#else
		if (err == EINTR)
			continue;
		if (err == EAGAIN || err == EWOULDBLOCK)
#endif
		{
			if (deadline == Clock::time_point::max() || Clock::now() < deadline) {
				continue;
			}
			throw std::system_error(std::make_error_code(std::errc::timed_out), "socket receive timeout");
		}
		throw MakeSocketError("recv failed");
	}
}

void Socket::WriteAll(const void *buf, size_t size) {
	const auto *bytes = static_cast<const char *>(buf);
	size_t written = 0;
	while (written < size) {
		if (shutdown_requested_.load()) {
			throw std::system_error(std::make_error_code(std::errc::operation_canceled), "socket shut down");
		}
		const size_t chunk = size - written;
#ifdef _WIN32
		const int rc = send(native_, bytes + written, static_cast<int>(chunk > 0x7FFFFFFF ? 0x7FFFFFFF : chunk), 0);
#else
		const ssize_t rc = ::send(native_, bytes + written, chunk, MSG_NOSIGNAL);
#endif
		if (rc > 0) {
			written += static_cast<size_t>(rc);
			continue;
		}
		if (rc == 0) {
			throw std::system_error(std::make_error_code(std::errc::connection_reset), "zero byte socket send");
		}
		const int err = LastSocketError();
#ifdef _WIN32
		if (err == WSAEINTR)
#else
		if (err == EINTR)
#endif
		{
			continue;
		}
		throw MakeSocketError("send failed");
	}
}

void Socket::Shutdown() {
	shutdown_requested_.store(true);
	if (!Valid()) {
		return;
	}
#ifdef _WIN32
	::shutdown(native_, SD_BOTH);
#else
	::shutdown(native_, SHUT_RDWR);
#endif
}

void Socket::Close() {
	if (!Valid()) {
		return;
	}
#ifdef _WIN32
	closesocket(native_);
#else
	::close(native_);
#endif
	native_ = kInvalidSocket;
}

void Socket::SetTimeouts(int recvTimeoutMs, int sendTimeoutMs) {
	if (recvTimeoutMs < 0 || sendTimeoutMs < 0) {
		throw std::invalid_argument("socket timeouts must be nonnegative");
	}
	if (!Valid()) {
		return;
	}
	// A short internal receive wait lets Shutdown stop a reader without a cross-thread close.
	// The caller's logical timeout is tracked separately; zero remains unlimited.
	int receive_wait_ms = recvTimeoutMs ? std::min(recvTimeoutMs, 100) : 100;
#ifdef _WIN32
	DWORD recvTimeout = static_cast<DWORD>(receive_wait_ms);
	DWORD sendTimeout = static_cast<DWORD>(sendTimeoutMs);
	if (setsockopt(native_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&recvTimeout),
	               sizeof(recvTimeout)) ||
	    setsockopt(native_, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&sendTimeout),
	               sizeof(sendTimeout))) {
		throw MakeSocketError("set socket timeouts failed");
	}
#else
	timeval recvTimeout {receive_wait_ms / 1000, (receive_wait_ms % 1000) * 1000};
	timeval sendTimeout {sendTimeoutMs / 1000, (sendTimeoutMs % 1000) * 1000};
	if (setsockopt(native_, SOL_SOCKET, SO_RCVTIMEO, &recvTimeout, sizeof(recvTimeout)) ||
	    setsockopt(native_, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, sizeof(sendTimeout))) {
		throw MakeSocketError("set socket timeouts failed");
	}
#endif
	recv_timeout_ms_ = recvTimeoutMs;
	send_timeout_ms_ = sendTimeoutMs;
}

void Socket::SetNoDelay(bool enabled) {
	if (!Valid()) {
		return;
	}
	const int flag = enabled ? 1 : 0;
#ifdef _WIN32
	setsockopt(native_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&flag), sizeof(flag));
#else
	setsockopt(native_, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));
#endif
}

bool Socket::PeerClosed() const {
	if (!Valid()) {
		return true;
	}
#ifdef _WIN32
	WSAPOLLFD descriptor {native_, POLLIN, 0};
	auto ready = WSAPoll(&descriptor, 1, 0);
#else
	pollfd descriptor {native_, POLLIN, 0};
	auto ready = ::poll(&descriptor, 1, 0);
#endif
	if (ready == 0) {
		return false;
	}
	if (ready < 0) {
#ifdef _WIN32
		return WSAGetLastError() != WSAEINTR;
#else
		return errno != EINTR;
#endif
	}
	if (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) {
		return true;
	}
	if (!(descriptor.revents & POLLIN)) {
		return false;
	}
	char byte;
#ifdef _WIN32
	return ::recv(native_, &byte, 1, MSG_PEEK) <= 0;
#else
	auto count = ::recv(native_, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
	return count == 0 || (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
#endif
}

NativeSocket Socket::Release() {
	const NativeSocket native = native_;
	native_ = kInvalidSocket;
	return native;
}

std::string Socket::PeerHost() const {
	sockaddr_storage address {};
#ifdef _WIN32
	int length = sizeof(address);
#else
	socklen_t length = sizeof(address);
#endif
	if (::getpeername(native_, reinterpret_cast<sockaddr *>(&address), &length)) {
		throw MakeSocketError("get peer address failed");
	}
	char host[NI_MAXHOST];
	if (::getnameinfo(reinterpret_cast<const sockaddr *>(&address), length, host, sizeof(host), nullptr, 0,
	                  NI_NUMERICHOST)) {
		throw std::runtime_error("cannot format numeric peer address");
	}
	return host;
}

} // namespace net
} // namespace dbserver
