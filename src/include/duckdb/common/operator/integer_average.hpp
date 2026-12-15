//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/operator/integer_average.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/types/hugeint.hpp"

namespace duckdb {

// Round to DOUBLE only after division, including when SUM and COUNT are shared.
inline double FinalizeIntegerAverage(hugeint_t sum, long double divisor) {
	return static_cast<double>(Hugeint::Cast<long double>(sum) / divisor);
}

} // namespace duckdb
