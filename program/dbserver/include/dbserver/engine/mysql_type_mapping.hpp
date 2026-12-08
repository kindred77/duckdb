#pragma once

#include "common/proto/MySqlType.h"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types/value.hpp"
#include <optional>

namespace dbserver::engine {
proto::ColumnDefinition ToMySqlColumn(const duckdb::LogicalType &type, const duckdb::Identifier &name);
std::optional<std::string> ToMySqlText(const duckdb::Value &value);
} // namespace dbserver::engine
