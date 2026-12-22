#pragma once
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/enums/expression_type.hpp"
#include <array>
#include <atomic>
#include <optional>

namespace duckdb {
class ClientContext;
struct ClusteredAggr;
struct AggregateFilterData;
namespace selfevol {
struct JitPageBudget;
enum class BigIntReduction : uint8_t { SUM, COUNT, MIN, MAX, HOST_COUNT_STAR, TOP_KEYS, COUNT_STAR };
class BigIntAggregateKernel;
DUCKDB_API double CalibrateRank(ClientContext &context, BigIntAggregateKernel &code, idx_t &rows, double &native_ns,
                                double &fixed_ns);
struct AggregatePartial {
	shared_ptr<BigIntAggregateKernel> code;
	BigIntReduction operation;
	idx_t column;
	DataChunk partial;
	idx_t count = 0;
	idx_t valid = 0;
	bool filtered = false;
	optional_ptr<AggregateFilterData> filter;
	idx_t selected = 0;
	std::optional<idx_t> Store(int64_t value);
	std::optional<idx_t> PreparePartial(DataChunk &chunk, std::optional<idx_t> shared_count = {});
};

struct DictionarySummary {
	idx_t count = 0;
	int64_t sum = 0;
	int64_t minimum = INT64_MAX;
	int64_t maximum = INT64_MIN;
};
struct GroupScratch {
	vector<uint64_t> slots;
	std::array<uint32_t, STANDARD_VECTOR_SIZE> active;
	idx_t used = 0;
};
class BigIntAggregateKernel {
public:
	explicit BigIntAggregateKernel(BigIntReduction operation_p) : operation(operation_p) {
	}
	const BigIntReduction operation;
	virtual ~BigIntAggregateKernel() = default;
	//! No value means the host must process the original batch.
	virtual std::optional<int64_t> Partial(const Vector &input, optional_ptr<idx_t> valid = nullptr) const = 0;
	virtual void AddRows(data_ptr_t, idx_t) const {
		throw InternalException("Missing compiled count update");
	}
	virtual std::optional<uint64_t> Present(array_ptr<const sel_t>) const {
		return std::nullopt;
	}
	virtual idx_t ProbeGroups(array_ptr<const uint64_t>, array_ptr<sel_t>, array_ptr<sel_t>) const {
		return 0;
	}
	virtual bool Group(const Vector &, const sel_t *, const uint64_t *, GroupScratch &) const {
		return false;
	}
	std::atomic<idx_t> grouped {0};
	virtual bool Pair(const Vector &, const Vector &, int64_t &, int64_t &) const {
		return false;
	}
	std::atomic<idx_t> paired {0};
	virtual bool PartialRuns(const Vector &, const ClusteredAggr &, array_ptr<int64_t>) const {
		return false;
	}
	virtual std::optional<DictionarySummary> Summarize(const Vector &) const {
		return std::nullopt;
	}
	static constexpr idx_t MAX_ENCODED_KEYS = STANDARD_VECTOR_SIZE < 1024 ? STANDARD_VECTOR_SIZE : 1024;
	std::atomic<idx_t> boundary_rows {0};
	virtual std::optional<idx_t> BeforePair(const Vector &, const Vector &, int64_t, int64_t, bool, bool, bool, bool,
	                                        SelectionVector &) const {
		return std::nullopt;
	}
	virtual idx_t RankEncoded(array_ptr<const string_t>, array_ptr<const string_t>, array_ptr<sel_t>) const {
		throw InternalException("Missing encoded rank kernel");
	}
	static constexpr idx_t MAX_TOP_KEYS = 16;
	static constexpr idx_t MAX_BUFFERED_KEYS = 100 * STANDARD_VECTOR_SIZE;
	virtual std::optional<idx_t> Compact(const Vector &, array_ptr<int64_t>, bool, int64_t) const {
		return std::nullopt;
	}
	virtual bool Window(ExpressionType, idx_t, array_ptr<const idx_t>, array_ptr<const idx_t>, idx_t,
	                    array_ptr<int64_t>) const {
		return false;
	}
	virtual bool Pack(const Vector &, const Vector &, uint64_t, array_ptr<uint64_t>) const {
		return false;
	}
	virtual bool Rank(const Vector &, array_ptr<int64_t>, bool) const {
		return false;
	}
	std::atomic<idx_t> accepted {0};
	std::atomic<idx_t> filtered_rows {0};
	std::atomic<idx_t> fallback {0};
};
shared_ptr<BigIntAggregateKernel> CompileBigIntAggregate(BigIntReduction operation,
                                                         shared_ptr<JitPageBudget> budget = nullptr);

} // namespace selfevol
} // namespace duckdb
