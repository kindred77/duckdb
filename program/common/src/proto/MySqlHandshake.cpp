#include "common/proto/MySqlHandshake.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <stdexcept>

#include "common/proto/MySqlPacket.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
// bcrypt.h 不自含 NTSTATUS/LONG 等基础类型，必须先包含 windows.h。
#include <windows.h>
#include <bcrypt.h>
#else
#include <fcntl.h>
#include <sys/random.h>
#include <unistd.h>
#endif

namespace dbserver {
namespace proto {

namespace {

void AppendUint32LE(uint32_t value, std::vector<uint8_t> *out) {
	for (int i = 0; i < 4; ++i) {
		out->push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFF));
	}
}

} // namespace

std::string GenerateScramble() {
	std::string scramble(20, '\0');
#ifdef _WIN32
	// BCryptGenRandom：加密安全随机源（mt19937 等 PRNG 不应用于认证挑战值）。
	if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(scramble.data()), 20, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
		throw std::runtime_error("BCryptGenRandom failed");
	}
#else
	// Linux getrandom（glibc 2.25+）；失败时拒绝连接（fail-closed）。
	size_t got = 0;
	while (got < scramble.size()) {
		const ssize_t n = getrandom(scramble.data() + got, scramble.size() - got, 0);
		if (n <= 0) {
			if (n < 0 && errno == EINTR) {
				continue;
			}
			throw std::runtime_error("getrandom failed");
		}
		got += static_cast<size_t>(n);
	}
#endif
	return scramble;
}

void BuildHandshakePayload(const std::string &serverVersion, uint32_t connectionId, const std::string &scramble20,
                           std::vector<uint8_t> *out) {
	out->clear();
	out->push_back(10); // 协议版本 V10
	AppendNulString(serverVersion, out);
	for (int i = 0; i < 4; ++i) {
		out->push_back(static_cast<uint8_t>((connectionId >> (8 * i)) & 0xFF));
	}
	// auth-plugin-data-part-1（8 字节；scramble 不足 8 时补零）
	const size_t scrambleLen = scramble20.size() < 20 ? scramble20.size() : 20;
	const size_t part1Len = scrambleLen < 8 ? scrambleLen : 8;
	out->insert(out->end(), scramble20.begin(), scramble20.begin() + part1Len);
	for (size_t i = part1Len; i < 8; ++i) {
		out->push_back(0);
	}
	out->push_back(0); // filler
	out->push_back(static_cast<uint8_t>(kServerCapabilities & 0xFF));
	out->push_back(static_cast<uint8_t>((kServerCapabilities >> 8) & 0xFF));
	out->push_back(kServerCharset);
	out->push_back(static_cast<uint8_t>(kServerStatusAutocommit & 0xFF));
	out->push_back(static_cast<uint8_t>((kServerStatusAutocommit >> 8) & 0xFF));
	out->push_back(static_cast<uint8_t>((kServerCapabilities >> 16) & 0xFF));
	out->push_back(static_cast<uint8_t>((kServerCapabilities >> 24) & 0xFF));
	out->push_back(21);             // auth-plugin-data-len
	out->insert(out->end(), 10, 0); // reserved
	// auth-plugin-data-part-2（12 字节）+ NUL 结束符
	if (scrambleLen > 8) {
		out->insert(out->end(), scramble20.begin() + 8, scramble20.begin() + scrambleLen);
		for (size_t i = scrambleLen; i < 20; ++i) {
			out->push_back(0);
		}
	} else {
		out->insert(out->end(), 12, 0);
	}
	out->push_back(0);
	AppendNulString("mysql_native_password", out);
}

void BuildAuthOkPayload(std::vector<uint8_t> *out) {
	out->clear();
	out->push_back(0x00); // OK 头
	out->push_back(0x00); // affected rows
	out->push_back(0x00); // last insert id
	out->push_back(static_cast<uint8_t>(kServerStatusAutocommit & 0xFF));
	out->push_back(static_cast<uint8_t>((kServerStatusAutocommit >> 8) & 0xFF));
	out->push_back(0x00); // warnings
	out->push_back(0x00);
}

bool ParseHandshakePayload(const std::vector<uint8_t> &payload, ServerHandshake *out) {
	if (payload.size() < 32) {
		return false;
	}
	size_t offset = 0;
	ServerHandshake handshake;
	handshake.protocolVersion = payload[offset++];
	if (!ReadNulString(payload, &offset, &handshake.serverVersion) ||
	    !ReadUint32LE(payload, &offset, &handshake.connectionId)) {
		return false;
	}
	if (offset + 8 > payload.size()) {
		return false;
	}
	// auth-plugin-data-part-1：8 字节原始字节（不按 NUL 截断，保持二进制
	// scramble；与 BuildHandshakePayload 的发送格式一致）。
	handshake.scramble.assign(reinterpret_cast<const char *>(payload.data() + offset), 8);
	offset += 8;
	++offset; // filler

	uint16_t capsLow = 0, capsHigh = 0, status = 0;
	if (!ReadUint16LE(payload, &offset, &capsLow)) {
		return false;
	}
	if (offset >= payload.size()) {
		return false;
	}
	handshake.charset = payload[offset++];
	if (!ReadUint16LE(payload, &offset, &status) || !ReadUint16LE(payload, &offset, &capsHigh)) {
		return false;
	}
	handshake.statusFlags = status;
	handshake.capabilities = static_cast<uint32_t>(capsLow) | (static_cast<uint32_t>(capsHigh) << 16);

	uint8_t authLen = 0;
	if (offset < payload.size()) {
		authLen = payload[offset++];
	}
	if (offset + 10 > payload.size()) {
		return false;
	}
	offset += 10; // reserved

	if (authLen > 8) {
		size_t part2Len = static_cast<size_t>(authLen) - 8;
		if (part2Len > 13) {
			part2Len = 13;
		}
		if (offset + part2Len > payload.size()) {
			return false;
		}
		// 去尾部 NUL 后取前 12 字节为 scramble part2。
		size_t take = part2Len;
		while (take > 1 && payload[offset + take - 1] == 0) {
			--take;
		}
		if (take > 12) {
			take = 12;
		}
		handshake.scramble.append(reinterpret_cast<const char *>(payload.data() + offset), take);
		offset += part2Len;
	}

	if (handshake.capabilities & kCapabilityPluginAuth) {
		if (!ReadNulString(payload, &offset, &handshake.authPluginName)) {
			return false;
		}
	}
	if (handshake.scramble.size() < 20) {
		handshake.scramble.resize(20, 0);
	}
	*out = std::move(handshake);
	return true;
}

void BuildHandshakeResponsePayload(const ClientHandshakeResponse &response, std::vector<uint8_t> *out) {
	out->clear();
	AppendUint32LE(response.capabilities, out);
	AppendUint32LE(0, out); // max packet size
	out->push_back(kServerCharset);
	out->insert(out->end(), 23, 0); // reserved
	AppendNulString(response.username, out);
	// SECURE_CONNECTION 形态：1 字节长度 + auth token。
	out->push_back(static_cast<uint8_t>(response.authResponse.size() & 0xFF));
	out->insert(out->end(), response.authResponse.begin(), response.authResponse.end());
	if (response.capabilities & kCapabilityConnectWithDb) {
		AppendNulString(response.database, out);
	}
	if (response.capabilities & kCapabilityPluginAuth) {
		AppendNulString(response.authPlugin.empty() ? "mysql_native_password" : response.authPlugin, out);
	}
}

bool ParseHandshakeResponse(const std::vector<uint8_t> &payload, ClientHandshakeResponse *out) {
	if (payload.size() < 32) {
		return false;
	}
	size_t offset = 0;
	uint32_t capabilities = 0;
	uint16_t capsLow = 0, capsHigh = 0;
	if (!ReadUint16LE(payload, &offset, &capsLow) || !ReadUint16LE(payload, &offset, &capsHigh)) {
		return false;
	}
	capabilities = static_cast<uint32_t>(capsLow) | (static_cast<uint32_t>(capsHigh) << 16);
	offset += 4;  // max packet size
	offset += 1;  // charset
	offset += 23; // reserved

	ClientHandshakeResponse response;
	response.capabilities = capabilities;
	if (!ReadNulString(payload, &offset, &response.username)) {
		return false;
	}

	if (capabilities & kCapabilityPluginAuthLenencClientData) {
		if (!ReadLenencString(payload, &offset, &response.authResponse)) {
			return false;
		}
	} else if (capabilities & kCapabilitySecureConnection) {
		if (offset >= payload.size()) {
			return false;
		}
		const size_t length = payload[offset++];
		if (offset + length > payload.size()) {
			return false;
		}
		response.authResponse.assign(reinterpret_cast<const char *>(payload.data() + offset), length);
		offset += length;
	} else {
		if (!ReadNulString(payload, &offset, &response.authResponse)) {
			return false;
		}
	}

	if (capabilities & kCapabilityConnectWithDb) {
		if (!ReadNulString(payload, &offset, &response.database)) {
			return false;
		}
	}
	if (capabilities & kCapabilityPluginAuth) {
		if (!ReadNulString(payload, &offset, &response.authPlugin)) {
			return false;
		}
	}
	*out = std::move(response);
	return true;
}

} // namespace proto
} // namespace dbserver
