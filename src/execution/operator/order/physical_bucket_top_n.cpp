#include "duckdb/execution/operator/order/physical_top_n.hpp"
#include "duckdb/common/sorting/sort.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/types/column/column_data_scan_states.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/top_n_plan.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"

namespace duckdb {
namespace {

// Each TINYINT value and NULL have a separate rank in the requested order.
struct BucketOrder {
	explicit BucketOrder(const BoundOrderByNode &key)
	    : column(key.expression->Cast<BoundReferenceExpression>().Index()),
	      descending(key.type == OrderType::DESCENDING), nulls_first(key.null_order == OrderByNullType::NULLS_FIRST) {
	}

	template <class ENTRY>
	idx_t Rank(const ENTRY &value) const {
		if (!value.IsValid()) {
			return nulls_first ? 0 : 256;
		}
		const auto rank = idx_t(int32_t(value.GetValue()) + 128);
		return (descending ? 255 - rank : rank) + idx_t(nulls_first);
	}

	const idx_t column;
	const bool descending;
	const bool nulls_first;
};

struct BucketSink final : GlobalSinkState {
	BucketSink(ClientContext &context, const PhysicalTopN &op) : order(op.orders.front()), data(context, op.types) {
		data.InitializeAppend(append);
	}

	BucketOrder order;
	idx_t counts[257] = {};
	ColumnDataCollection data;
	ColumnDataAppendState append;
};

struct BucketSource final : GlobalSourceState {
	BucketSource(const PhysicalTopN &op, const BucketSink &sink) : skip(op.offset), remaining(op.limit) {
		// Subtract only whole groups. A page crossing a boundary must sort both endpoints.
		while (first < 257 && skip >= sink.counts[first]) {
			skip -= sink.counts[first++];
		}
		last = first;
		idx_t covered = 0;
		while (last < 257 && covered < skip + remaining) {
			covered += sink.counts[last++];
		}
		if (!covered) {
			remaining = 0;
		}
	}

	void Prepare(ExecutionContext &context, InterruptState &interrupt, const PhysicalTopN &op, const BucketSink &sink) {
		sort = make_uniq<Sort>(context.client, op.orders, op.types, vector<idx_t> {0, 1});
		sorted = sort->GetGlobalSinkState(context.client);
		auto local = sort->GetLocalSinkState(context);
		OperatorSinkInput input {*sorted, *local, interrupt};
		ColumnDataScanState scan;
		DataChunk chunk;
		sink.data.InitializeScan(scan);
		sink.data.InitializeScanChunk(chunk);
		SelectionVector selected(STANDARD_VECTOR_SIZE);
		while (sink.data.Scan(scan, chunk)) {
			context.client.InterruptCheck();
			idx_t count = 0;
			idx_t row = 0;
			for (auto value : chunk.data[sink.order.column].Values<int8_t>()) {
				const auto rank = sink.order.Rank(value);
				if (rank >= first && rank < last) {
					selected.set_index(count++, row);
				}
				row++;
			}
			if (count) {
				chunk.Slice(selected, count);
				sort->Sink(context, chunk, input);
			}
		}
		OperatorSinkCombineInput combine {*sorted, *local, interrupt};
		sort->Combine(context, combine);
		OperatorSinkFinalizeInput finalize {*sorted, interrupt};
		sort->Finalize(context.client, finalize);
		source = sort->GetGlobalSourceState(context.client, *sorted);
		reader = sort->GetLocalSourceState(context, *source);
	}

	idx_t first = 0;
	idx_t last = 0;
	idx_t skip;
	idx_t remaining;
	idx_t batch = 0;
	unique_ptr<Sort> sort;
	unique_ptr<GlobalSinkState> sorted;
	unique_ptr<GlobalSourceState> source;
	unique_ptr<LocalSourceState> reader;
};

class PhysicalBucketTopN final : public PhysicalTopN {
public:
	using PhysicalTopN::PhysicalTopN;

	bool ParallelSink() const override {
		return false;
	}
	bool ParallelSource() const override {
		return false;
	}
	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &context) const override {
		return make_uniq<BucketSink>(context, *this);
	}
	unique_ptr<LocalSinkState> GetLocalSinkState(ExecutionContext &) const override {
		return make_uniq<LocalSinkState>();
	}
	SinkResultType Sink(ExecutionContext &, DataChunk &chunk, OperatorSinkInput &input) const override {
		auto &sink = input.global_state.Cast<BucketSink>();
		for (auto value : chunk.data[sink.order.column].Values<int8_t>()) {
			sink.counts[sink.order.Rank(value)]++;
		}
		sink.data.Append(sink.append, chunk);
		return SinkResultType::NEED_MORE_INPUT;
	}
	SinkCombineResultType Combine(ExecutionContext &, OperatorSinkCombineInput &) const override {
		return SinkCombineResultType::FINISHED;
	}
	SinkFinalizeType Finalize(Pipeline &, Event &, ClientContext &, OperatorSinkFinalizeInput &) const override {
		return SinkFinalizeType::READY;
	}
	unique_ptr<GlobalSourceState> GetGlobalSourceState(ClientContext &) const override {
		return make_uniq<BucketSource>(*this, sink_state->Cast<BucketSink>());
	}
	unique_ptr<LocalSourceState> GetLocalSourceState(ExecutionContext &, GlobalSourceState &) const override {
		return make_uniq<LocalSourceState>();
	}
	ProgressData GetProgress(ClientContext &, GlobalSourceState &) const override {
		return {};
	}
	OperatorPartitionData GetPartitionData(ExecutionContext &, DataChunk &, GlobalSourceState &state,
	                                       LocalSourceState &, const OperatorPartitionInfo &) const override {
		return OperatorPartitionData(state.Cast<BucketSource>().batch);
	}
	SourceResultType GetDataInternal(ExecutionContext &context, DataChunk &chunk,
	                                 OperatorSourceInput &input) const override {
		auto &state = input.global_state.Cast<BucketSource>();
		if (!state.remaining) {
			return SourceResultType::FINISHED;
		}
		if (!state.sort) {
			state.Prepare(context, input.interrupt_state, *this, sink_state->Cast<BucketSink>());
		}
		OperatorSourceInput source {*state.source, *state.reader, input.interrupt_state};
		for (;;) {
			context.client.InterruptCheck();
			const auto result = state.sort->GetData(context, chunk, source);
			if (result != SourceResultType::HAVE_MORE_OUTPUT) {
				return result;
			}
			if (state.skip >= chunk.size()) {
				state.skip -= chunk.size();
				chunk.Reset();
				continue;
			}
			const auto count = MinValue(state.remaining, chunk.size() - state.skip);
			chunk.Slice(state.skip, count);
			state.skip = 0;
			state.remaining -= count;
			state.batch++;
			return SourceResultType::HAVE_MORE_OUTPUT;
		}
	}
	InsertionOrderPreservingMap<string> ParamsToString() const override {
		auto result = PhysicalTopN::ParamsToString();
		result["Strategy"] = "Bucket";
		return result;
	}
};
} // namespace

PhysicalOperator &BuildBucketTopN(ClientContext &context, PhysicalPlanGenerator &generator, LogicalTopN &logical,
                                  PhysicalOperator &child) {
	if (logical.orders.size() != 2 || child.types.size() != 2 || logical.dynamic_filter ||
	    logical.orders.front().expression->GetReturnType() != LogicalType::TINYINT ||
	    logical.orders.back().expression->GetReturnType() != LogicalType::INTEGER) {
		throw InternalException("Invalid bucket TopN input");
	}
	for (auto &key : logical.orders) {
		auto &ref = key.expression->Cast<BoundReferenceExpression>();
		if (ref.Index() >= child.types.size() || child.types[ref.Index()] != ref.GetReturnType()) {
			throw InternalException("Bucket TopN requires two input columns");
		}
	}
	if (logical.warn_unordered_offset) {
		LogicalLimit::WarnUnorderedOffset(context);
	}
	auto &op = generator.Make<PhysicalBucketTopN>(context, logical.types, std::move(logical.orders), logical.limit,
	                                              logical.offset, nullptr, logical.estimated_cardinality);
	op.children.push_back(child);
	return op;
}
} // namespace duckdb
