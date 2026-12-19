#pragma once
#include "duckdb/common/types/data_chunk.hpp"
#include <atomic>
#include <optional>

namespace duckdb {
class Expression;
namespace selfevol {
class BigIntSumKernel {
public:
	virtual ~BigIntSumKernel() = default;
	//! No value means the host must process the original batch.
	virtual std::optional<int64_t> Partial(const Vector &input) const = 0;
	std::atomic<idx_t> accepted {0};
	std::atomic<idx_t> fallback {0};
};
shared_ptr<BigIntSumKernel> CompileBigIntSum();

struct SumExperiment {
	DUCKDB_API static void Enable(ClientContext &context, shared_ptr<BigIntSumKernel> code);
	DUCKDB_API static void Disable(ClientContext &context);
	static unique_ptr<SumExperiment> Bind(ClientContext &context, const vector<unique_ptr<Expression>> &aggregates);

	shared_ptr<BigIntSumKernel> code;
	idx_t column;
	DataChunk partial;
};
} // namespace selfevol
} // namespace duckdb
