#pragma once

#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"

namespace duckdb {
namespace selfevol {

inline uint8_t CalendarOffset(int32_t day, bool quarter) {
	int32_t year, month, d;
	Date::Convert(date_t(day), year, month, d);
	if (!quarter) {
		return NumericCast<uint8_t>(d - 1);
	}
	auto first = ((month - 1) / 3) * 3 + 1;
	return NumericCast<uint8_t>(day - Date::FromDate(year, first, 1).days);
}

//! At most 31 days per month and 92 days per calendar quarter.
inline bool MonthInputRange(const Vector &column, bool quarter = false) {
	constexpr int32_t max_days = INT64_MAX / Interval::MICROS_PER_DAY;
	auto dates = column.Values<date_t>();
	for (auto entry : dates) {
		if (!entry.IsValid()) {
			continue;
		}
		auto date = entry.GetValue();
		if (date.IsFinite() && (date.days < -max_days + (quarter ? 91 : 30) || date.days > max_days)) {
			return false;
		}
	}
	return true;
}
} // namespace selfevol
} // namespace duckdb
