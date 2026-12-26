#pragma once

#include "duckdb/common/types.hpp"

namespace duckdb {

inline bool SupportsPerfectHashGroup(PhysicalType type) {
	return type >= PhysicalType::UINT8 && type <= PhysicalType::INT64;
}

} // namespace duckdb
