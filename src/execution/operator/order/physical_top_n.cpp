#include "duckdb/execution/operator/order/physical_top_n.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include <chrono>
#include "duckdb/selfevol/feedback/workload_profile.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"

#include "duckdb/common/mutex.hpp"
#include "duckdb/common/arena_containers/arena_vector.hpp"
#include "duckdb/common/sorting/topn_heap.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/create_sort_key.hpp"
#include "duckdb/storage/data_table.hpp"

namespace duckdb {

PhysicalTopN::PhysicalTopN(PhysicalPlan &physical_plan, ClientContext &context, vector<LogicalType> types,
                           vector<BoundOrderByNode> orders, idx_t limit, idx_t offset,
                           shared_ptr<DynamicFilterData> dynamic_filter_p, idx_t estimated_cardinality)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::TOP_N, std::move(types), estimated_cardinality),
      orders(std::move(orders)), limit(limit), offset(offset), dynamic_filter(std::move(dynamic_filter_p)) {
	const auto order_count = this->orders.size();
	for (idx_t order_idx = 0; order_idx < order_count; order_idx++) {
		auto &type = this->orders[order_idx].expression->GetReturnType();
		not_distinct_from.push_back(BoundComparisonExpression::CreateOnColumns(
		    context, ExpressionType::COMPARE_NOT_DISTINCT_FROM, type, order_idx, type, order_count + order_idx));
	}
}

PhysicalTopN::~PhysicalTopN() {
}

// The only payload is the ordered BIGINT itself. Equal keys are indistinguishable.
class RankedKeyState {
public:
	explicit RankedKeyState(TopNHeap &heap)
	    : descending(heap.orders[0].type == OrderType::DESCENDING), capacity(heap.heap_size) {
		D_ASSERT(capacity <= selfevol::BigIntAggregateKernel::MAX_BUFFERED_KEYS);
		cutoff = descending ? INT64_MIN : INT64_MAX;
		if (Buffered()) {
			storage = heap.allocator.Allocate(sizeof(int64_t) * (2 * capacity + STANDARD_VECTOR_SIZE));
		} else {
			std::fill_n(keys, capacity, cutoff);
		}
	}

	bool Add(selfevol::BigIntAggregateKernel &code, const Vector &input) {
		if (!input.size()) {
			return true;
		}
		if (Buffered()) {
			auto kept =
			    code.Compact(input, array_ptr<int64_t>(Data() + used, STANDARD_VECTOR_SIZE), descending, cutoff);
			if (!kept) {
				return false;
			}
			used += *kept;
			if (used >= 2 * capacity) {
				Reduce();
			}
			return true;
		}
		if (!code.Rank(input, array_ptr<int64_t>(keys, capacity), descending)) {
			return false;
		}
		used = MinValue<idx_t>(capacity, used + input.size());
		return true;
	}

	bool Buffered() const {
		return capacity > selfevol::BigIntAggregateKernel::MAX_TOP_KEYS;
	}
	void Merge(RankedKeyState &other) {
		Reduce();
		other.Reduce();
		std::copy_n(other.Data(), other.used, Data() + used);
		used += other.used;
		Reduce();
	}
	void Boundary(TopNHeap &heap, TopNBoundaryValue &boundary) {
		if (!boundary.dynamic_filter || used < capacity) {
			return;
		}
		auto value = Buffered() ? cutoff : keys[capacity - 1];
		if (published && last == value) {
			return;
		}
		last = value;
		published = true;
		heap.sort_chunk.Reset();
		{
			auto writer = FlatVector::Writer<int64_t>(heap.sort_chunk.data[0], 1);
			writer.WriteValue(last);
		}
		heap.sort_keys.Reset();
		auto &encoded = heap.sort_keys.data[0];
		CreateSortKeyHelpers::CreateSortKey(heap.sort_chunk, heap.modifiers, encoded, heap.sort_key_state);
		boundary.UpdateValue(encoded.Values<string_t>()[0].GetValue());
	}

	void Materialize(DataChunk &chunk) {
		if (Buffered()) {
			Reduce();
			std::sort(Data(), Data() + used, [&](int64_t a, int64_t b) { return Better(a, b); });
		}
		Write(chunk, 0, used);
	}

	void ResumeNative(TopNHeap &heap) {
		if (used) {
			DataChunk partial;
			partial.Initialize(heap.allocator, heap.payload_types);
			if (Buffered()) {
				Reduce();
			}
			for (idx_t start = 0; start < used; start += STANDARD_VECTOR_SIZE) {
				Write(partial, start, MinValue<idx_t>(used - start, STANDARD_VECTOR_SIZE));
				heap.Sink(partial);
				heap.Reduce();
			}
		}
		native = true;
	}
	bool native = false;

private:
	bool Better(int64_t a, int64_t b) const {
		return descending ? a > b : a < b;
	}
	int64_t *Data() {
		return Buffered() ? reinterpret_cast<int64_t *>(storage.get()) : keys;
	}
	void Reduce() {
		if (used < capacity) {
			return;
		}
		std::nth_element(Data(), Data() + capacity - 1, Data() + used,
		                 [&](int64_t a, int64_t b) { return Better(a, b); });
		cutoff = Data()[capacity - 1];
		used = capacity;
	}
	void Write(DataChunk &chunk, idx_t start, idx_t n) {
		chunk.Reset();
		D_ASSERT(n <= chunk.GetCapacity());
		auto writer = FlatVector::Writer<int64_t>(chunk.data[0], n);
		for (idx_t j = 0; j < n; j++) {
			writer.WriteValue(Data()[start + j]);
		}
	}
	AllocatedData storage;
	int64_t cutoff;
	const bool descending;
	const idx_t capacity;
	idx_t used = 0;
	int64_t keys[selfevol::BigIntAggregateKernel::MAX_TOP_KEYS];
	bool published = false;
	int64_t last = 0;
};

template <class L, class R>
static void ValidatePackedRank(selfevol::BigIntAggregateKernel &code, idx_t &rows) {
	constexpr idx_t count = 253;
	Vector left(sizeof(L) == 1 ? LogicalType::TINYINT : LogicalType::INTEGER, count);
	Vector right(sizeof(R) == 1 ? LogicalType::TINYINT : LogicalType::INTEGER, count);
	{
		auto x = FlatVector::Writer<L>(left, count);
		auto y = FlatVector::Writer<R>(right, count);
		for (idx_t i = 0; i < count; i++) {
			x.WriteValue(i ? static_cast<L>(int32_t(i) - 128) : NumericLimits<L>::Minimum());
			y.WriteValue(i ? static_cast<R>(126 - int32_t(i)) : NumericLimits<R>::Maximum());
		}
	}
	for (uint64_t mask : {0x800000007fffffffULL, 0x7fffffff80000000ULL}) {
		uint64_t output[count];
		if (!code.Pack(left, right, mask, array_ptr<uint64_t>(output, count))) {
			throw InternalException("Rank lane validation failed");
		}
		auto a = left.Values<L>();
		auto b = right.Values<R>();
		for (idx_t i = 0; i < count; i++) {
			auto expected = (uint64_t(uint32_t(a[i].GetValue())) << 32) | uint32_t(b[i].GetValue());
			if (output[i] != (expected ^ mask)) {
				throw InternalException("Rank lane mismatch");
			}
		}
		rows += count;
	}
}
double selfevol::AggregateExperiment::CalibrateRank(ClientContext &context, selfevol::BigIntAggregateKernel &code,
                                                    idx_t &rows, double &native_ns, double &fixed_ns) {
	using Clock = std::chrono::steady_clock;
	string_t old_keys[] = {string_t("ab"), string_t("ac")};
	string_t batch[] = {string_t("aa"), string_t("ab"), string_t("a"), string_t("ac"), string_t("abcd")};
	sel_t order[5];
	if (code.RankEncoded({batch, 5}, {old_keys, 2}, {order, 5}) != 5 || order[0] != 4 || order[1] != 2 ||
	    order[2] != 0 || order[3] != 3 || order[4] != 6) {
		throw InternalException("Encoded Top-N validation failed");
	}
	rows += 5;
	ValidatePackedRank<int8_t, int32_t>(code, rows);
	ValidatePackedRank<int32_t, int8_t>(code, rows);
	ValidatePackedRank<int32_t, int32_t>(code, rows);
	double gain = 1;
	vector<LogicalType> types {LogicalType::BIGINT};
	DataChunk chunk;
	chunk.Initialize(context, types);
	for (bool descending : {false, true}) {
		vector<BoundOrderByNode> orders;
		orders.emplace_back(descending ? OrderType::DESCENDING : OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0));
		vector<unique_ptr<Expression>> comparisons;
		comparisons.push_back(BoundComparisonExpression::CreateOnColumns(
		    context, ExpressionType::COMPARE_NOT_DISTINCT_FROM, LogicalType::BIGINT, 0, LogicalType::BIGINT, 1));
		for (bool indexed : {false, true}) {
			chunk.Reset();
			auto n = STANDARD_VECTOR_SIZE / 2;
			{
				auto writer = FlatVector::Writer<int64_t>(chunk.data[0], n);
				for (idx_t i = 0; i < n; i++) {
					writer.WriteValue(descending ? int64_t(i) : -int64_t(i));
				}
			}
			if (indexed) {
				SelectionVector sel(n);
				for (idx_t j = 0; j < n; j++) {
					sel.set_index(j, (j * 31) % n);
				}
				chunk.data[0].Slice(sel, n);
			}
			double times[2] = {};
			for (bool fixed : {false, true, true, false}) {
				TopNHeap heap(context, types, orders, comparisons, 5, 0);
				RankedKeyState rank(heap);
				auto begin = Clock::now();
				if (fixed) {
					if (!rank.Add(code, chunk.data[0])) {
						throw InternalException("Rank calibration rejected supported input");
					}
					rank.Materialize(heap.heap_data);
				} else {
					heap.Sink(chunk);
					heap.Finalize();
				}
				times[fixed] += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count();
				if ((fixed ? heap.heap_data.size() : heap.heap.size()) != 5) {
					throw InternalException("Rank calibration cardinality mismatch");
				}
				auto values = heap.heap_data.data[0].Values<int64_t>();
				for (idx_t j = 0; j < 5; j++) {
					auto item = values[fixed ? j : heap.heap[j].index];
					auto value = int64_t(n - j - 1);
					if (!item.IsValid() || item.GetValue() != (descending ? value : -value)) {
						throw InternalException("Rank calibration key mismatch");
					}
				}
				if (fixed) {
					rows += n;
				}
			}
			native_ns += times[0];
			fixed_ns += times[1];
			gain = MinValue<double>(gain, times[0] > 0 ? 1 - times[1] / times[0] : 0);
		}
	}
	return gain;
}

// A strictly monotone batch contributes at most one end of the run to the global top K.
static void PruneOrderedKeys(TopNHeap &heap, DataChunk &input) {
	const auto n = input.size();
	if (heap.orders.size() != 1 || n <= heap.heap_size) {
		return;
	}
	auto col = heap.orders.front().expression->Cast<BoundReferenceExpression>().Index();
	auto values = input.data[col].Values<int64_t>();
	if (!values[0].IsValid() || !values[n - 1].IsValid()) {
		return;
	}
	const bool ascending = values[0].GetValue() < values[n - 1].GetValue();
	auto previous = values[0].GetValue();
	for (idx_t j = 1; j < n; j++) {
		auto value = values[j];
		if (!value.IsValid() || (ascending ? value.GetValue() <= previous : value.GetValue() >= previous)) {
			return;
		}
		previous = value.GetValue();
	}
	const bool first = ascending == (heap.orders.front().type == OrderType::ASCENDING);
	input.Slice(first ? 0 : n - heap.heap_size, heap.heap_size);
}

// Reuse native boundary pruning and sort encoding. Only surviving rows own payloads.
static void AddEncoded(TopNHeap &heap, selfevol::BigIntAggregateKernel &code, DataChunk &input,
                       optional_ptr<TopNBoundaryValue> boundary) {
	std::optional<idx_t> selected;
	if (heap.orders.size() == 2 && boundary && heap.heap.size() == heap.heap_size &&
	    heap.orders[0].expression->GetReturnType() == LogicalType::BIGINT &&
	    heap.orders[1].expression->GetReturnType() == LogicalType::BIGINT) {
		auto col_x = heap.orders[0].expression->Cast<BoundReferenceExpression>().Index();
		auto col_y = heap.orders[1].expression->Cast<BoundReferenceExpression>().Index();
		auto row = heap.heap.back().index;
		auto first = heap.heap_data.data[col_x].Values<int64_t>();
		auto second = heap.heap_data.data[col_y].Values<int64_t>();
		if (second[row].IsValid()) {
			selected = code.BeforePair(
			    input.data[col_x], input.data[col_y], first[row].IsValid() ? first[row].GetValue() : 0,
			    second[row].GetValue(), heap.orders[0].type == OrderType::DESCENDING,
			    heap.orders[1].type == OrderType::DESCENDING, heap.orders[0].null_order == OrderByNullType::NULLS_FIRST,
			    !first[row].IsValid(), heap.final_sel);
			if (selected) {
				code.boundary_rows += input.size();
				if (!*selected) {
					return;
				}
				if (*selected < input.size()) {
					input.Slice(heap.final_sel, *selected);
				}
			}
		}
	}
	PruneOrderedKeys(heap, input);
	heap.sort_chunk.Reset();
	heap.executor.Execute(input, heap.sort_chunk);
	if (!selected && boundary && !heap.CheckBoundaryValues(heap.sort_chunk, input, *boundary)) {
		return;
	}
	heap.sort_keys.Reset();
	auto &v = heap.sort_keys.data[0];
	CreateSortKeyHelpers::CreateSortKey(heap.sort_chunk, heap.modifiers, v, heap.sort_key_state);
	auto keys = FlatVector::GetData<string_t>(v);
	constexpr auto bound = selfevol::BigIntAggregateKernel::MAX_ENCODED_KEYS;
	string_t prior[bound];
	idx_t indices[bound];
	sel_t order[bound];
	auto old = heap.heap.size();
	for (idx_t j = 0; j < old; j++) {
		prior[j] = heap.heap[j].sort_key;
		indices[j] = heap.heap[j].index;
	}
	auto count = code.RankEncoded(array_ptr<const string_t>(keys, input.size()), array_ptr<const string_t>(prior, old),
	                              array_ptr<sel_t>(order, heap.heap_size));
	if (boundary) {
		code.filtered_rows += input.size();
	}
	heap.heap.clear();
	idx_t matched = 0;
	for (idx_t j = 0; j < count; j++) {
		TopNEntry entry;
		auto id = order[j];
		if (id < old) {
			entry.index = indices[id];
			entry.sort_key = prior[id];
		} else {
			entry.sort_key = heap.sort_key_heap.AddBlob(keys[id - old]);
			entry.index = heap.heap_data.size() + matched;
			heap.matching_sel.set_index(matched++, id - old);
		}
		heap.heap.push_back(entry);
	}
	if (matched) {
		heap.heap_data.Append(input, heap.matching_sel, matched, VectorAppendMode::ALLOW_RESIZE);
		heap.Reduce();
		if (boundary && count == heap.heap_size) {
			boundary->UpdateValue(heap.heap.back().sort_key);
		}
	}
}

class TopNGlobalSinkState : public GlobalSinkState {
public:
	TopNGlobalSinkState(ClientContext &context, const PhysicalTopN &op)
	    : heap(context, op.types, op.orders, op.not_distinct_from, op.limit, op.offset),
	      boundary_value(op.orders[0], op.dynamic_filter),
	      code(selfevol::AggregateExperiment::BindRank(context, op, observe)) {
		if (code && op.orders.size() == 1 && op.types.size() == 1) {
			ranked = make_uniq<RankedKeyState>(heap);
		}
	}

	mutex lock;
	TopNHeap heap;
	TopNBoundaryValue boundary_value;
	selfevol::AggregateExperiment::RankObserver observe;
	const shared_ptr<selfevol::BigIntAggregateKernel> code;
	unique_ptr<RankedKeyState> ranked;
};

class TopNLocalSinkState : public LocalSinkState {
public:
	TopNLocalSinkState(ExecutionContext &context, const vector<LogicalType> &payload_types,
	                   const vector<BoundOrderByNode> &orders, const vector<unique_ptr<Expression>> &not_distinct_from,
	                   idx_t limit, idx_t offset)
	    : heap(context, payload_types, orders, not_distinct_from, limit, offset) {
	}

	TopNHeap heap;
	selfevol::FilterWork observed;
	unique_ptr<RankedKeyState> ranked;
};

unique_ptr<LocalSinkState> PhysicalTopN::GetLocalSinkState(ExecutionContext &context) const {
	return make_uniq<TopNLocalSinkState>(context, types, orders, not_distinct_from, limit, offset);
}

unique_ptr<GlobalSinkState> PhysicalTopN::GetGlobalSinkState(ClientContext &context) const {
	if (dynamic_filter) {
		dynamic_filter->Reset();
	}
	return make_uniq<TopNGlobalSinkState>(context, *this);
}

//===--------------------------------------------------------------------===//
// Sink
//===--------------------------------------------------------------------===//
SinkResultType PhysicalTopN::Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const {
	// append to the local sink state
	auto &gstate = input.global_state.Cast<TopNGlobalSinkState>();
	auto &sink = input.local_state.Cast<TopNLocalSinkState>();
	if (gstate.code) {
		if (!gstate.ranked) {
			auto rows = chunk.size();
			AddEncoded(sink.heap, *gstate.code, chunk, gstate.boundary_value);
			gstate.code->accepted += rows;
			return SinkResultType::NEED_MORE_INPUT;
		}
		if (!sink.ranked) {
			sink.ranked = make_uniq<RankedKeyState>(sink.heap);
		}
		if (!sink.ranked->native) {
			if (sink.ranked->Add(*gstate.code, chunk.data[0])) {
				sink.ranked->Boundary(sink.heap, gstate.boundary_value);
				gstate.code->accepted += chunk.size();
				return SinkResultType::NEED_MORE_INPUT;
			}
			sink.ranked->ResumeNative(sink.heap);
		}
		gstate.code->fallback += chunk.size();
	}
	using Clock = std::chrono::steady_clock;
	auto start = gstate.observe ? Clock::now() : Clock::time_point();
	auto rows = chunk.size();
	sink.heap.Sink(chunk, &gstate.boundary_value);
	sink.heap.Reduce();
	if (gstate.observe) {
		sink.observed.Add(rows, rows, true,
		                  std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
	}
	return SinkResultType::NEED_MORE_INPUT;
}

//===--------------------------------------------------------------------===//
// Combine
//===--------------------------------------------------------------------===//
SinkCombineResultType PhysicalTopN::Combine(ExecutionContext &context, OperatorSinkCombineInput &input) const {
	auto &gstate = input.global_state.Cast<TopNGlobalSinkState>();
	auto &lstate = input.local_state.Cast<TopNLocalSinkState>();

	if (gstate.code) {
		if (!gstate.ranked) {
			auto &local = lstate.heap;
			if (!local.heap.empty()) {
				SelectionVector sel(local.heap.size());
				for (idx_t j = 0; j < local.heap.size(); j++) {
					sel.set_index(j, local.heap[j].index);
				}
				DataChunk survivors;
				survivors.Initialize(local.allocator, types);
				local.heap_data.Copy(survivors, sel, local.heap.size());
				lock_guard<mutex> guard(gstate.lock);
				AddEncoded(gstate.heap, *gstate.code, survivors, nullptr);
			}
			return SinkCombineResultType::FINISHED;
		}
		if (!lstate.ranked) {
			return SinkCombineResultType::FINISHED;
		}
		lock_guard<mutex> guard(gstate.lock);
		if (!lstate.ranked->native && !gstate.ranked->native) {
			if (gstate.ranked->Buffered()) {
				gstate.ranked->Merge(*lstate.ranked);
				return SinkCombineResultType::FINISHED;
			}
			lstate.ranked->Materialize(lstate.heap.heap_data);
			if (gstate.ranked->Add(*gstate.code, lstate.heap.heap_data.data[0])) {
				return SinkCombineResultType::FINISHED;
			}
			lstate.heap.heap_data.Reset();
		}
		if (!gstate.ranked->native) {
			gstate.ranked->ResumeNative(gstate.heap);
		}
		if (!lstate.ranked->native) {
			lstate.ranked->ResumeNative(lstate.heap);
		}
		lstate.heap.Finalize();
		gstate.heap.Combine(lstate.heap);
		return SinkCombineResultType::FINISHED;
	}
	if (gstate.observe && lstate.observed.blocks) {
		gstate.observe(lstate.observed);
	}
	// scan the local top N and append it to the global heap
	lstate.heap.Finalize();
	lock_guard<mutex> guard(gstate.lock);
	gstate.heap.Combine(lstate.heap);

	return SinkCombineResultType::FINISHED;
}

//===--------------------------------------------------------------------===//
// Finalize
//===--------------------------------------------------------------------===//
SinkFinalizeType PhysicalTopN::Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
                                        OperatorSinkFinalizeInput &input) const {
	auto &gstate = input.global_state.Cast<TopNGlobalSinkState>();
	// global finalize: compute the final top N
	if (gstate.ranked && !gstate.ranked->native) {
		// Materialize in final order so the source only needs payload indices.
		gstate.ranked->Materialize(gstate.heap.heap_data);
		for (idx_t j = 0; j < gstate.heap.heap_data.size(); j++) {
			TopNEntry entry {};
			entry.index = j;
			gstate.heap.heap.push_back(entry);
		}
	} else {
		gstate.heap.Finalize();
	}
	return SinkFinalizeType::READY;
}

//===--------------------------------------------------------------------===//
// Source
//===--------------------------------------------------------------------===//
class TopNLocalSourceState : public LocalSourceState {
public:
	idx_t pos = DConstants::INVALID_INDEX;
	idx_t end = DConstants::INVALID_INDEX;
	idx_t batch_index = DConstants::INVALID_INDEX;
};

class TopNGlobalSourceState : public GlobalSourceState {
public:
	explicit TopNGlobalSourceState(TopNGlobalSinkState &sink_p) : sink(sink_p), batch_index(0) {
		sink.heap.InitializeScan(state, true);
		total_rows = state.scan_order.size() - MinValue<idx_t>(sink.heap.offset, state.scan_order.size());
	}

	idx_t MaxThreads() override {
		return MaxValue<idx_t>(sink.heap.heap.size() / TUPLES_PER_BATCH, 1);
	}

public:
	static constexpr idx_t CHUNKS_PER_BATCH = 60;
	static constexpr idx_t TUPLES_PER_BATCH = CHUNKS_PER_BATCH * STANDARD_VECTOR_SIZE;

	TopNGlobalSinkState &sink;
	TopNScanState state;
	idx_t batch_index;
	idx_t total_rows;
	atomic<idx_t> rows_scanned {0};
};

unique_ptr<GlobalSourceState> PhysicalTopN::GetGlobalSourceState(ClientContext &context) const {
	return make_uniq<TopNGlobalSourceState>(this->sink_state->Cast<TopNGlobalSinkState>());
}

ProgressData PhysicalTopN::GetProgress(ClientContext &context, GlobalSourceState &gstate) const {
	auto &state = gstate.Cast<TopNGlobalSourceState>();
	if (state.total_rows == 0) {
		return ProgressData {1.0, 1.0, false};
	}
	return ProgressData {double(state.rows_scanned.load()), double(state.total_rows), false};
}

unique_ptr<LocalSourceState> PhysicalTopN::GetLocalSourceState(ExecutionContext &context,
                                                               GlobalSourceState &gstate) const {
	return make_uniq<TopNLocalSourceState>();
}

SourceResultType PhysicalTopN::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
                                               OperatorSourceInput &input) const {
	if (limit == 0) {
		return SourceResultType::FINISHED;
	}
	auto &sink = sink_state->Cast<TopNGlobalSinkState>();
	auto &gstate = input.global_state.Cast<TopNGlobalSourceState>();
	auto &lstate = input.local_state.Cast<TopNLocalSourceState>();

	if (lstate.pos == lstate.end) {
		// Obtain new scan indices from the global state
		annotated_lock_guard<annotated_mutex> guard(gstate.lock);
		lstate.pos = gstate.state.pos;
		gstate.state.pos += TopNGlobalSourceState::TUPLES_PER_BATCH;
		lstate.end = gstate.state.pos;
		lstate.batch_index = gstate.batch_index++;
	}

	sink.heap.Scan(gstate.state, chunk, lstate.pos);
	gstate.rows_scanned.fetch_add(chunk.size(), std::memory_order_relaxed);

	return chunk.size() == 0 ? SourceResultType::FINISHED : SourceResultType::HAVE_MORE_OUTPUT;
}

OperatorPartitionData PhysicalTopN::GetPartitionData(ExecutionContext &context, DataChunk &chunk,
                                                     GlobalSourceState &gstate_p, LocalSourceState &lstate_p,
                                                     const OperatorPartitionInfo &partition_info) const {
	if (partition_info.RequiresPartitionColumns()) {
		throw InternalException("PhysicalOrder::GetPartitionData: partition columns not supported");
	}
	auto &lstate = lstate_p.Cast<TopNLocalSourceState>();
	return OperatorPartitionData(lstate.batch_index);
}

InsertionOrderPreservingMap<string> PhysicalTopN::ParamsToString() const {
	InsertionOrderPreservingMap<string> result;
	result["Top"] = to_string(limit);
	if (offset > 0) {
		result["Offset"] = to_string(offset);
	}

	string orders_info;
	for (idx_t i = 0; i < orders.size(); i++) {
		if (i > 0) {
			orders_info += "\n";
		}
		orders_info += orders[i].expression->ToString() + " ";
		orders_info += orders[i].type == OrderType::DESCENDING ? "DESC" : "ASC";
	}
	result["Order By"] = orders_info;
	SetEstimatedCardinality(result, estimated_cardinality);
	return result;
}

} // namespace duckdb
