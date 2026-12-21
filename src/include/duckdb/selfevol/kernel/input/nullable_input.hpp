#pragma once
#include "duckdb/common/operator/add.hpp"
#include "duckdb/common/vector/sequence_vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"
#include <optional>
#include <array>

namespace duckdb {
namespace selfevol {

//! Synchronous read-only borrow. A null mask means that every row is valid.
template <class T, LogicalTypeId TYPE>
struct NullableInput {
	const T *data;
	const validity_t *validity;
	const sel_t *indices = nullptr;

	static std::optional<NullableInput> TryBorrowProjection(const Vector &column, idx_t count) {
		if (!column.GetBufferRef() || column.GetVectorType() != VectorType::CONSTANT_VECTOR) {
			return TryBorrowIndexed(column, count);
		}
		if (!count || count > STANDARD_VECTOR_SIZE || column.size() != count || column.GetType() != LogicalType(TYPE)) {
			return std::nullopt;
		}
		auto data = ConstantVector::GetData<T>(column);
		auto &mask = ConstantVector::Validity(column);
		auto bits = mask.GetData();
		if (!data || reinterpret_cast<uintptr_t>(data) % alignof(T) ||
		    (bits && (!mask.Capacity() || reinterpret_cast<uintptr_t>(bits) % alignof(validity_t)))) {
			return std::nullopt;
		}
		return NullableInput {data, bits, ConstantVector::ZeroSelectionVector()->data()};
	}
	static std::optional<NullableInput> TryBorrowIndexed(const Vector &column, idx_t count,
	                                                     bool check_validity = false) {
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
		// Unsigned indices permit a single range check after a vectorizable reduction.
		sel_t maximum = 0;
		auto indices = sel.data();
		for (idx_t i = 0; i < count; i++) {
			maximum = MaxValue<sel_t>(maximum, indices[i]);
		}
		if (maximum >= child.size() || maximum > INT32_MAX) {
			return std::nullopt;
		}
		if (check_validity && view->validity && FlatVector::Validity(child).CheckAllValid(idx_t(maximum) + 1)) {
			view->validity = nullptr;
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

inline bool ExpandSequence(const Vector &column, array_ptr<int64_t> output) {
	if (!column.GetBufferRef() || column.GetVectorType() != VectorType::SEQUENCE_VECTOR ||
	    column.GetType() != LogicalType::BIGINT || !column.size() || column.size() > output.size()) {
		return false;
	}
	auto &sequence = column.Buffer().Cast<SequenceBuffer>();
	output[0] = sequence.start;
	for (idx_t j = 1; j < column.size(); j++) {
		if (!TryAddOperator::Operation(output[j - 1], sequence.increment, output[j])) {
			return false;
		}
	}
	return true;
}
// The caller evaluates one physical row for a constant and expands its selection.
inline std::optional<BigIntInput> BorrowBigIntPredicate(const Vector &column, idx_t count) {
	auto view = BigIntInput::TryBorrowProjection(column, count);
	if (view && column.GetVectorType() == VectorType::CONSTANT_VECTOR) {
		view->indices = nullptr;
	}
	return view;
}

using DateInput = NullableInput<date_t, LogicalTypeId::DATE>;
using DoubleInput = NullableInput<double, LogicalTypeId::DOUBLE>;

using IntegerInput = NullableInput<int32_t, LogicalTypeId::INTEGER>;
template <class L, class R>
struct InputPair {
	L left;
	R right;

	static std::optional<InputPair> TryBorrow(const Vector &lhs, const Vector &rhs, idx_t count) {
		if (count > STANDARD_VECTOR_SIZE) {
			return std::nullopt;
		}
		auto a = L::TryBorrowProjection(lhs, count);
		auto b = R::TryBorrowProjection(rhs, count);
		if (!a || !b) {
			return std::nullopt;
		}
		if ((a->indices == nullptr) != (b->indices == nullptr)) {
			static constexpr auto identity = [] {
				std::array<sel_t, STANDARD_VECTOR_SIZE> result {};
				for (sel_t i = 0; i < STANDARD_VECTOR_SIZE; i++) {
					result[i] = i;
				}
				return result;
			}();
			if (!a->indices) {
				a->indices = identity.data();
			} else {
				b->indices = identity.data();
			}
		}
		return InputPair {*a, *b};
	}
};
using ProductInput = InputPair<BigIntInput, DoubleInput>;
using DatePairInput = InputPair<DateInput, DateInput>;
} // namespace selfevol
} // namespace duckdb
