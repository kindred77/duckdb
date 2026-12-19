#pragma once

#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"

namespace duckdb {
namespace selfevol {

//! Leave boundary months to the native DATE to TIMESTAMP conversion.
inline bool MonthInputRange(const Vector &column) {
	constexpr int32_t max_days = INT64_MAX / Interval::MICROS_PER_DAY;
	auto dates = column.Values<date_t>();
	for (auto entry : dates) {
		if (!entry.IsValid()) {
			continue;
		}
		auto date = entry.GetValue();
		if (date.IsFinite() && (date.days < -max_days + 30 || date.days > max_days)) {
			return false;
		}
	}
	return true;
}
} // namespace selfevol
} // namespace duckdb
