#include "duckdb/execution/operator/order/physical_order.hpp"

#include "duckdb/common/sorting/sort.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/types/column/column_data_scan_states.hpp"
#include "duckdb/common/map.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/execution/operator/helper/physical_streaming_limit.hpp"
#include "duckdb/execution/operator/set/physical_union.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "duckdb/selfevol/feedback/workload_profile.hpp"
#include <chrono>
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/parallel/task_scheduler.hpp"

namespace duckdb {

PhysicalOrder::PhysicalOrder(PhysicalPlan &physical_plan, vector<LogicalType> types, vector<BoundOrderByNode> orders,
                             vector<idx_t> projections, idx_t estimated_cardinality, bool is_index_sort_p)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::ORDER_BY, std::move(types), estimated_cardinality),
      orders(std::move(orders)), projections(std::move(projections)), is_index_sort(is_index_sort_p) {
}

//===--------------------------------------------------------------------===//
// Sink
//===--------------------------------------------------------------------===//
// Strictly ordered leading keys make suffix comparisons unnecessary. Keep all columns for native replay.
class OrderedPayload {
public:
	static bool Supports(const PhysicalOrder &op) {
		if (op.types.size() < 2 || op.types.size() > 3 || op.orders.empty() || op.orders.size() > op.types.size() ||
		    (op.orders.size() == op.types.size() && op.types.size() == 2)) {
			return false;
		}
		for (auto &type : op.types) {
			if (type != LogicalType::INTEGER && type != LogicalType::TINYINT && type != LogicalType::DATE &&
			    type != LogicalType::VARCHAR) {
				return false;
			}
		}
		for (auto &order : op.orders) {
			auto &expr = *order.expression;
			if (expr.GetExpressionClass() != ExpressionClass::BOUND_REF ||
			    (order.type != OrderType::ASCENDING && order.type != OrderType::DESCENDING)) {
				return false;
			}
			auto slot = expr.Cast<BoundReferenceExpression>().Index();
			if (slot >= op.types.size() || expr.GetReturnType() != op.types[slot]) {
				return false;
			}
		}
		return op.orders.front().expression->GetReturnType() == LogicalType::INTEGER;
	}
	OrderedPayload(ClientContext &context, const PhysicalOrder &op)
	    : data(context, op.types), column(op.orders.front().expression->Cast<BoundReferenceExpression>().Index()),
	      mask(op.orders.front().type == OrderType::ASCENDING ? 0x8000000080000000ULL : 0x7fffffff7fffffffULL),
	      budget(MinValue<idx_t>(idx_t(2) << 30, BufferManager::GetBufferManager(context).GetMaxMemory() / 2)) {
		data.InitializeAppend(append);
		data.InitializeScanChunk(buffer);
		data.InitializeScan(scan, ColumnDataScanProperties::DISALLOW_ZERO_COPY);
	}
	bool Add(DataChunk &input, const selfevol::BigIntAggregateKernel &kernel) {
		const auto used = data.AllocationSize();
		const auto bytes = input.GetDataSize();
		if (input.size() > STANDARD_VECTOR_SIZE || used >= budget || bytes > budget - used) {
			return false;
		}
		auto left = budget - used - bytes;
		for (auto &v : input.data) {
			if (v.GetType() != LogicalType::VARCHAR) {
				continue;
			}
			for (auto value : v.ValidValues<string_t>()) {
				auto &str = value.GetValue();
				if (!str.IsInlined()) {
					if (str.GetSize() > left) {
						return false;
					}
					left -= str.GetSize();
				}
			}
		}
		uint64_t keys[STANDARD_VECTOR_SIZE];
		auto &key = input.data[column];
		if (!kernel.Pack(key, key, mask, {keys, input.size()}) || (data.Count() && keys[0] <= last)) {
			return false;
		}
		for (idx_t j = 1; j < input.size(); j++) {
			if (keys[j] <= keys[j - 1]) {
				return false;
			}
		}
		data.Append(append, input);
		last = keys[input.size() - 1];
		return true;
	}
	void Read(DataChunk &output, idx_t pos, idx_t n) {
		if (!data.Seek(pos, scan, buffer)) {
			throw InternalException("Missing ordered payload");
		}
		auto offset = pos - scan.current_row_index;
		output.Slice(buffer, offset, offset + MinValue<idx_t>(n, buffer.size() - offset));
	}

private:
	ColumnDataCollection data;
	ColumnDataAppendState append;
	ColumnDataScanState scan;
	DataChunk buffer;
	const idx_t column;
	const uint64_t mask;
	const idx_t budget;
	uint64_t last = 0;
};

// Only cardinality-preserving, non-throwing widening projections may be skipped.
optional_ptr<PhysicalStreamingLimit> selfevol::AggregateExperiment::OrderedLimit(ExecutionContext &context,
                                                                                 bool allow_ordered_union) {
	if (!context.pipeline) {
		return nullptr;
	}
	auto ops = context.pipeline->GetOperators();
	if (ops.empty() || ops[0].get().type != PhysicalOperatorType::ORDER_BY) {
		return nullptr;
	}
	for (idx_t i = 1; i < ops.size(); i++) {
		auto &op = ops[i].get();
		if (op.children.size() != 1) {
			return nullptr;
		}
		auto &child_op = op.children[0].get();
		if (&child_op != &ops[i - 1].get()) {
			if (!allow_ordered_union || i != 1 || child_op.type != PhysicalOperatorType::UNION ||
			    child_op.Cast<PhysicalUnion>().allow_out_of_order) {
				return nullptr;
			}
			bool found = false;
			for (auto &branch : child_op.children) {
				found |= &branch.get() == &ops[0].get();
			}
			if (!found) {
				return nullptr;
			}
		}
		if (op.type == PhysicalOperatorType::STREAMING_LIMIT) {
			return op.Cast<PhysicalStreamingLimit>();
		}
		if (op.type != PhysicalOperatorType::PROJECTION) {
			return nullptr;
		}
		for (auto &expr : op.Cast<PhysicalProjection>().select_list) {
			if (expr->GetExpressionClass() == ExpressionClass::BOUND_REF) {
				continue;
			}
			if (!BoundCastExpression::IsCast(*expr)) {
				return nullptr;
			}
			auto &child = BoundCastExpression::Child(expr->Cast<BoundFunctionExpression>());
			auto &src = child.GetReturnType();
			auto &dst = expr->GetReturnType();
			bool widening =
			    (src == LogicalType::TINYINT && (dst == LogicalType::BIGINT || dst == LogicalType::SMALLINT)) ||
			    (src == LogicalType::INTEGER && dst == LogicalType::BIGINT) ||
			    (src == LogicalType::UTINYINT && dst == LogicalType::UBIGINT);
			if (child.GetExpressionClass() != ExpressionClass::BOUND_REF || !widening) {
				return nullptr;
			}
		}
	}
	return nullptr;
}

// Both ordered fields are the entire row. No row identity or payload is lost by packing.
class PackedOrder {
public:
	static unique_ptr<PackedOrder> Bind(const PhysicalOrder &op, ClientContext &context,
	                                    selfevol::AggregateExperiment::RankObserver &observe) {
		if (op.is_index_sort || op.orders.empty() || op.types.empty() || op.types.size() > 3 ||
		    op.children.size() != 1 || op.children[0].get().types != op.types ||
		    TaskScheduler::GetScheduler(context).NumberOfThreads() != 1) {
			return nullptr;
		}
		if (!op.projections.empty()) {
			if (op.projections.size() != op.types.size()) {
				return nullptr;
			}
			for (idx_t j = 0; j < op.types.size(); j++) {
				if (op.projections[j] != j) {
					return nullptr;
				}
			}
		}
		if (op.types.size() != op.orders.size() || op.orders.size() > 2) {
			if (!OrderedPayload::Supports(op)) {
				return nullptr;
			}

			auto kernel = selfevol::AggregateExperiment::ActiveRank(context, observe);
			if (!kernel) {
				return nullptr;
			}
			auto result = make_uniq<PackedOrder>();
			result->code = std::move(kernel);
			result->payload = make_uniq<OrderedPayload>(context, op);
			return result;
		}
		for (auto &type : op.types) {
			if (type != LogicalType::INTEGER && type != LogicalType::TINYINT && type != LogicalType::DATE &&
			    type != LogicalType::VARCHAR) {
				return nullptr;
			}
		}
		if (op.types.size() == 2 && op.types[0] != LogicalType::INTEGER && op.types[1] != LogicalType::INTEGER) {
			return nullptr;
		}
		idx_t columns[2];
		uint64_t mask = 0;
		for (idx_t i = 0; i < 2; i++) {
			auto &order = op.orders[i % op.orders.size()];
			auto &expr = *order.expression;
			if (expr.GetExpressionClass() != ExpressionClass::BOUND_REF ||
			    (order.type != OrderType::ASCENDING && order.type != OrderType::DESCENDING)) {
				return nullptr;
			}
			columns[i] = expr.Cast<BoundReferenceExpression>().Index();
			if (columns[i] >= op.types.size() || expr.GetReturnType() != op.types[columns[i]]) {
				return nullptr;
			}
			mask = (mask << 32) | (order.type == OrderType::ASCENDING ? 0x80000000ULL : 0x7fffffffULL);
		}
		if (op.orders.size() == 2 && columns[0] == columns[1]) {
			return nullptr;
		}
		using Mode = selfevol::AggregateExperiment::RankMode;
		const bool scalar = op.types.size() == 1 && op.types[0] == LogicalType::INTEGER;
		const auto mode = std::find(op.types.begin(), op.types.end(), LogicalType::VARCHAR) != op.types.end()
		                      ? Mode::TEXT_ORDER
		                  : scalar ? Mode::SCALAR_ORDER
		                           : Mode::PAIR_ORDER;
		auto code = selfevol::AggregateExperiment::ActiveRank(context, observe, mode);
		if (!code) {
			return nullptr;
		}
		auto &manager = BufferManager::GetBufferManager(context);
		auto cap =
		    MinValue<idx_t>(1ULL << 30, manager.GetMaxMemory() / 4) / (scalar ? sizeof(uint32_t) : sizeof(uint64_t));
		if (cap < STANDARD_VECTOR_SIZE || manager.GetUsedMemory() > manager.GetMaxMemory() / 2) {
			return nullptr;
		}
		auto result = make_uniq<PackedOrder>();
		for (idx_t j = 0; j < 2; j++) {
			auto &order = op.orders[j % op.orders.size()];
			if (order.null_order != OrderByNullType::NULLS_FIRST && order.null_order != OrderByNullType::NULLS_LAST) {
				return nullptr;
			}
			bool low = (order.null_order == OrderByNullType::NULLS_FIRST) == (order.type == OrderType::ASCENDING);
			result->null_key[columns[j]] = low ? INT32_MIN : INT32_MAX;
		}
		result->code = std::move(code);
		result->first = columns[0];
		result->mask = mask;
		result->capacity = cap;
		result->scalar = scalar;
		return result;
	}
	// Midpoints preserve byte order without renumbering buffered keys. Exhaustion triggers native replay.
	bool EncodeText(const Vector &input, idx_t col) {
		if (!expanded) {
			expanded = make_uniq<Vector>(LogicalType::INTEGER);
		}
		auto writer = FlatVector::Writer<int32_t>(*expanded, input.size());
		for (auto entry : input.Values<string_t>()) {
			if (!entry.IsValid()) {
				writer.WriteValue(null_key[col]);
				continue;
			}
			auto key = entry.GetValue();
			if (key.GetSize() > 64) {
				writer.Truncate();
				return false;
			}
			auto text = key.GetString();
			auto found = labels.lower_bound(text);
			if (found != labels.end() && found->first == text) {
				writer.WriteValue(found->second);
				continue;
			}
			int64_t high = found == labels.end() ? INT32_MAX : found->second;
			int64_t low = found == labels.begin() ? INT32_MIN : std::prev(found)->second;
			if (labels.size() >= 256 || high - low < 2) {
				writer.Truncate();
				return false;
			}
			auto codepoint = NumericCast<int32_t>(low + (high - low) / 2);
			labels.emplace_hint(found, text, codepoint);
			strings.emplace(codepoint, std::move(text));
			writer.WriteValue(codepoint);
		}
		return true;
	}
	bool Expand(const Vector &input, idx_t col) {
		if (!expanded) {
			expanded = make_uniq<Vector>(LogicalType::INTEGER);
		}
		auto writer = FlatVector::Writer<int32_t>(*expanded, input.size());
		if (input.GetType() == LogicalType::DATE) {
			for (auto v : input.Values<date_t>()) {
				if (v.IsValid() && v.GetValue().days == null_key[col]) {
					writer.Truncate();
					return false;
				}
				writer.WriteValue(v.IsValid() ? v.GetValue().days : null_key[col]);
			}
		} else {
			for (auto v : input.Values<int8_t>()) {
				writer.WriteValue(v.IsValid() ? int32_t(v.GetValue()) : null_key[col]);
			}
		}
		return true;
	}
	bool Add(ClientContext &ctx, DataChunk &input) {
		if (!input.size()) {
			return true;
		}
		if (payload) {
			if (!payload->Add(input, *code)) {
				return false;
			}
			size += input.size();
			return true;
		}
		if (input.size() > capacity - size) {
			return false;
		}
		if (!size) {
			try {
				data = BufferAllocator::Get(ctx).Allocate(capacity * (scalar ? sizeof(uint32_t) : sizeof(uint64_t)));
			} catch (OutOfMemoryException &) {
				return false;
			}
		}
		if (scalar) {
			uint64_t packed[STANDARD_VECTOR_SIZE];
			if (input.size() > STANDARD_VECTOR_SIZE ||
			    !code->Pack(input.data[0], input.data[0], mask, {packed, input.size()})) {
				return false;
			}
			// A single key needs just the high word. Keep only that word through selection and replay.
			for (idx_t j = 0; j < input.size(); j++) {
				ScalarKeys()[size + j] = uint32_t(packed[j] >> 32);
			}
			size += input.size();
			return true;
		}
		array_ptr<uint64_t> output(Keys() + size, input.size());
		if (input.ColumnCount() == 1) {
			auto &value = input.data[0];
			if (value.GetType() == LogicalType::INTEGER) {
				if (!code->Pack(value, value, mask, output)) {
					return false;
				}
			} else {
				if (value.GetType() == LogicalType::VARCHAR) {
					if (!EncodeText(value, 0)) {
						return false;
					}
				} else if (!Expand(value, 0)) {
					return false;
				}
				if (!code->Pack(*expanded, *expanded, mask, output)) {
					return false;
				}
			}
		} else if (input.data[0].GetType() == LogicalType::DATE || input.data[1].GetType() == LogicalType::DATE) {
			idx_t col = input.data[0].GetType() == LogicalType::DATE ? 0 : 1;
			if (!Expand(input.data[col], col)) {
				return false;
			}
			auto &other = input.data[1 - col];
			if (!code->Pack(first == col ? *expanded : other, first == col ? other : *expanded, mask, output)) {
				return false;
			}
		} else if (input.data[0].GetType() == LogicalType::VARCHAR || input.data[1].GetType() == LogicalType::VARCHAR) {
			idx_t col = input.data[0].GetType() == LogicalType::VARCHAR ? 0 : 1;
			if (!EncodeText(input.data[col], col)) {
				return false;
			}
			auto &other = input.data[1 - col];
			if (!code->Pack(first == col ? *expanded : other, first == col ? other : *expanded, mask, output)) {
				return false;
			}
		} else if (!code->Pack(input.data[first], input.data[1 - first], mask, output)) {
			// The unused part of a signed byte's 32-bit lane can represent NULL exactly.
			idx_t small = input.data[0].GetType() == LogicalType::TINYINT ? 0 : 1;
			if (input.data[small].GetType() != LogicalType::TINYINT) {
				return false;
			}
			if (!Expand(input.data[small], small)) {
				return false;
			}
			auto &other = input.data[1 - small];
			if (!code->Pack(first == small ? *expanded : other, first == small ? other : *expanded, mask, output)) {
				return false;
			}
		}
		size += input.size();
		return true;
	}
	uint32_t *ScalarKeys() {
		return reinterpret_cast<uint32_t *>(data.get());
	}
	uint64_t *Keys() {
		return reinterpret_cast<uint64_t *>(data.get());
	}
	template <class T>
	void Write(Vector &column, idx_t index, idx_t pos, idx_t n) {
		auto writer = FlatVector::Writer<T>(column, n);
		auto shift = index == first ? 32 : 0;
		for (idx_t j = 0; j < n; j++) {
			auto bits =
			    scalar ? ScalarKeys()[pos + j] ^ uint32_t(mask >> 32) : uint32_t((Keys()[pos + j] ^ mask) >> shift);
			int32_t value;
			memcpy(&value, &bits, sizeof(value));
			if ((sizeof(T) == 1 || std::is_same<T, date_t>::value) && value == null_key[index]) {
				writer.WriteNull();
			} else {
				writer.WriteValue(static_cast<T>(value));
			}
		}
	}
	void Unpack(DataChunk &output, idx_t pos, idx_t n) {
		if (payload) {
			payload->Read(output, pos, n);
			return;
		}
		for (idx_t j = 0; j < output.ColumnCount(); j++) {
			auto &v = output.data[j];
			if (v.GetType() == LogicalType::INTEGER) {
				Write<int32_t>(v, j, pos, n);
			} else if (v.GetType() == LogicalType::DATE) {
				Write<date_t>(v, j, pos, n);
			} else if (v.GetType() == LogicalType::VARCHAR) {
				auto writer = FlatVector::Writer<string_t>(v, n);
				auto shift = j == first ? 32 : 0;
				for (idx_t row = 0; row < n; row++) {
					auto bits = uint32_t((Keys()[pos + row] ^ mask) >> shift);
					int32_t label;
					memcpy(&label, &bits, sizeof(label));
					if (label == null_key[j]) {
						writer.WriteNull();
					} else {
						writer.WriteValue(string_t(strings.at(label)));
					}
				}
			} else {
				Write<int8_t>(v, j, pos, n);
			}
		}
		output.CheckCardinality(n);
	}
	void Order(ExecutionContext &context) {
		idx_t take = size;
		if (auto limit = selfevol::AggregateExperiment::OrderedLimit(context)) {
			selfevol::AggregateExperiment::Seek(*limit, position, take);
		}
		code->filtered_rows += MinValue(position, size);
		position = MinValue(position, size);
		end = position + MinValue(size - position, take);
		if (payload || position == end) {
			return;
		}
		if (scalar) {
			Select(context, ScalarKeys());
		} else {
			Select(context, Keys());
		}
	}
	template <class Iter>
	void Select(ExecutionContext &context, Iter begin) {
		auto stop = begin + size;
		if (std::is_sorted(begin, stop)) {
			return;
		}
		context.client.InterruptCheck();
		if (position) {
			std::nth_element(begin, begin + position, stop);
		}
		context.client.InterruptCheck();
		if (end < size) {
			std::nth_element(begin + position, begin + end, stop);
		}
		std::sort(begin + position, begin + end);
	}
	shared_ptr<selfevol::BigIntAggregateKernel> code;
	unique_ptr<OrderedPayload> payload;
	AllocatedData data;
	unique_ptr<Vector> expanded;
	int32_t null_key[2];
	map<string, int32_t> labels;
	map<int32_t, string> strings;
	bool scalar = false;
	idx_t first = 0, capacity = 0, size = 0, position = 0, end = 0;
	uint64_t mask = 0;
};

class OrderGlobalSinkState : public GlobalSinkState {
public:
	OrderGlobalSinkState(const PhysicalOrder &op, ClientContext &context)
	    : sort(context, op.orders, op.children[0].get().types, op.projections, op.is_index_sort),
	      state(sort.GetGlobalSinkState(context)), packed(PackedOrder::Bind(op, context, observe)) {
	}

public:
	Sort sort;
	unique_ptr<GlobalSinkState> state;
	selfevol::AggregateExperiment::RankObserver observe;
	unique_ptr<PackedOrder> packed;
	idx_t MaxThreads(idx_t source_max_threads) override {
		return packed ? 1 : source_max_threads;
	}
};

class OrderLocalSinkState : public LocalSinkState {
public:
	OrderLocalSinkState() {
	}

public:
	unique_ptr<LocalSinkState> state;
	selfevol::FilterWork observed;
	std::optional<int32_t> previous;
	bool eligible = true;

	// Reject the entire stream on a tie, reversal or NULL, including across batch boundaries.
	bool CheckOrder(const BoundOrderByNode &order, const DataChunk &chunk) {
		auto slot = order.expression->Cast<BoundReferenceExpression>().Index();
		for (auto value : chunk.data[slot].Values<int32_t>()) {
			if (!value.IsValid() ||
			    (previous && (order.type == OrderType::ASCENDING ? value.GetValue() <= *previous
			                                                     : value.GetValue() >= *previous))) {
				return false;
			}
			previous = value.GetValue();
		}
		return true;
	}
};

unique_ptr<LocalSinkState> PhysicalOrder::GetLocalSinkState(ExecutionContext &) const {
	return make_uniq<OrderLocalSinkState>();
}

unique_ptr<GlobalSinkState> PhysicalOrder::GetGlobalSinkState(ClientContext &context) const {
	return make_uniq<OrderGlobalSinkState>(*this, context);
}

SinkResultType PhysicalOrder::Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const {
	auto &gstate = input.global_state.Cast<OrderGlobalSinkState>();
	auto &lstate = input.local_state.Cast<OrderLocalSinkState>();
	// Avoid materializing an ordered payload for a short initial batch.
	if (gstate.packed && gstate.packed->payload && !gstate.packed->size && chunk.size() < STANDARD_VECTOR_SIZE) {
		gstate.packed.reset();
	}
	if (gstate.packed && gstate.packed->Add(context.client, chunk)) {
		return SinkResultType::NEED_MORE_INPUT;
	}
	if (!lstate.state) {
		lstate.state = gstate.sort.GetLocalSinkState(context);
	}
	if (gstate.packed) {
		auto prior = std::move(gstate.packed);
		prior->code->fallback += prior->size + chunk.size();
		DataChunk replay;
		replay.Initialize(context.client, types);
		OperatorSinkInput target {*gstate.state, *lstate.state, input.interrupt_state};
		for (idx_t pos = 0; pos < prior->size;) {
			context.client.InterruptCheck();
			replay.Reset();
			prior->Unpack(replay, pos, MinValue<idx_t>(STANDARD_VECTOR_SIZE, prior->size - pos));
			pos += replay.size();
			if (gstate.sort.Sink(context, replay, target) != SinkResultType::NEED_MORE_INPUT) {
				throw InternalException("Unexpected native sort replay result");
			}
		}
	}
	OperatorSinkInput sort_input {*gstate.state, *lstate.state, input.interrupt_state};
	if (gstate.observe && lstate.eligible) {
		if (types.size() != orders.size() || orders.size() > 2) {
			lstate.eligible = lstate.CheckOrder(orders.front(), chunk);
		}
		if (lstate.eligible) {
			using Clock = std::chrono::steady_clock;
			auto rows = chunk.size();
			auto begin = Clock::now();
			auto result = gstate.sort.Sink(context, chunk, sort_input);
			lstate.observed.Add(rows, rows, true,
			                    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count());
			return result;
		}
	}
	return gstate.sort.Sink(context, chunk, sort_input);
}

SinkCombineResultType PhysicalOrder::Combine(ExecutionContext &context, OperatorSinkCombineInput &input) const {
	auto &gstate = input.global_state.Cast<OrderGlobalSinkState>();
	auto &lstate = input.local_state.Cast<OrderLocalSinkState>();
	if (!lstate.state) {
		return SinkCombineResultType::FINISHED;
	}
	if (gstate.observe && lstate.eligible && lstate.observed.rows) {
		gstate.observe(lstate.observed);
	}
	OperatorSinkCombineInput sort_input {*gstate.state, *lstate.state, input.interrupt_state};
	return gstate.sort.Combine(context, sort_input);
}

SinkFinalizeType PhysicalOrder::Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
                                         OperatorSinkFinalizeInput &input) const {
	auto &gstate = input.global_state.Cast<OrderGlobalSinkState>();
	if (gstate.packed) {
		gstate.packed->code->accepted += gstate.packed->size;
		return SinkFinalizeType::READY;
	}
	OperatorSinkFinalizeInput sort_input {*gstate.state, input.interrupt_state};
	return gstate.sort.Finalize(context, sort_input);
}

ProgressData PhysicalOrder::GetSinkProgress(ClientContext &context, GlobalSinkState &gstate_p,
                                            const ProgressData source_progress) const {
	auto &gstate = gstate_p.Cast<OrderGlobalSinkState>();
	return gstate.sort.GetSinkProgress(context, *gstate.state, source_progress);
}

//===--------------------------------------------------------------------===//
// Source
//===--------------------------------------------------------------------===//
class OrderGlobalSourceState : public GlobalSourceState {
public:
	explicit OrderGlobalSourceState(ClientContext &context, OrderGlobalSinkState &sink)
	    : sort(sink.sort), packed(sink.packed.get()) {
		if (packed) {
			packed->position = 0;
			packed->end = 0;
		} else {
			state = sort.GetGlobalSourceState(context, *sink.state);
		}
	}

public:
	idx_t MaxThreads() override {
		return packed ? 1 : state->MaxThreads();
	}

public:
	Sort &sort;
	optional_ptr<PackedOrder> packed;
	bool started = false;
	unique_ptr<GlobalSourceState> state;
};

class OrderLocalSourceState : public LocalSourceState {
public:
	explicit OrderLocalSourceState(ExecutionContext &context, OrderGlobalSourceState &gstate) {
		if (!gstate.packed) {
			state = gstate.sort.GetLocalSourceState(context, *gstate.state);
		}
	}

public:
	unique_ptr<LocalSourceState> state;
};

unique_ptr<LocalSourceState> PhysicalOrder::GetLocalSourceState(ExecutionContext &context,
                                                                GlobalSourceState &gstate_p) const {
	auto &gstate = gstate_p.Cast<OrderGlobalSourceState>();
	return make_uniq<OrderLocalSourceState>(context, gstate);
}

unique_ptr<GlobalSourceState> PhysicalOrder::GetGlobalSourceState(ClientContext &context) const {
	return make_uniq<OrderGlobalSourceState>(context, sink_state->Cast<OrderGlobalSinkState>());
}

SourceResultType PhysicalOrder::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
                                                OperatorSourceInput &input) const {
	auto &gstate = input.global_state.Cast<OrderGlobalSourceState>();
	auto &lstate = input.local_state.Cast<OrderLocalSourceState>();
	if (gstate.packed) {
		auto &rank = *gstate.packed;
		if (!gstate.started) {
			rank.Order(context);
			gstate.started = true;
		}
		if (rank.position == rank.end) {
			return SourceResultType::FINISHED;
		}
		auto n = MinValue<idx_t>(STANDARD_VECTOR_SIZE, rank.end - rank.position);
		rank.Unpack(chunk, rank.position, n);
		rank.position += chunk.size();
		return SourceResultType::HAVE_MORE_OUTPUT;
	}
	OperatorSourceInput sort_input {*gstate.state, *lstate.state, input.interrupt_state};
	return gstate.sort.GetData(context, chunk, sort_input);
}

OperatorPartitionData PhysicalOrder::GetPartitionData(ExecutionContext &context, DataChunk &chunk,
                                                      GlobalSourceState &gstate_p, LocalSourceState &lstate_p,
                                                      const OperatorPartitionInfo &partition_info) const {
	auto &gstate = gstate_p.Cast<OrderGlobalSourceState>();
	auto &lstate = lstate_p.Cast<OrderLocalSourceState>();
	if (partition_info.RequiresPartitionColumns()) {
		throw InternalException("PhysicalOrder::GetPartitionData: partition columns not supported");
	}
	if (gstate.packed) {
		return OperatorPartitionData(0);
	}
	return gstate.sort.GetPartitionData(context, chunk, *gstate.state, *lstate.state, partition_info);
}

ProgressData PhysicalOrder::GetProgress(ClientContext &context, GlobalSourceState &gstate_p) const {
	auto &gstate = gstate_p.Cast<OrderGlobalSourceState>();
	if (gstate.packed) {
		return ProgressData();
	}
	return gstate.sort.GetProgress(context, *gstate.state);
}

InsertionOrderPreservingMap<string> PhysicalOrder::ParamsToString() const {
	InsertionOrderPreservingMap<string> result;
	string orders_info;
	for (idx_t i = 0; i < orders.size(); i++) {
		if (i > 0) {
			orders_info += "\n";
		}
		orders_info += orders[i].expression->ToString() + " ";
		orders_info += orders[i].type == OrderType::DESCENDING ? "DESC" : "ASC";
	}
	result["__order_by__"] = orders_info;
	SetEstimatedCardinality(result, estimated_cardinality);
	return result;
}

} // namespace duckdb
