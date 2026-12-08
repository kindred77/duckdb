#include "common/proto/MySqlCommand.h"

namespace dbserver {
namespace proto {

const char *CommandName(MySqlCommand command) {
	switch (command) {
	case MySqlCommand::Quit:
		return "COM_QUIT";
	case MySqlCommand::InitDb:
		return "COM_INIT_DB";
	case MySqlCommand::Query:
		return "COM_QUERY";
	case MySqlCommand::FieldList:
		return "COM_FIELD_LIST";
	case MySqlCommand::Ping:
		return "COM_PING";
	case MySqlCommand::SetOption:
		return "COM_SET_OPTION";
	}
	return "UNKNOWN";
}

} // namespace proto
} // namespace dbserver
