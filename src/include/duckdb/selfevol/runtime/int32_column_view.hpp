#pragma once

#include "duckdb/common/vector/flat_vector.hpp"
#include <optional>

namespace duckdb {
namespace selfevol {

//! Borrow only for a synchronous call while the input chunk is alive and
//! unchanged.
struct Int32ColumnView {
	const int32_t *data;
	idx_t count;

	static std::optional<Int32ColumnView> TryBorrow(const Vector &column, idx_t count) {
		if (!count || !column.GetBufferRef() || column.GetType() != LogicalType::INTEGER ||
		    column.GetVectorType() != VectorType::FLAT_VECTOR || column.size() != count ||
		    !FlatVector::Validity(column).CannotHaveNull()) {
			return std::nullopt;
		}
		auto ptr = FlatVector::GetData<int32_t>(column);
		if (!ptr || reinterpret_cast<uintptr_t>(ptr) % alignof(int32_t)) {
			return std::nullopt;
		}
		return Int32ColumnView {ptr, count};
	}
};
} // namespace selfevol
} // namespace duckdb
