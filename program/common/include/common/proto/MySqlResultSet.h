#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/proto/MySqlType.h"

namespace dbserver {
namespace proto {

// 编码列数 payload。
void BuildColumnCountPayload(size_t columnCount, std::vector<uint8_t> *out);
// 编码单列 ColumnDefinition41 payload。
void BuildColumnDefinitionPayload(const ColumnDefinition &column, std::vector<uint8_t> *out);
// 编码一行文本结果 payload：每列 lenenc 字符串；nullopt → 0xfb（NULL）。
void BuildTextRowPayload(const std::vector<std::optional<std::string>> &row, std::vector<uint8_t> *out);
// 编码结果集收尾 payload：DEPRECATE_EOF 开启时用 OK 形态（头 0xfe）。
void BuildEofPayload(uint16_t warnings, uint16_t statusFlags, bool deprecateEof, std::vector<uint8_t> *out);
// 编码 OK payload（命令级应答）。
void BuildOkPayload(uint64_t affectedRows, uint64_t lastInsertId, uint16_t statusFlags, uint16_t warnings,
                    const std::string &info, std::vector<uint8_t> *out);

// Client-side decoding, shared by dbclient and protocol consumers.

struct OkPacket {
	uint64_t affectedRows = 0;
	uint64_t lastInsertId = 0;
	uint16_t statusFlags = 0;
	uint16_t warnings = 0;
	std::string info;
};

// 解析 OK payload（命令级应答头 0x00，或 DEPRECATE_EOF 结果集收尾头 0xfe）。
bool ParseOkPayload(const std::vector<uint8_t> &payload, OkPacket *out);
// 解析单列 ColumnDefinition41 payload。
bool ParseColumnDefinitionPayload(const std::vector<uint8_t> &payload, ColumnDefinition *out);
// 解析一行文本结果 payload：每列 lenenc 字符串，0xfb = NULL。
bool ParseTextRowPayload(const std::vector<uint8_t> &payload, size_t columnCount,
                         std::vector<std::optional<std::string>> *out);
// 解析结果集收尾 EOF payload（兼容 DEPRECATE_EOF 的 OK 形态）。
bool ParseEofPayload(const std::vector<uint8_t> &payload, uint16_t *warnings, uint16_t *statusFlags);

} // namespace proto
} // namespace dbserver
