#include "common/proto/MySqlFrames.h"
#include "common/proto/MySqlPacket.h"
#include <algorithm>
#include <system_error>

namespace dbserver::proto {
namespace {
void ReadExact(net::Socket &socket, void *buffer, size_t size) {
	auto bytes = static_cast<uint8_t *>(buffer);
	size_t read = 0;
	while (read < size) {
		auto count = socket.Read(bytes + read, size - read);
		if (!count) {
			throw std::system_error(std::make_error_code(std::errc::connection_reset),
			                        "peer closed during MySQL packet");
		}
		read += count;
	}
}
} // namespace

bool FramePayloadFits(uint64_t accumulated, uint32_t frame_length, uint64_t limit) {
	return accumulated <= limit && frame_length <= limit - accumulated;
}

std::vector<uint8_t> FrameReader::Read(uint8_t &sequence) {
	std::vector<uint8_t> payload;
	Read(sequence, payload);
	return payload;
}

void FrameReader::Read(uint8_t &sequence, std::vector<uint8_t> &payload) {
	payload.clear();
	while (true) {
		uint8_t header[4];
		ReadExact(socket, header, sizeof(header));
		PacketHeader parsed;
		ParsePacketHeader(header, &parsed);
		if (parsed.seq != sequence) {
			throw FrameError("MySQL packet sequence mismatch");
		}
		if (!FramePayloadFits(payload.size(), parsed.length, max_bytes) ||
		    !FramePayloadFits(payload.size(), parsed.length, payload.max_size())) {
			throw FrameError("MySQL packet exceeds limit");
		}
		++sequence;
		auto old_size = payload.size();
		payload.resize(old_size + parsed.length);
		if (parsed.length) {
			ReadExact(socket, payload.data() + old_size, parsed.length);
		}
		if (parsed.length < kMaxPayloadPerFrame) {
			return;
		}
	}
}

void FrameWriter::Write(std::span<const uint8_t> payload, uint8_t &sequence) {
	size_t offset = 0;
	size_t length;
	do {
		length = std::min(payload.size() - offset, size_t(kMaxPayloadPerFrame));
		uint8_t header[] = {uint8_t(length), uint8_t(length >> 8), uint8_t(length >> 16), sequence++};
		socket.WriteAll(header, sizeof(header));
		if (length) {
			socket.WriteAll(payload.data() + offset, length);
		}
		offset += length;
	} while (length == kMaxPayloadPerFrame);
}
} // namespace dbserver::proto
