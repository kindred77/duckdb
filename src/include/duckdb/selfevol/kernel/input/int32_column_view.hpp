#pragma once

#include "duckdb/common/vector/flat_vector.hpp"
#include <optional>
#include <type_traits>

namespace duckdb {
namespace selfevol {

//! Borrow only for a synchronous call while the input chunk is alive and
//! unchanged.
template <class T, LogicalTypeId TYPE>
struct SignedColumnView {
	static_assert((TYPE == LogicalType::INTEGER && std::is_same<T, int32_t>::value) ||
	                  (TYPE == LogicalType::SMALLINT && std::is_same<T, int16_t>::value),
	              "Invalid signed column type");
	const T *data;
	idx_t count;

	static std::optional<SignedColumnView> TryBorrow(const Vector &column, idx_t count) {
		if (!count || !column.GetBufferRef() || column.GetType() != TYPE ||
		    column.GetVectorType() != VectorType::FLAT_VECTOR || column.size() != count ||
		    !(TYPE == LogicalType::SMALLINT ? FlatVector::Validity(column).CheckAllValid(count)
		                                    : FlatVector::Validity(column).CannotHaveNull())) {
			return std::nullopt;
		}
		auto ptr = FlatVector::GetData<T>(column);
		if (!ptr || reinterpret_cast<uintptr_t>(ptr) % alignof(T)) {
			return std::nullopt;
		}
		return SignedColumnView {ptr, count};
	}
};
using Int32ColumnView = SignedColumnView<int32_t, LogicalType::INTEGER>;
using Int16ColumnView = SignedColumnView<int16_t, LogicalType::SMALLINT>;
} // namespace selfevol
} // namespace duckdb
