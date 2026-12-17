//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/vector_operations/null_selection.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/bit_utils.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"

namespace duckdb {

class NullSelection {
private:
	static idx_t SelectFlatNulls(const ValidityMask &validity, idx_t count, SelectionVector &result) {
		if (validity.CannotHaveNull()) {
			return 0;
		}
		idx_t result_count = 0;
		for (idx_t offset = 0; offset < count; offset += ValidityMask::BITS_PER_VALUE) {
			const auto valid_bits = MinValue<idx_t>(ValidityMask::BITS_PER_VALUE, count - offset);
			const auto mask = ValidityMask::EntryWithValidBits(valid_bits);
			auto nulls = ~validity.GetValidityEntryUnsafe(offset / ValidityMask::BITS_PER_VALUE) & mask;
			if (nulls == mask) {
				for (idx_t i = 0; i < valid_bits; i++) {
					result.set_index(result_count++, offset + i);
				}
				continue;
			}
			while (nulls) {
				result.set_index(result_count++, offset + CountZeros<validity_t>::Trailing(nulls));
				nulls &= nulls - 1;
			}
		}
		return result_count;
	}

	template <bool HAS_VALID_SEL, bool HAS_NULL_SEL>
	static idx_t SelectNullLoop(const VectorValidityIterator &entries, const SelectionVector &sel, idx_t count,
	                            optional_ptr<SelectionVector> valid_sel, optional_ptr<SelectionVector> null_sel) {
		idx_t valid_count = 0, null_count = 0;
		for (idx_t i = 0; i < count; i++) {
			const auto row_idx = sel.get_index(i);
			const auto valid = entries.IsValid(i);
			if (HAS_VALID_SEL) {
				valid_sel->set_index(valid_count, row_idx);
				valid_count += valid;
			}
			if (HAS_NULL_SEL) {
				null_sel->set_index(null_count, row_idx);
				null_count += !valid;
			}
		}
		return HAS_VALID_SEL ? valid_count : count - null_count;
	}

public:
	//! Returns the valid row count. Input is already sliced, sel maps its positions to output indices.
	static idx_t Select(const Vector &input, const SelectionVector &sel, idx_t count,
	                    optional_ptr<SelectionVector> valid_sel, optional_ptr<SelectionVector> null_sel) {
		if (!valid_sel && null_sel && !sel.IsSet() && input.GetVectorType() == VectorType::FLAT_VECTOR) {
			return count - SelectFlatNulls(FlatVector::Validity(input), count, *null_sel);
		}
		auto entries = input.Validity();
		if (entries.CannotHaveNull() || input.GetVectorType() == VectorType::CONSTANT_VECTOR) {
			const auto valid = entries.CannotHaveNull() || entries.IsValid(0);
			auto result_sel = valid ? valid_sel : null_sel;
			if (result_sel) {
				for (idx_t i = 0; i < count; i++) {
					result_sel->set_index(i, sel.get_index(i));
				}
			}
			return valid ? count : 0;
		}
		if (valid_sel && null_sel) {
			return SelectNullLoop<true, true>(entries, sel, count, valid_sel, null_sel);
		}
		if (valid_sel) {
			return SelectNullLoop<true, false>(entries, sel, count, valid_sel, null_sel);
		}
		return SelectNullLoop<false, true>(entries, sel, count, valid_sel, null_sel);
	}
};

} // namespace duckdb
