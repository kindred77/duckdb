#pragma once

#include "common/net/Socket.h"
#include <span>
#include <stdexcept>
#include <vector>

namespace dbserver::proto {
// Check before allocation; subtraction avoids overflow at the logical-packet limit.
bool FramePayloadFits(uint64_t accumulated, uint32_t frame_length, uint64_t limit);

class FrameError : public std::runtime_error {
public:
	using std::runtime_error::runtime_error;
};

// A malformed or interrupted packet is terminal: its socket must be closed.
class FrameReader {
public:
	FrameReader(net::Socket &socket, uint64_t max_bytes) : socket(socket), max_bytes(max_bytes) {
	}
	std::vector<uint8_t> Read(uint8_t &sequence);
	void Read(uint8_t &sequence, std::vector<uint8_t> &payload);

private:
	net::Socket &socket;
	uint64_t max_bytes;
};

class FrameWriter {
public:
	explicit FrameWriter(net::Socket &socket) : socket(socket) {
	}
	void Write(std::span<const uint8_t> payload, uint8_t &sequence);

private:
	net::Socket &socket;
};
} // namespace dbserver::proto
