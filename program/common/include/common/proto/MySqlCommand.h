#pragma once

#include <cstdint>

namespace dbserver {
namespace proto {

enum class MySqlCommand : uint8_t {
	Quit = 0x01,
	InitDb = 0x02,
	Query = 0x03,
	FieldList = 0x04,
	Ping = 0x0E,
	SetOption = 0x1B,
};

const char *CommandName(MySqlCommand command);

} // namespace proto
} // namespace dbserver
