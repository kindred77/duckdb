#include "common/proto/MySqlPacket.h"

#include <algorithm>
#include <cstring>

namespace dbserver {
namespace proto {

namespace {

void AppendUint16LE(uint16_t value, std::vector<uint8_t> *out) {
	out->push_back(static_cast<uint8_t>(value & 0xFF));
	out->push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
}

void AppendUint32LE(uint32_t value, std::vector<uint8_t> *out) {
	for (int i = 0; i < 4; ++i) {
		out->push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFF));
	}
}

} // namespace

bool ParsePacketHeader(const uint8_t *header, PacketHeader *out) {
	if (header == nullptr || out == nullptr) {
		return false;
	}
	out->length = static_cast<uint32_t>(header[0]) | (static_cast<uint32_t>(header[1]) << 8) |
	              (static_cast<uint32_t>(header[2]) << 16);
	out->seq = header[3];
	return true;
}

void EncodePacket(uint8_t *seq, const uint8_t *payload, size_t length, std::vector<uint8_t> *out) {
	size_t offset = 0;
	size_t chunk = 0;
	do {
		chunk = length - offset;
		if (chunk > kMaxPayloadPerFrame) {
			chunk = kMaxPayloadPerFrame;
		}
		out->push_back(static_cast<uint8_t>(chunk & 0xFF));
		out->push_back(static_cast<uint8_t>((chunk >> 8) & 0xFF));
		out->push_back(static_cast<uint8_t>((chunk >> 16) & 0xFF));
		out->push_back(*seq);
		if (chunk > 0) {
			out->insert(out->end(), payload + offset, payload + offset + chunk);
		}
		offset += chunk;
		++*seq;
	} while (chunk == kMaxPayloadPerFrame);
}

bool ReadUint16LE(const std::vector<uint8_t> &data, size_t *offset, uint16_t *out) {
	if (*offset > data.size() || data.size() - *offset < 2) {
		return false;
	}
	*out = static_cast<uint16_t>(data[*offset]) | static_cast<uint16_t>(data[*offset + 1] << 8);
	*offset += 2;
	return true;
}

bool ReadUint32LE(const std::vector<uint8_t> &data, size_t *offset, uint32_t *out) {
	if (*offset > data.size() || data.size() - *offset < 4) {
		return false;
	}
	*out = static_cast<uint32_t>(data[*offset]) | (static_cast<uint32_t>(data[*offset + 1]) << 8) |
	       (static_cast<uint32_t>(data[*offset + 2]) << 16) | (static_cast<uint32_t>(data[*offset + 3]) << 24);
	*offset += 4;
	return true;
}

bool ReadLenencInt(const std::vector<uint8_t> &data, size_t *offset, uint64_t *out) {
	if (*offset >= data.size()) {
		return false;
	}
	const uint8_t first = data[*offset];
	if (first < 0xFB) {
		*out = first;
		++*offset;
		return true;
	}
	if (first == 0xFC) {
		++*offset;
		uint16_t v;
		if (!ReadUint16LE(data, offset, &v)) {
			return false;
		}
		*out = v;
		return true;
	}
	if (first == 0xFD) {
		if (*offset > data.size() || data.size() - *offset < 4) {
			return false;
		}
		*out = static_cast<uint32_t>(data[*offset + 1]) | (static_cast<uint32_t>(data[*offset + 2]) << 8) |
		       (static_cast<uint32_t>(data[*offset + 3]) << 16);
		*offset += 4;
		return true;
	}
	if (first == 0xFE) {
		++*offset;
		uint32_t lo, hi;
		if (!ReadUint32LE(data, offset, &lo) || !ReadUint32LE(data, offset, &hi)) {
			return false;
		}
		*out = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
		return true;
	}
	return false; // 0xFB = NULL，仅行值场景合法
}

bool ReadLenencString(const std::vector<uint8_t> &data, size_t *offset, std::string *out) {
	uint64_t length = 0;
	if (!ReadLenencInt(data, offset, &length)) {
		return false;
	}
	if (*offset > data.size() || length > data.size() - *offset) {
		return false;
	}
	out->assign(reinterpret_cast<const char *>(data.data() + *offset), static_cast<size_t>(length));
	*offset += static_cast<size_t>(length);
	return true;
}

bool ReadNulString(const std::vector<uint8_t> &data, size_t *offset, std::string *out) {
	if (*offset >= data.size()) {
		return false;
	}
	const auto end = std::find(data.begin() + *offset, data.end(), 0);
	if (end == data.end()) {
		return false;
	}
	out->assign(data.begin() + *offset, end);
	*offset = static_cast<size_t>(end - data.begin()) + 1;
	return true;
}

void AppendLenencInt(uint64_t value, std::vector<uint8_t> *out) {
	auto size = LenencIntSize(value);
	if (size == 1) {
		out->push_back(static_cast<uint8_t>(value));
	} else if (size == 3) {
		out->push_back(0xFC);
		AppendUint16LE(static_cast<uint16_t>(value), out);
	} else if (size == 4) {
		out->push_back(0xFD);
		out->push_back(static_cast<uint8_t>(value & 0xFF));
		out->push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
		out->push_back(static_cast<uint8_t>((value >> 16) & 0xFF));
	} else {
		out->push_back(0xFE);
		AppendUint32LE(static_cast<uint32_t>(value & 0xFFFFFFFF), out);
		AppendUint32LE(static_cast<uint32_t>(value >> 32), out);
	}
}

void AppendLenencString(const std::string &value, std::vector<uint8_t> *out) {
	AppendLenencInt(value.size(), out);
	if (!value.empty()) {
		out->insert(out->end(), value.begin(), value.end());
	}
}

void AppendNulString(const std::string &value, std::vector<uint8_t> *out) {
	if (!value.empty()) {
		out->insert(out->end(), value.begin(), value.end());
	}
	out->push_back(0);
}

} // namespace proto
} // namespace dbserver
