#pragma once

#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>

namespace dbserver {
namespace proto {

constexpr uint32_t kMaxPayloadPerFrame = 0xFFFFFF;

constexpr size_t LenencIntSize(uint64_t value) {
	return value < 251 ? 1 : value <= 0xffff ? 3 : value <= 0xffffff ? 4 : 9;
}

struct PacketHeader {
	uint32_t length = 0; // 本帧 payload 长度（不含 4 字节头）
	uint8_t seq = 0;     // 序号
};

// 解析 4 字节包头（调用方需先读满 4 字节）。
bool ParsePacketHeader(const uint8_t *header, PacketHeader *out);

// --- 解码辅助（客户端/服务端双向共用；越界一律返回 false） ---

// 读 2 字节小端无符号整数。
bool ReadUint16LE(const std::vector<uint8_t> &data, size_t *offset, uint16_t *out);
// 读 4 字节小端无符号整数。
bool ReadUint32LE(const std::vector<uint8_t> &data, size_t *offset, uint32_t *out);
// 读 lenenc 整数（<251: 1B；FC+2LE；FD+3LE；FE+8LE）。
bool ReadLenencInt(const std::vector<uint8_t> &data, size_t *offset, uint64_t *out);
// 读 lenenc 字符串（长度前缀 + 原始字节）。
bool ReadLenencString(const std::vector<uint8_t> &data, size_t *offset, std::string *out);
// 读 NUL 结尾字符串。
bool ReadNulString(const std::vector<uint8_t> &data, size_t *offset, std::string *out);

// 将一个逻辑包编码为一到多个物理帧；seq 为起始序号，返回后更新为下一序号。
void EncodePacket(uint8_t *seq, const uint8_t *payload, size_t length, std::vector<uint8_t> *out);

// 追加 lenenc 整数（<251: 1B；<=0xFFFF: FC+2LE；<=0xFFFFFF: FD+3LE；否则 FE+8LE）。
void AppendLenencInt(uint64_t value, std::vector<uint8_t> *out);
// 追加 lenenc 字符串（长度前缀 + 原始字节；空串 = 0x00）。
void AppendLenencString(const std::string &value, std::vector<uint8_t> *out);
// 追加 NUL 结尾字符串。
void AppendNulString(const std::string &value, std::vector<uint8_t> *out);

} // namespace proto
} // namespace dbserver
