#pragma once
#include "duckdb/common/types/data_chunk.hpp"
#include <atomic>
#include <optional>

namespace duckdb {
class Expression;
namespace selfevol {
struct JitPageBudget;
enum class BigIntReduction : uint8_t { SUM, COUNT, MIN, MAX };
class BigIntAggregateKernel {
public:
	explicit BigIntAggregateKernel(BigIntReduction operation_p) : operation(operation_p) {
	}
	const BigIntReduction operation;
	virtual ~BigIntAggregateKernel() = default;
	//! No value means the host must process the original batch.
	virtual std::optional<int64_t> Partial(const Vector &input) const = 0;
	std::atomic<idx_t> accepted {0};
	std::atomic<idx_t> fallback {0};
};
shared_ptr<BigIntAggregateKernel> CompileBigIntAggregate(BigIntReduction operation,
                                                         shared_ptr<JitPageBudget> budget = nullptr);

struct AggregateExperiment {
	DUCKDB_API static std::optional<BigIntReduction> Describe(ClientContext &context,
	                                                          const vector<unique_ptr<Expression>> &aggregates);
	DUCKDB_API static void Enable(ClientContext &context, shared_ptr<BigIntAggregateKernel> code);
	DUCKDB_API static void Disable(ClientContext &context);
	static unique_ptr<AggregateExperiment> Bind(ClientContext &context,
	                                            const vector<unique_ptr<Expression>> &aggregates);

	shared_ptr<BigIntAggregateKernel> code;
	idx_t column;
	DataChunk partial;
	std::optional<idx_t> PreparePartial(const DataChunk &chunk);
};
} // namespace selfevol
} // namespace duckdb
