#pragma once
#include <array>
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/enums/expression_type.hpp"
#include <atomic>
#include <optional>
#include <functional>

namespace duckdb {
class Expression;
class PhysicalTopN;
class ExecutionContext;
class PhysicalStreamingLimit;
struct AggregateFilterData;
struct AggregateObject;
struct ClusteredAggr;
struct RowOperationsState;
struct AggregateFilterDataSet;
namespace selfevol {
struct FilterWork;
struct JitPageBudget;
enum class BigIntReduction : uint8_t { SUM, COUNT, MIN, MAX, HOST_COUNT_STAR, TOP_KEYS, COUNT_STAR };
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

struct KeyExperiment {
	DUCKDB_API static shared_ptr<KeyExperiment> Enable(ClientContext &context);
	DUCKDB_API static void Disable(ClientContext &context);
	static shared_ptr<KeyExperiment> Capture(ClientContext &context);
	static idx_t Encode(Vector &column);
	std::atomic<idx_t> grouped_rows {0}, probe_rows {0}, group_keys {0}, probe_keys {0}, refused_rows {0};
};

struct ClusteredReduction {
	vector<idx_t> count_filters;
	bool TryFilteredCounts(const Vector &addresses, const DataChunk &payload, const unsafe_vector<idx_t> &filter,
	                       idx_t count);
	std::function<void(idx_t, uint64_t)> observe;
	bool filtered = false;
	bool star_only = false;
	bool distinct_keys = false;
	idx_t skip_compaction = 0;
	GroupScratch scratch;
	DataChunk compact;
	static bool CanPackKeys(const DataChunk &keys);
	bool PrepareKeys(Allocator &allocator, DataChunk &keys, DataChunk &payload, optional_ptr<Vector> hashes);
	bool Flush(RowOperationsState &state, vector<AggregateObject> &aggregates, DataChunk &payload,
	           const std::function<data_ptr_t(idx_t)> &address);
	bool Scatter(RowOperationsState &state, vector<AggregateObject> &aggregates, DataChunk &payload, idx_t capacity,
	             const sel_t *dictionary, const uint64_t *slots, const std::function<data_ptr_t(idx_t)> &address,
	             optional_ptr<AggregateFilterData> filter = nullptr);
	static shared_ptr<ClusteredReduction> Bind(ClientContext &context, const vector<AggregateObject> &aggregates,
	                                           const vector<LogicalType> &payload_types);
	bool Update(RowOperationsState &state, vector<AggregateObject> &aggregates, Vector &addresses, DataChunk &payload,
	            const ClusteredAggr &clustered);
	shared_ptr<BigIntAggregateKernel> code;
	DataChunk partial;
	Vector targets {LogicalType::POINTER};
};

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

struct AggregateExperiment {
	DUCKDB_API static vector<BigIntReduction> DescribeMany(ClientContext &context,
	                                                       const vector<unique_ptr<Expression>> &aggregates);
	using RankObserver = std::function<void(const FilterWork &)>;
	using Observer = std::function<void(idx_t, uint64_t)>;
	DUCKDB_API static void ObserveShared(ClientContext &context, Observer observe, bool text = false);
	DUCKDB_API static void EnableShared(ClientContext &context, shared_ptr<BigIntAggregateKernel> code);
	DUCKDB_API static void EnableMany(ClientContext &context, vector<shared_ptr<BigIntAggregateKernel>> codes);
	DUCKDB_API static std::optional<BigIntReduction> Describe(ClientContext &context,
	                                                          const vector<unique_ptr<Expression>> &aggregates);
	DUCKDB_API static void Enable(ClientContext &context, shared_ptr<BigIntAggregateKernel> code);
	DUCKDB_API static void Disable(ClientContext &context);
	static unique_ptr<AggregateExperiment> Bind(ClientContext &context,
	                                            const vector<unique_ptr<Expression>> &aggregates);

	Observer observe;
	optional_idx shared_column;
	bool text_summary = false;
	vector<unique_ptr<AggregatePartial>> parts;
	bool Prepare(DataChunk &chunk, AggregateFilterDataSet &filters);
	DUCKDB_API static void ObserveGroups(ClientContext &context, Observer observe,
	                                     std::optional<BigIntReduction> operation = {});
	enum class RankMode : uint8_t {
		ANY,
		INLINE_KEYS,
		BUFFERED_KEYS,
		MERGE_OFFSET,
		ENCODED_TOP,
		SCALAR_ORDER,
		PAIR_ORDER,
		DATE_ORDER,
		WIDE_PAIR,
		NARROW_SUFFIX,
		BYTE_BUCKET,
		TAIL_HEAP,
		MIXED_RADIX,
		ORDERED_BIN,
		NULL_SLICE,
		COMPACT_PREFIX,
		MONOTONE_SLICE,
		DATE_EDGE,
		REVERSE_BIN,
		PARTITION_PREFIX,
		DATE_SHIFT,
		TEXT_ORDER
	};
	enum class RankStage : uint8_t { RUN, MERGE };
	DUCKDB_API static void EnableRuns(ClientContext &context, shared_ptr<BigIntAggregateKernel> code,
	                                  RankStage stage = RankStage::RUN);
	static shared_ptr<BigIntAggregateKernel> ActiveRuns(ClientContext &context, RankStage stage = RankStage::RUN);
	DUCKDB_API static void ObserveRank(ClientContext &context, RankObserver observe, RankMode mode = RankMode::ANY);
	DUCKDB_API static void EnableRank(ClientContext &context, shared_ptr<BigIntAggregateKernel> code, RankMode mode);
	DUCKDB_API static double CalibrateRank(ClientContext &context, BigIntAggregateKernel &code, idx_t &rows,
	                                       double &native_ns, double &fixed_ns);
	static shared_ptr<BigIntAggregateKernel> ActiveRank(ClientContext &context, RankObserver &observe,
	                                                    RankMode mode = RankMode::ANY,
	                                                    optional_ptr<RankMode> bound = nullptr);
	static optional_ptr<PhysicalStreamingLimit> OrderedLimit(ExecutionContext &context,
	                                                         bool allow_ordered_union = false);
	static bool Seek(PhysicalStreamingLimit &limit, idx_t &offset, idx_t &count,
	                 optional_idx branch_rows = optional_idx::Invalid());
	DUCKDB_API static bool CanRank(const PhysicalTopN &op);
	static shared_ptr<BigIntAggregateKernel> BindRank(ClientContext &context, const PhysicalTopN &op,
	                                                  RankObserver &observe);
	static shared_ptr<BigIntAggregateKernel> BindGrouped(ClientContext &context,
	                                                     const vector<unique_ptr<Expression>> &aggregates);
	static bool CollapseGroups(BigIntAggregateKernel &code, DataChunk &keys, idx_t key_index, DataChunk &payload);
};
} // namespace selfevol
} // namespace duckdb
