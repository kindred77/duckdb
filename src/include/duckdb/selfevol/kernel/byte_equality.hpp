#pragma once
#include "duckdb/common/array_ptr.hpp"
#include "duckdb/common/common.hpp"

namespace duckdb {
namespace selfevol {
struct JitPageBudget;
class ByteEquality {
public:
	static constexpr idx_t MAX_BYTES = 4 << 20;
	virtual ~ByteEquality() = default;
	virtual bool Equal(array_ptr<const uint8_t> left, array_ptr<const uint8_t> right) const = 0;
	DUCKDB_API static unique_ptr<ByteEquality> Builtin();
	static unique_ptr<ByteEquality> Compile(shared_ptr<JitPageBudget> budget);
};

} // namespace selfevol
} // namespace duckdb
