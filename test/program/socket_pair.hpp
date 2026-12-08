#pragma once

#include "common/net/Socket.h"
#include <stdexcept>
#ifndef _WIN32
#include <netinet/in.h>
#endif

namespace mysql_test {
struct SocketPair {
	dbserver::net::Socket client;
	dbserver::net::Socket server;

	SocketPair() {
		using namespace dbserver::net;
		EnsureNetworkingInitialized();
		Socket listener(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
		sockaddr_in address {};
		address.sin_family = AF_INET;
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (!listener.Valid() || ::bind(listener.Native(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) ||
		    ::listen(listener.Native(), 1)) {
			throw std::runtime_error("cannot create loopback listener");
		}
#ifdef _WIN32
		int length = sizeof(address);
#else
		socklen_t length = sizeof(address);
#endif
		if (::getsockname(listener.Native(), reinterpret_cast<sockaddr *>(&address), &length)) {
			throw std::runtime_error("cannot read loopback port");
		}
		client = ConnectTcp("127.0.0.1", ntohs(address.sin_port), 5000);
		server = Socket(::accept(listener.Native(), nullptr, nullptr));
		if (!server.Valid()) {
			throw std::runtime_error("loopback accept failed");
		}
		client.SetTimeouts(5000, 5000);
		server.SetTimeouts(5000, 5000);
	}
};
} // namespace mysql_test
