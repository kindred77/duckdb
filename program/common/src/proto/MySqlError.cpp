#include "common/proto/MySqlError.h"

#include "common/proto/MySqlPacket.h"

namespace dbserver {
namespace proto {

void BuildErrorPayload(const MySqlError &error, bool protocol41, std::vector<uint8_t> *out) {
	out->clear();
	out->push_back(0xFF);
	out->push_back(static_cast<uint8_t>(error.code & 0xFF));
	out->push_back(static_cast<uint8_t>((error.code >> 8) & 0xFF));
	if (protocol41) {
		out->push_back('#');
		// SQLSTATE 固定 5 字节；短则补 '0'，长则截断。
		for (size_t i = 0; i < 5; ++i) {
			out->push_back(i < error.sqlState.size() ? static_cast<uint8_t>(error.sqlState[i])
			                                         : static_cast<uint8_t>('0'));
		}
	}
	if (!error.message.empty()) {
		out->insert(out->end(), error.message.begin(), error.message.end());
	}
}

bool ParseErrorPayload(const std::vector<uint8_t> &payload, bool protocol41, MySqlError *out) {
	if (payload.size() < 3 || payload[0] != 0xFF) {
		return false;
	}
	size_t offset = 1;
	uint16_t code = 0;
	if (!ReadUint16LE(payload, &offset, &code)) {
		return false;
	}
	MySqlError error;
	error.code = code;
	if (protocol41) {
		if (payload.size() < offset + 6 || payload[offset] != '#') {
			return false;
		}
		error.sqlState.assign(reinterpret_cast<const char *>(payload.data() + offset + 1), 5);
		offset += 6;
	}
	if (offset < payload.size()) {
		error.message.assign(reinterpret_cast<const char *>(payload.data() + offset), payload.size() - offset);
	}
	*out = std::move(error);
	return true;
}

} // namespace proto
} // namespace dbserver
