#pragma once

#include "duckdb/common/vector/dictionary_vector.hpp"
#include "duckdb/selfevol/kernel/input/int32_column_view.hpp"
#include <array>

namespace duckdb {
namespace selfevol {

//! Only for a positive membership predicate feeding WHERE, with non-null SMALLINT keys.
//! Bind borrows pointers for a single call. Materialize at most the dictionary, never the rows.
struct SmallIntSetInput {
	static constexpr idx_t MAX_ENTRIES = 256;
	const int16_t *flat = nullptr;
	const sel_t *indices = nullptr;
	std::array<int32_t, MAX_ENTRIES> dictionary;

	bool Bind(const Vector &column, idx_t count) {
		indices = nullptr;
		flat = nullptr;
		if (auto view = Int16ColumnView::TryBorrow(column, count)) {
			flat = view->data;
			return true;
		}
		if (!count || !column.GetBufferRef() || column.GetType() != LogicalType::SMALLINT ||
		    column.GetVectorType() != VectorType::DICTIONARY_VECTOR || column.size() != count) {
			return false;
		}
		auto &child = DictionaryVector::Child(column);
		auto &sel = DictionaryVector::SelVector(column);
		if (!child.GetBufferRef() || child.GetVectorType() != VectorType::FLAT_VECTOR ||
		    child.GetType() != LogicalType::SMALLINT || !child.size() || child.size() > MAX_ENTRIES || !sel.data() ||
		    sel.Capacity() < count) {
			return false;
		}
		auto data = FlatVector::GetData<int16_t>(child);
		if (!data) {
			return false;
		}
		auto &valid = FlatVector::Validity(child);
		for (idx_t j = 0; j < child.size(); j++) {
			// A NULL probe cannot emit a row. This sentinel is outside the entire key domain.
			dictionary[j] = valid.RowIsValid(j) ? int32_t(data[j]) : 32768;
		}
		sel_t maximum = 0;
		for (idx_t j = 0; j < count; j++) {
			maximum = MaxValue(maximum, sel.data()[j]);
		}
		if (maximum >= child.size()) {
			return false;
		}
		indices = sel.data();
		return true;
	}
};
} // namespace selfevol
} // namespace duckdb
