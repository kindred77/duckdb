#include "dbserver/engine/mysql_type_mapping.hpp"
#include <limits>

namespace dbserver::engine {
proto::ColumnDefinition ToMySqlColumn(const duckdb::LogicalType &type, const duckdb::Identifier &name) {
	using duckdb::LogicalTypeId;
	using proto::MySqlType;
	proto::ColumnDefinition column;
	column.name = name.GetIdentifierName();
	column.columnLength = std::numeric_limits<uint32_t>::max();
	column.charset = 63;
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
		column.type = MySqlType::Tiny;
		column.columnLength = 1;
		break;
	case LogicalTypeId::UTINYINT:
		column.flags |= 0x20;
		[[fallthrough]];
	case LogicalTypeId::TINYINT:
		column.type = MySqlType::Tiny;
		column.columnLength = 4;
		break;
	case LogicalTypeId::USMALLINT:
		column.flags |= 0x20;
		[[fallthrough]];
	case LogicalTypeId::SMALLINT:
		column.type = MySqlType::Short;
		column.columnLength = 6;
		break;
	case LogicalTypeId::UINTEGER:
		column.flags |= 0x20;
		[[fallthrough]];
	case LogicalTypeId::INTEGER:
		column.type = MySqlType::Long;
		column.columnLength = 11;
		break;
	case LogicalTypeId::UBIGINT:
		column.flags |= 0x20;
		[[fallthrough]];
	case LogicalTypeId::BIGINT:
		column.type = MySqlType::LongLong;
		column.columnLength = 20;
		break;
	case LogicalTypeId::UHUGEINT:
		column.flags |= 0x20;
		[[fallthrough]];
	case LogicalTypeId::HUGEINT:
		column.type = MySqlType::NewDecimal;
		column.columnLength = 40;
		break;
	case LogicalTypeId::DECIMAL:
		column.type = MySqlType::NewDecimal;
		column.decimals = duckdb::DecimalType::GetScale(type);
		column.columnLength = duckdb::DecimalType::GetWidth(type) + 2;
		break;
	case LogicalTypeId::FLOAT:
		column.type = MySqlType::Float;
		column.decimals = 31;
		column.columnLength = 12;
		break;
	case LogicalTypeId::DOUBLE:
		column.type = MySqlType::Double;
		column.decimals = 31;
		column.columnLength = 22;
		break;
	case LogicalTypeId::SQLNULL:
		column.type = MySqlType::Null;
		column.columnLength = 0;
		break;
	case LogicalTypeId::BLOB:
		column.type = MySqlType::Blob;
		column.flags |= 0x80;
		break;
	default:
		// Native dates/timestamps include infinities, wider year ranges, nanoseconds and offsets.
		// These and compound types use lossless native text rather than a narrower MySQL temporal declaration.
		column.type = MySqlType::VarString;
		column.charset = 45;
		break;
	}
	return column;
}
std::optional<std::string> ToMySqlText(const duckdb::Value &value) {
	if (value.IsNull()) {
		return std::nullopt;
	}
	if (value.type().id() == duckdb::LogicalTypeId::BLOB) {
		return duckdb::StringValue::Get(value);
	}
	if (value.type().id() == duckdb::LogicalTypeId::BOOLEAN) {
		return value.GetValue<bool>() ? "1" : "0";
	}
	return value.ToString();
}
} // namespace dbserver::engine
