#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace dbserver {
namespace proto {

struct MySqlError {
	uint16_t code = 1105;
	std::string sqlState = "HY000";
	std::string message;
};

// 编码 ERR payload（未分帧）；protocol41 决定是否带 '#' + SQLSTATE。
void BuildErrorPayload(const MySqlError &error, bool protocol41, std::vector<uint8_t> *out);

// 解析 ERR payload（客户端方向）；protocol41 决定是否读 '#' + SQLSTATE。
bool ParseErrorPayload(const std::vector<uint8_t> &payload, bool protocol41, MySqlError *out);

} // namespace proto
} // namespace dbserver
