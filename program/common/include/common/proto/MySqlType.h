#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace dbserver {
namespace proto {

enum class MySqlType : uint8_t {
	Tiny = 1,
	Short = 2,
	Long = 3,
	Float = 4,
	Double = 5,
	Null = 6,
	Timestamp = 7,
	LongLong = 8,
	Int24 = 9,
	Date = 10,
	Time = 11,
	DateTime = 12,
	Year = 13,
	NewDate = 14,
	Varchar = 15,
	Bit = 16,
	NewDecimal = 246,
	Blob = 252,
	VarString = 253,
	String = 254,
};

// ColumnDefinition41 的语义字段（字节布局由 MySqlResultSet 负责）。
struct ColumnDefinition {
	std::string schema; // 库名（catalog）
	std::string table;
	std::string name;
	MySqlType type = MySqlType::VarString;
	uint16_t charset = 45; // utf8mb4_general_ci
	uint32_t columnLength = 0;
	uint8_t decimals = 0;
	uint16_t flags = 0;
};

} // namespace proto
} // namespace dbserver
