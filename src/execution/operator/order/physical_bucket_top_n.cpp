#include "duckdb/execution/operator/order/physical_top_n.hpp"
#include "duckdb/execution/top_n_bucket.hpp"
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

struct BucketOrder {
	explicit BucketOrder(const BoundOrderByNode &key)
	    : column(key.expression->Cast<BoundReferenceExpression>().Index()),
	      bucket_count(key.expression->GetReturnType() == LogicalType::TINYINT ? TopNBucket::TINY_COUNT
	                                                                           : TopNBucket::INTEGER_COUNT),
	      descending(key.type == OrderType::DESCENDING), nulls_first(key.null_order == OrderByNullType::NULLS_FIRST) {
	}

	template <class FUNC>
	void Visit(const DataChunk &chunk, FUNC callback) const {
		auto visit = [&](auto &&values) {
			for (auto value : values) {
				if (!value.IsValid()) {
					callback(nulls_first ? idx_t(0) : bucket_count);
					continue;
				}
				const auto rank = TopNBucket::Rank(value.GetValue());
				callback((descending ? bucket_count - 1 - rank : rank) + idx_t(nulls_first));
			}
		};
		if (bucket_count == TopNBucket::TINY_COUNT) {
			visit(chunk.data[column].Values<int8_t>());
		} else {
			visit(chunk.data[column].Values<int32_t>());
		}
	}

	const idx_t column;
	const idx_t bucket_count;
	const bool descending;
	const bool nulls_first;
};

struct BucketSink final : GlobalSinkState {
	BucketSink(ClientContext &context, const PhysicalTopN &op)
	    : order(op.orders.front()), counts(order.bucket_count + 1, 0), data(context, op.types) {
		data.InitializeAppend(append);
	}

	BucketOrder order;
	vector<idx_t> counts;
	ColumnDataCollection data;
	ColumnDataAppendState append;
};

struct BucketSource final : GlobalSourceState {
	BucketSource(const PhysicalTopN &op, const BucketSink &sink) : skip(op.offset), remaining(op.limit) {
		// Subtract only whole groups. A page crossing a boundary must sort both endpoints.
		while (first < sink.counts.size() && skip >= sink.counts[first]) {
			skip -= sink.counts[first++];
		}
		last = first;
		idx_t covered = 0;
		while (last < sink.counts.size() && covered < skip + remaining) {
			covered += sink.counts[last++];
		}
		if (!covered) {
			remaining = 0;
		}
	}

	void Prepare(ExecutionContext &context, InterruptState &interrupt, const PhysicalTopN &op, const BucketSink &sink) {
		vector<idx_t> projection;
		for (idx_t i = 0; i < op.types.size(); i++) {
			projection.push_back(i);
		}
		sort = make_uniq<Sort>(context.client, op.orders, op.types, std::move(projection));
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
			sink.order.Visit(chunk, [&](idx_t rank) {
				if (rank >= first && rank < last) {
					selected.set_index(count++, row);
				}
				row++;
			});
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
		sink.order.Visit(chunk, [&](idx_t rank) { sink.counts[rank]++; });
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
	const auto count = logical.orders.size();
	if (count < 2 || count > 3 || child.types.size() != count || logical.dynamic_filter) {
		throw InternalException("Invalid bucket TopN input");
	}
	idx_t seen = 0;
	for (auto &key : logical.orders) {
		auto &ref = key.expression->Cast<BoundReferenceExpression>();
		if (ref.Index() >= count || !TopNBucket::Supports(ref.GetReturnType()) ||
		    child.types[ref.Index()] != ref.GetReturnType() || (seen & (idx_t(1) << ref.Index()))) {
			throw InternalException("Bucket TopN requires a permutation of compact input columns");
		}
		seen |= idx_t(1) << ref.Index();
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
