#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace dbserver {
namespace proto {

constexpr uint32_t kCapabilityLongPassword = 0x00000001;
constexpr uint32_t kCapabilityFoundRows = 0x00000002;
constexpr uint32_t kCapabilityLongFlag = 0x00000004;
constexpr uint32_t kCapabilityConnectWithDb = 0x00000008;
constexpr uint32_t kCapabilityProtocol41 = 0x00000200;
constexpr uint32_t kCapabilityTransactions = 0x00002000;
constexpr uint32_t kCapabilitySecureConnection = 0x00008000;
constexpr uint32_t kCapabilityMultiStatements = 0x00010000;
constexpr uint32_t kCapabilityMultiResults = 0x00020000;
constexpr uint32_t kCapabilityPluginAuth = 0x00080000;
constexpr uint32_t kCapabilityPluginAuthLenencClientData = 0x00200000;
constexpr uint32_t kCapabilitySessionTrack = 0x00800000;
constexpr uint32_t kCapabilityDeprecateEof = 0x01000000;

constexpr uint32_t kServerCapabilities = kCapabilityLongPassword | kCapabilityLongFlag | kCapabilityConnectWithDb |
                                         kCapabilityProtocol41 | kCapabilityTransactions | kCapabilitySecureConnection |
                                         kCapabilityMultiStatements | kCapabilityMultiResults | kCapabilityPluginAuth |
                                         kCapabilityPluginAuthLenencClientData | kCapabilityDeprecateEof;

constexpr uint8_t kServerCharset = 45; // utf8mb4_general_ci
constexpr uint16_t kServerStatusAutocommit = 0x0002;
constexpr uint16_t kServerStatusMoreResultsExists = 0x0008;

// 生成 20-byte auth scramble from the operating system CSPRNG。
std::string GenerateScramble();

// 编码握手 V10 payload（未分帧）。
void BuildHandshakePayload(const std::string &serverVersion, uint32_t connectionId, const std::string &scramble20,
                           std::vector<uint8_t> *out);

// 编码认证 OK payload（PROTOCOL_41 形态：00 00 00 status 00 00）。
void BuildAuthOkPayload(std::vector<uint8_t> *out);

struct ClientHandshakeResponse {
	uint32_t capabilities = 0;
	std::string username;
	std::string authResponse;
	std::string database;
	std::string authPlugin;
};

// 服务端握手 V10 包（解析方向，客户端用）。
struct ServerHandshake {
	uint8_t protocolVersion = 0;
	std::string serverVersion;
	uint32_t connectionId = 0;
	std::string scramble; // 20 字节 auth 挑战值
	uint32_t capabilities = 0;
	uint8_t charset = 0;
	uint16_t statusFlags = 0;
	std::string authPluginName;
};

// 解析服务端握手 V10 payload；畸形输入返回 false。
bool ParseHandshakePayload(const std::vector<uint8_t> &payload, ServerHandshake *out);

// 组装客户端握手响应 payload（未分帧）：PROTOCOL_41 + SECURE_CONNECTION +
// PLUGIN_AUTH + CONNECT_WITH_DB 形态。
void BuildHandshakeResponsePayload(const ClientHandshakeResponse &response, std::vector<uint8_t> *out);

// 解析客户端握手响应；畸形输入返回 false。
bool ParseHandshakeResponse(const std::vector<uint8_t> &payload, ClientHandshakeResponse *out);

} // namespace proto
} // namespace dbserver
