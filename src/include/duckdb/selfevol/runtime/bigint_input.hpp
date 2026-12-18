#pragma once
#include "duckdb/common/vector/flat_vector.hpp"
#include <optional>

namespace duckdb {
namespace selfevol {

//! Synchronous read-only borrow. A null mask means that every row is valid.
struct BigIntInput {
	const int64_t *data;
	const validity_t *validity;
	static std::optional<BigIntInput> TryBorrow(const Vector &column, idx_t count) {
		static_assert(ValidityMask::BITS_PER_VALUE == 64, "Unexpected validity word width");
		if (!count || !column.GetBufferRef() || column.GetType() != LogicalType::BIGINT ||
		    column.GetVectorType() != VectorType::FLAT_VECTOR || column.size() != count) {
			return std::nullopt;
		}
		auto data = FlatVector::GetData<int64_t>(column);
		auto &mask = FlatVector::Validity(column);
		auto bits = mask.GetData();
		if (!data || reinterpret_cast<uintptr_t>(data) % alignof(int64_t) ||
		    (bits && (mask.Capacity() < count || reinterpret_cast<uintptr_t>(bits) % alignof(validity_t)))) {
			return std::nullopt;
		}
		return BigIntInput {data, bits};
	}
};
} // namespace selfevol
} // namespace duckdb
