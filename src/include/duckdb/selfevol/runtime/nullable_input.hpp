#pragma once
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"
#include <optional>

namespace duckdb {
namespace selfevol {

//! Synchronous read-only borrow. A null mask means that every row is valid.
template <class T, LogicalTypeId TYPE>
struct NullableInput {
	const T *data;
	const validity_t *validity;
	const sel_t *indices = nullptr;

	static std::optional<NullableInput> TryBorrowIndexed(const Vector &column, idx_t count) {
		if (!column.GetBufferRef() || column.GetVectorType() != VectorType::DICTIONARY_VECTOR) {
			return TryBorrow(column, count);
		}
		if (!count || !column.GetBufferRef() || column.GetType() != LogicalType(TYPE) || column.size() != count) {
			return std::nullopt;
		}
		auto &child = DictionaryVector::Child(column);
		auto &sel = DictionaryVector::SelVector(column);
		auto view = TryBorrow(child, child.size());
		if (!view || !sel.data() || sel.Capacity() < count ||
		    reinterpret_cast<uintptr_t>(sel.data()) % alignof(sel_t)) {
			return std::nullopt;
		}
		for (idx_t i = 0; i < count; i++) {
			if (sel.data()[i] >= child.size() || sel.data()[i] > INT32_MAX) {
				return std::nullopt;
			}
		}
		view->indices = sel.data();
		return view;
	}
	static std::optional<NullableInput> TryBorrow(const Vector &column, idx_t count) {
		static_assert(ValidityMask::BITS_PER_VALUE == 64, "Unexpected validity word width");
		if (!count || !column.GetBufferRef() || column.GetType() != LogicalType(TYPE) ||
		    column.GetVectorType() != VectorType::FLAT_VECTOR || column.size() != count) {
			return std::nullopt;
		}
		auto data = FlatVector::GetData<T>(column);
		auto &mask = FlatVector::Validity(column);
		auto bits = mask.GetData();
		if (!data || reinterpret_cast<uintptr_t>(data) % alignof(T) ||
		    (bits && (mask.Capacity() < count || reinterpret_cast<uintptr_t>(bits) % alignof(validity_t)))) {
			return std::nullopt;
		}
		return NullableInput {data, bits};
	}
};
using BigIntInput = NullableInput<int64_t, LogicalTypeId::BIGINT>;
using DateInput = NullableInput<date_t, LogicalTypeId::DATE>;
} // namespace selfevol
} // namespace duckdb
