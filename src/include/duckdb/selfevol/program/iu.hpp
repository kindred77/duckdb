#pragma once

#include "duckdb/common/types.hpp"

namespace duckdb {
namespace selfevol {

struct IUId {
	idx_t index;
};

struct IU {
	IUId id;
	LogicalType type;
};

} // namespace selfevol
} // namespace duckdb
