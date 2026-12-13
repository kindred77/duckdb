#pragma once

#include "duckdb/common/constants.hpp"

namespace duckdb {

enum class CTEExecutionPolicy : uint8_t { ADAPTIVE, MATERIALIZE };

} // namespace duckdb
