#include "duckdb/optimizer/cbo/operators/physical_scope.hpp"
#include "duckdb/optimizer/cbo/operators/physical_multi.hpp"
#include "duckdb/optimizer/cbo/operators/physical_pipeline.hpp"
#include "duckdb/optimizer/cbo/cost/cost_model.hpp"
#include "duckdb/common/sorting/topn_heap.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/optimizer/relation_statistics/recursive_cte_estimate.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/execution/operator/set/physical_recursive_cte_state.hpp"

#include <algorithm>
#include <cmath>

namespace duckdb {
namespace {
void ValidateCostNumber(double value) {
	if (!std::isfinite(value) || value < 0) {
		throw InvalidInputException("CBO cost values must be non-negative finite numbers");
	}
}

double AddCost(double left, double right) {
	return MinValue(std::numeric_limits<double>::max(), left + right);
}

double MultiplyCost(double left, double right) {
	return MinValue(std::numeric_limits<double>::max(), left * right);
}

struct CostPoll {
	const std::function<void()> &check;
	idx_t visits = 0;

	void Step() {
		if (++visits % 64 == 0 && check) {
			check();
		}
	}
};

double ColumnDataFlatBlocks(double rows, const CostColumnDataBlock &block, CostPoll &poll) {
	const auto &sizes = block.vector_bytes;
	const auto chunks = std::ceil(rows / double(STANDARD_VECTOR_SIZE));
	if (std::all_of(sizes.begin(), sizes.end(), [&](idx_t size) {
		    poll.Step();
		    return size == sizes.front();
	    })) {
		return std::ceil(MultiplyCost(chunks, double(sizes.size())) / double(block.payload_bytes / sizes.front()));
	}

	// ColumnDataAllocator appends whole vectors and only uses the last block's remaining capacity.
	// A repeated first column starts the same sequence of blocks, regardless of the producer row count.
	idx_t chunks_per_block = 0;
	idx_t chunk_bytes = 0;
	for (auto bytes : sizes) {
		poll.Step();
		if (bytes > block.payload_bytes - chunk_bytes) {
			chunk_bytes = 0;
			break;
		}
		chunk_bytes += bytes;
	}
	if (chunk_bytes) {
		chunks_per_block = block.payload_bytes / chunk_bytes;
	}
	vector<idx_t> first_block(sizes.size(), DConstants::INVALID_INDEX);
	vector<idx_t> completed {0};
	idx_t column = 0;
	while (double(completed.back()) < chunks) {
		poll.Step();
		auto &start = first_block[column];
		if (start != DConstants::INVALID_INDEX) {
			const auto period = completed.back() - completed[start];
			const auto blocks = completed.size() - 1 - start;
			const auto remaining = chunks - double(completed[start]);
			const auto cycles = std::ceil(remaining / double(period)) - 1;
			const auto tail = std::fmod(remaining, double(period));
			const auto target = completed[start] + (tail == 0 ? period : idx_t(tail));
			const auto last = std::lower_bound(completed.begin() + start, completed.end(), target);
			return AddCost(MultiplyCost(cycles, double(blocks)), double(last - completed.begin()));
		}
		start = completed.size() - 1;
		auto available = block.payload_bytes - chunks_per_block * chunk_bytes;
		auto count = completed.back() + chunks_per_block;
		while (available >= sizes[column]) {
			poll.Step();
			available -= sizes[column];
			if (++column == sizes.size()) {
				column = 0;
				count++;
			}
		}
		completed.push_back(count);
	}
	return double(completed.size() - 1);
}

double ColumnDataDedicatedHeapBytes(double rows, const CostColumnDataBlock &block, CostPoll &poll) {
	// Each dedicated heap closes the current block. Only the suffix and next prefix can share space.
	idx_t available = 0;
	auto append = [&](idx_t begin, idx_t end) {
		idx_t blocks = 0;
		for (idx_t i = begin; i < end; i++) {
			poll.Step();
			const auto bytes = block.vector_bytes[i];
			if (available < bytes) {
				blocks++;
				available = block.payload_bytes;
			}
			available -= bytes;
		}
		return blocks;
	};
	const auto prefix = block.dedicated_heaps.front().descriptor_index + 1;
	idx_t begin = 0;
	idx_t blocks = 0;
	double heap_bytes = 0;
	for (auto &heap : block.dedicated_heaps) {
		poll.Step();
		blocks += append(begin, heap.descriptor_index + 1);
		available = 0;
		begin = heap.descriptor_index + 1;
		const auto oversized = MaxValue(1.0, std::round(std::ceil(rows) * heap.oversized_fraction));
		heap_bytes = AddCost(heap_bytes, MultiplyCost(oversized, double(heap.allocation_bytes)));
		if (heap.ordinary_length) {
			// Approximate evenly spaced oversized values. Each breaks the run of ordinary heap allocations.
			const auto ordinary = std::ceil(rows) - oversized;
			const auto runs = MinValue(ordinary, oversized);
			const auto packed = std::ceil(ordinary / double(block.payload_bytes / heap.ordinary_length));
			heap_bytes = AddCost(heap_bytes, MultiplyCost(MaxValue(runs, packed), double(block.allocation_bytes)));
		}
	}
	blocks += append(begin, block.vector_bytes.size());
	const auto shared_prefix = append(0, prefix);
	available = 0;
	const auto repeat = blocks - append(0, prefix) + shared_prefix;
	const auto chunks = std::ceil(rows / double(STANDARD_VECTOR_SIZE));
	const auto total_blocks = AddCost(double(blocks), MultiplyCost(chunks - 1, double(repeat)));
	return AddCost(MultiplyCost(total_blocks, double(block.allocation_bytes)), heap_bytes);
}

double ColumnDataBytes(double rows, double width, const optional<CostColumnDataBlock> &block, CostPoll &poll) {
	const auto bytes = MultiplyCost(rows, width);
	if (!block || !rows) {
		return bytes;
	}
	if (!block->dedicated_heaps.empty()) {
		return ColumnDataDedicatedHeapBytes(rows, *block, poll);
	}
	if (!block->vector_bytes.empty()) {
		return MultiplyCost(ColumnDataFlatBlocks(rows, *block, poll), double(block->allocation_bytes));
	}
	const auto blocks = MaxValue(1.0, std::ceil(bytes / double(block->payload_bytes)));
	return MultiplyCost(blocks, double(block->allocation_bytes));
}

double AggregateMergeWork(const CostAggregateStateWork &work) {
	return AddCost(AddCost(work.merge_key_work, work.combine_states), work.import_states);
}

void ValidateRelation(const CostRelation &relation, const LocalTopology &topology) {
	ValidateCostNumber(relation.global_rows);
	ValidateCostNumber(relation.local_rows);
	ValidateCostNumber(relation.width_bytes);
	if ((relation.pipelines && relation.pipelines->Rows() != relation.local_rows) ||
	    (relation.uncached_pipelines && relation.uncached_pipelines->Rows() != relation.local_rows)) {
		throw InvalidInputException("Invalid CBO pipeline row count");
	}
	if (!relation.batch_rows || relation.batch_rows > STANDARD_VECTOR_SIZE) {
		throw InvalidInputException("Invalid CBO relation batch size");
	}
	if (relation.local_rows > relation.global_rows ||
	    (topology.hosts == 1 && relation.local_rows != relation.global_rows)) {
		throw InvalidInputException("CBO cost local rows must describe the explicit host scope");
	}
}

idx_t CostArity(CostOperation operation, idx_t input_count) {
	switch (operation) {
	case CostOperation::PROVIDER:
		return input_count;
	case CostOperation::UNION_ALL:
	case CostOperation::UNION_DISTINCT:
		return input_count >= 2 ? input_count : 2;
	case CostOperation::EXCEPT_ALL:
	case CostOperation::EXCEPT_DISTINCT:
	case CostOperation::INTERSECT_ALL:
	case CostOperation::INTERSECT_DISTINCT:
		return 2;
	case CostOperation::SCAN:
		return 0;
	case CostOperation::RECURSIVE_UNION:
	case CostOperation::RECURSIVE_UNION_ALL:
	case CostOperation::CTE:
	case CostOperation::RECURSIVE_KEY_JOIN:
	case CostOperation::HASH_JOIN:
	case CostOperation::POSITIONAL_SCAN:
	case CostOperation::POSITIONAL_JOIN:
	case CostOperation::NESTED_LOOP_JOIN:
	case CostOperation::ASOF_LOOP_JOIN:
	case CostOperation::ASOF_JOIN:
	case CostOperation::IE_JOIN:
	case CostOperation::PIECEWISE_MERGE_JOIN:
		return 2;
	case CostOperation::SAMPLE_SCAN:
	case CostOperation::SAMPLE:
	case CostOperation::WINDOW:
	case CostOperation::FILTER_SCAN:
	case CostOperation::FILTER:
	case CostOperation::PROJECTION:
	case CostOperation::VECTOR_PROJECTION:
	case CostOperation::UNGROUPED_AGGREGATE:
	case CostOperation::HASH_AGGREGATE:
	case CostOperation::LIMITED_DISTINCT:
	case CostOperation::PARTITIONED_AGGREGATE:
	case CostOperation::PERFECT_HASH_AGGREGATE:
	case CostOperation::SORT:
	case CostOperation::TOP_N:
	case CostOperation::TOP_KEY_FILTER:
	case CostOperation::TABLE_IN_OUT:
	case CostOperation::PIVOT:
	case CostOperation::UNNEST:
	case CostOperation::FOLDED_VALUES:
	case CostOperation::RUNTIME_VALUES:
	case CostOperation::LIMIT:
	case CostOperation::MATERIALIZE:
	case CostOperation::PASS_THROUGH:
		return 1;
	default:
		throw InternalException("Unknown CBO cost operation");
	}
}

void RejectCost(CostEstimate &result, CostRejection reason) {
	result.feasible = false;
	result.rejection = reason;
}
} // namespace

namespace {
double ScanChunks(const CostPipelineLayout::BatchRun &run) {
	return run.cycle.full_rows / STANDARD_VECTOR_SIZE + std::ceil(run.cycle.tail_rows / run.batch_rows);
}

// Count a partial chunk when reading a prefix, but only skip completely consumed chunks for OFFSET.
double CycleChunks(const CostPipelineLayout::BatchRun &run, double rows, bool round_up) {
	const auto &cycle = run.cycle;
	const auto prefix = MinValue(rows, cycle.prefix_rows);
	const auto scans = std::floor((rows - prefix) / cycle.ScanRows());
	const auto remaining = std::fmod(rows - prefix, cycle.ScanRows());
	const auto full = MinValue(remaining, cycle.full_rows);
	const auto vectors = (prefix + full) / STANDARD_VECTOR_SIZE;
	const auto tail = (remaining - full) / run.batch_rows;
	const auto partial = round_up ? std::ceil(vectors) + std::ceil(tail) : std::floor(vectors) + std::floor(tail);
	return AddCost(MultiplyCost(scans, ScanChunks(run)), partial);
}
} // namespace

double CostPipelineLayout::BatchRun::ChunksThrough(double rows) const {
	const auto end = AddCost(first_offset, rows);
	if (!cycle.full_rows) {
		return std::ceil(end / batch_rows);
	}
	const auto per_cycle = cycle.prefix_rows / STANDARD_VECTOR_SIZE + cycle.repetitions * ScanChunks(*this);
	const auto complete = std::floor(end / cycle.Rows());
	const auto partial = CycleChunks(*this, std::fmod(end, cycle.Rows()), true);
	return AddCost(MultiplyCost(complete, per_cycle), partial) - CycleChunks(*this, first_offset, false);
}

double CostPipelineLayout::BatchRun::RowsThrough(double chunks) const {
	if (!cycle.full_rows) {
		return MultiplyCost(chunks, double(batch_rows)) - first_offset;
	}
	const auto per_scan = ScanChunks(*this);
	const auto prefix_chunks = cycle.prefix_rows / STANDARD_VECTOR_SIZE;
	const auto per_cycle = prefix_chunks + cycle.repetitions * per_scan;
	const auto end = AddCost(CycleChunks(*this, first_offset, false), chunks);
	const auto complete = std::floor(end / per_cycle);
	const auto remaining = std::fmod(end, per_cycle);
	const auto prefix = MinValue(remaining, prefix_chunks);
	const auto scans = std::floor((remaining - prefix) / per_scan);
	const auto in_scan = std::fmod(remaining - prefix, per_scan);
	const auto full = MinValue(in_scan, cycle.full_rows / STANDARD_VECTOR_SIZE);
	const auto partial = (prefix + full) * STANDARD_VECTOR_SIZE + (in_scan - full) * batch_rows;
	return AddCost(MultiplyCost(complete, cycle.Rows()), AddCost(MultiplyCost(scans, cycle.ScanRows()), partial)) -
	       first_offset;
}

void CostPipelineLayout::Append(double rows, idx_t batch_rows, double first_offset, bool continues_pipeline,
                                bool may_stop_early, Cycle cycle) {
	ValidateCostNumber(rows);
	ValidateCostNumber(first_offset);
	ValidateCostNumber(cycle.full_rows);
	ValidateCostNumber(cycle.tail_rows);
	ValidateCostNumber(cycle.prefix_rows);
	ValidateCostNumber(cycle.repetitions);
	ValidateCostNumber(cycle.Rows());
	if (std::fmod(cycle.prefix_rows, STANDARD_VECTOR_SIZE) != 0 || cycle.repetitions < 1 ||
	    std::floor(cycle.repetitions) != cycle.repetitions ||
	    (!cycle.full_rows && (cycle.prefix_rows || cycle.repetitions != 1)) ||
	    (cycle.full_rows == 0) != (cycle.tail_rows == 0) || std::fmod(cycle.full_rows, STANDARD_VECTOR_SIZE) != 0) {
		throw InvalidInputException("Invalid CBO pipeline batch cycle");
	}
	if (!batch_rows || batch_rows > STANDARD_VECTOR_SIZE ||
	    first_offset >= (cycle.full_rows ? cycle.Rows() : double(batch_rows))) {
		throw InvalidInputException("Invalid CBO pipeline batch size or offset");
	}
	if (rows > 0) {
		const auto first_run = continues_pipeline && !runs.empty() ? runs.back().first_run : runs.size();
		BatchRun run {first_run,  AddCost(Rows(), rows),
		              batch_rows, first_offset,
		              0,          first_run == runs.size() ? may_stop_early : runs[first_run].may_stop_early,
		              cycle};
		run.end_chunks = AddCost(Chunks(), run.ChunksThrough(rows));
		runs.push_back(run);
	}
}

CostBatchWork CostPipelineLayout::Prefix(double prefix, idx_t chunks_per_fill) const {
	D_ASSERT(chunks_per_fill);
	if (prefix <= 0) {
		return {0, 0};
	}
	const auto entry = std::lower_bound(runs.begin(), runs.end(), prefix,
	                                    [](const BatchRun &run, double rows) { return run.end_rows < rows; });
	if (entry == runs.end()) {
		return {Rows(), Chunks()};
	}
	const auto start = entry == runs.begin() ? 0 : (entry - 1)->end_rows;
	const auto previous = entry == runs.begin() ? 0 : (entry - 1)->end_chunks;
	const auto base = entry->first_run ? runs[entry->first_run - 1].end_chunks : 0;
	// Round to a full window relative to this pipeline, even if it crosses a change in chunk width.
	const auto needed = entry->ChunksThrough(prefix - start);
	const auto fills = std::ceil(AddCost(previous - base, needed) / double(chunks_per_fill));
	const auto chunks = AddCost(base, MultiplyCost(fills, double(chunks_per_fill)));
	const auto last = std::lower_bound(entry, runs.end(), chunks, [&](const BatchRun &run, double end) {
		return run.first_run == entry->first_run && run.end_chunks < end;
	});
	if (last == runs.end() || last->first_run != entry->first_run) {
		return {(last - 1)->end_rows, (last - 1)->end_chunks};
	}
	const auto prior_rows = last == runs.begin() ? 0 : (last - 1)->end_rows;
	const auto prior_chunks = last == runs.begin() ? 0 : (last - 1)->end_chunks;
	const auto rows = last->RowsThrough(chunks - prior_chunks);
	return {MinValue(last->end_rows, AddCost(prior_rows, rows)), chunks};
}

CostBatchWork CostRelation::Batches() const {
	return {local_rows, pipelines ? pipelines->Chunks() : std::ceil(local_rows / double(batch_rows))};
}

bool CostRelation::SameBatching(const CostRelation &other) const {
	auto same = [](const shared_ptr<const CostPipelineLayout> &a, const shared_ptr<const CostPipelineLayout> &b) {
		return a == b || (a && b && a->Runs() == b->Runs());
	};
	return batch_rows == other.batch_rows && same(pipelines, other.pipelines) &&
	       same(uncached_pipelines, other.uncached_pipelines);
}

CostRelation CostRelation::FromStatistics(const NativeStatisticsView &statistics, double local_rows_p) {
	CostRelation result;
	result.global_rows = double(statistics.GetEstimatedRows());
	result.local_rows = local_rows_p;
	result.width_bytes = statistics.width_bytes;
	result.has_unknown_rows = !statistics.rows.IsValid();
	result.has_variable_width = statistics.has_variable_width;
	return result;
}

CostRelation CostRelation::FromStatistics(const NativeStatisticsSnapshot &statistics, double local_rows_p) {
	CostRelation result;
	result.global_rows = MinValue(std::numeric_limits<double>::max(), statistics.GetCardinalityForCost().GetDouble());
	result.local_rows = local_rows_p;
	result.width_bytes = statistics.width_bytes;
	result.has_unknown_rows = !statistics.rows.IsValid();
	result.has_variable_width = statistics.has_variable_width;
	return result;
}

CostRelation CostRelation::FromSingleHostStatistics(const NativeStatisticsSnapshot &statistics) {
	auto result = FromStatistics(statistics, 0);
	result.local_rows = result.global_rows;
	return result;
}

bool CostResources::operator==(const CostResources &other) const {
	return memory_limit_bytes == other.memory_limit_bytes && max_threads == other.max_threads &&
	       require_known_memory == other.require_known_memory;
}

cbo::LocalCost cbo::ScopeCostModel::Estimate(const LocalCostInput &input) const {
	if (!input.scope || input.operation != operation || input.inputs.size() != 2) {
		throw InvalidInputException("Invalid scoped cost request");
	}
	LocalCost result;
	const auto &seed = input.inputs[0];
	result.cpu_work = input.expression_work;
	if (operation == CostOperation::CTE) {
		const auto &work = *input.scope;
		result.cpu_work = AddCost(result.cpu_work, MultiplyCost(seed.Batches().chunks, work.direct));
		result.cpu_work = AddCost(result.cpu_work, work.copied);
		if (work.collections) {
			result.cpu_work = AddCost(result.cpu_work, MultiplyCost(work.collections, work.vector_work));
			result.cpu_work = AddCost(result.cpu_work, MultiplyCost(work.collections, work.values));
		}
		if (!work.lower_bound) {
			result.cpu_work = MaxValue(1.0, result.cpu_work);
		}
		result.read_bytes = result.write_bytes =
		    AddCost(MultiplyCost(work.copied, seed.width_bytes),
		            MultiplyCost(work.collections, MultiplyCost(seed.local_rows, seed.width_bytes)));
		result.startup_cpu = result.cpu_work;
		result.startup_bytes = AddCost(result.read_bytes, result.write_bytes);
		return result;
	}
	const bool distinct = operation == CostOperation::RECURSIVE_UNION;
	const auto rows = input.processed_rows;
	const auto width = input.output.width_bytes;
	if (input.scope->using_key) {
		result.cpu_work = AddCost(result.cpu_work, MultiplyCost(rows, distinct ? 3.0 : 2.0));
		result.read_bytes = MultiplyCost(rows, seed.width_bytes);
		result.write_bytes = MultiplyCost(rows, distinct ? width : seed.width_bytes);
	} else {
		const auto copies = input.scope->recurring ? 2.0 : 1.0;
		const auto work = distinct ? 2.0 : 1.0;
		result.cpu_work = AddCost(result.cpu_work, MultiplyCost(rows, work + copies - 1));
		result.read_bytes = result.write_bytes = MultiplyCost(MultiplyCost(rows, width), copies);
		result.startup_cpu = MultiplyCost(seed.local_rows, work);
		result.startup_bytes = MultiplyCost(seed.local_rows, width);
	}
	return result;
}

cbo::LocalCost cbo::MultiInputCostModel::Estimate(const LocalCostInput &input) const {
	if (input.operation != operation || input.inputs.size() < 2) {
		throw InvalidInputException("Invalid multi-input physical cost request");
	}
	LocalCost quote;
	auto &cpu = quote.cpu_work;
	auto &read_bytes = quote.read_bytes;
	auto &write_bytes = quote.write_bytes;
	auto &startup_cpu = quote.startup_cpu;
	auto &startup_bytes = quote.startup_bytes;
	auto &memory = quote.state_bytes;
	cpu = input.expression_work;
	read_bytes = input.input_bytes;
	write_bytes = input.materialized_bytes;
	switch (operation) {
	case CostOperation::UNION_ALL:
		read_bytes = 0;
		cpu = AddCost(cpu, double(input.inputs.size()));
		break;
	case CostOperation::UNION_DISTINCT:
	case CostOperation::EXCEPT_ALL:
	case CostOperation::EXCEPT_DISTINCT:
	case CostOperation::INTERSECT_ALL:
	case CostOperation::INTERSECT_DISTINCT:
		cpu = AddCost(cpu, AddCost(input.processed_rows, input.output.local_rows));
		if (operation != CostOperation::EXCEPT_ALL && operation != CostOperation::INTERSECT_ALL) {
			cpu = AddCost(cpu, input.processed_rows);
		}
		startup_cpu = cpu;
		startup_bytes = AddCost(read_bytes, write_bytes);
		break;
	case CostOperation::ASOF_LOOP_JOIN: {
		const auto &build = input.inputs[0];
		const auto &probe = input.inputs[1];
		const auto pairs = MultiplyCost(build.local_rows, probe.local_rows);
		const auto matches = MaxValue(input.output.local_rows, MultiplyCost(0.5, pairs));
		const auto numbered = AddCost(build.width_bytes, sizeof(int64_t));
		const auto payload = MultiplyCost(build.local_rows, numbered);
		const auto states =
		    MultiplyCost(input.output.local_rows, AddCost(input.group_state_bytes, 2 * sizeof(int64_t)));
		// The inverse loop streams matches into a blocking hash aggregate.
		startup_cpu = AddCost(cpu, AddCost(build.local_rows, MultiplyCost(2, matches)));
		cpu = AddCost(startup_cpu, input.output.local_rows);
		write_bytes = AddCost(payload, states);
		read_bytes = AddCost(read_bytes, MultiplyCost(payload, probe.local_rows));
		startup_bytes = AddCost(read_bytes, write_bytes);
		break;
	}
	case CostOperation::ASOF_JOIN:
	case CostOperation::IE_JOIN: {
		const auto &right = input.inputs[1];
		const auto &left = input.inputs[0];
		const auto rows = AddCost(left.local_rows, right.local_rows);
		const auto sort_work = [](double n) {
			return MultiplyCost(n, std::log2(MaxValue(2.0, n)));
		};
		// Only IEJoin sorts two additional union orders.
		auto sorts = AddCost(sort_work(left.local_rows), sort_work(right.local_rows));
		const bool ie = input.operation == CostOperation::IE_JOIN;
		if (ie) {
			sorts = AddCost(sorts, MultiplyCost(2, sort_work(rows)));
		}
		startup_cpu = AddCost(cpu, AddCost(sorts, MultiplyCost(2, rows)));
		cpu = AddCost(startup_cpu, AddCost(rows, input.output.local_rows));
		auto inputs =
		    AddCost(MultiplyCost(left.local_rows, left.width_bytes), MultiplyCost(right.local_rows, right.width_bytes));
		// Estimate one row id per ASOF input row or four index entries for IEJoin.
		auto indices = MultiplyCost(rows, (ie ? 4 : 1) * double(sizeof(int64_t)));
		write_bytes = AddCost(inputs, indices);
		read_bytes = AddCost(read_bytes, write_bytes);
		startup_bytes = AddCost(read_bytes, write_bytes);
		memory = AddCost(memory, AddCost(write_bytes, ie ? std::ceil(rows / 8) : 0));
		break;
	}
	case CostOperation::PIECEWISE_MERGE_JOIN: {
		const auto &build = input.inputs[1];
		const auto &probe = input.inputs[0];
		// The right sort is global. Each worker sorts one left chunk before walking the right runs.
		const auto batch = MinValue(double(STANDARD_VECTOR_SIZE), probe.local_rows);
		const auto chunks = std::ceil(probe.local_rows / double(STANDARD_VECTOR_SIZE));
		const auto build_bytes = MultiplyCost(build.local_rows, build.width_bytes);
		const auto probe_bytes = MultiplyCost(probe.local_rows, probe.width_bytes);
		const auto build_sort = MultiplyCost(build.local_rows, std::log2(MaxValue(2.0, build.local_rows)));
		const auto probe_sort = MultiplyCost(probe.local_rows, std::log2(MaxValue(2.0, batch)));
		const auto merge = AddCost(MultiplyCost(chunks, build.local_rows), probe.local_rows);
		cpu = AddCost(cpu, AddCost(AddCost(build_sort, probe_sort), AddCost(merge, input.output.local_rows)));
		write_bytes = AddCost(build_bytes, probe_bytes);
		read_bytes = AddCost(read_bytes, AddCost(MultiplyCost(chunks, build_bytes), probe_bytes));
		startup_cpu = AddCost(build_sort, MultiplyCost(batch, std::log2(MaxValue(2.0, batch))));
		startup_bytes = AddCost(build_bytes, MultiplyCost(batch, probe.width_bytes));
		const auto active = MinValue(probe.local_rows, MultiplyCost(batch, double(input.threads)));
		memory = AddCost(memory, AddCost(build_bytes, MultiplyCost(active, probe.width_bytes)));
		break;
	}
	case CostOperation::POSITIONAL_SCAN:
	case CostOperation::POSITIONAL_JOIN: {
		const auto &left = input.inputs[0];
		const auto &right = input.inputs[1];
		cpu = AddCost(cpu, input.output.local_rows);
		if (input.operation == CostOperation::POSITIONAL_SCAN) {
			// One active chunk per input. Child scan work is already priced.
			memory = AddCost(memory, MultiplyCost(STANDARD_VECTOR_SIZE, AddCost(left.width_bytes, right.width_bytes)));
			break;
		}
		startup_cpu = right.local_rows;
		startup_bytes = MultiplyCost(right.local_rows, right.width_bytes);
		cpu = AddCost(cpu, startup_cpu);
		write_bytes = AddCost(write_bytes, startup_bytes);
		break;
	}
	case CostOperation::RECURSIVE_KEY_JOIN:
		cpu = AddCost(cpu, AddCost(input.inputs[0].local_rows, input.output.local_rows));
		read_bytes =
		    MultiplyCost(input.inputs[0].local_rows, AddCost(input.inputs[0].width_bytes, input.inputs[1].width_bytes));
		break;
	default:
		throw InternalException("Invalid physical multi-input algorithm");
	}
	return quote;
}

cbo::LocalCost cbo::PipelineCostModel::Estimate(const LocalCostInput &input) const {
	if (input.inputs.size() != 1 || (operation != CostOperation::WINDOW && input.operation != operation)) {
		throw InvalidInputException("Invalid CBO pipeline cost request");
	}
	LocalCost quote;
	const auto &source = input.inputs[0];
	const auto rows = input.output.local_rows;
	const auto bytes = MultiplyCost(rows, input.output.width_bytes);
	quote.cpu_work = input.expression_work;
	quote.read_bytes = input.input_bytes;
	switch (input.operation) {
	case CostOperation::SORT:
	case CostOperation::TOP_N:
		return OrderingCostModel(input.operation).Estimate(input);
	case CostOperation::PROJECTION:
	case CostOperation::VECTOR_PROJECTION:
	case CostOperation::PASS_THROUGH:
		return RelationalCostModel().Estimate(input);
	case CostOperation::TABLE_IN_OUT:
	case CostOperation::PIVOT:
		quote.cpu_work = AddCost(quote.cpu_work, MultiplyCost(source.local_rows, 1 + double(input.pivot_columns)));
		quote.write_bytes = bytes;
		break;
	case CostOperation::UNNEST:
		quote.cpu_work = AddCost(quote.cpu_work, AddCost(source.local_rows, rows));
		break;
	case CostOperation::FOLDED_VALUES:
		quote.cpu_work = AddCost(quote.cpu_work, rows);
		quote.read_bytes = quote.write_bytes = quote.startup_bytes = bytes;
		quote.startup_cpu = quote.cpu_work;
		break;
	case CostOperation::RUNTIME_VALUES:
		quote.cpu_work = AddCost(quote.cpu_work, rows);
		if (rows > 0) {
			quote.startup_cpu = MultiplyCost(quote.cpu_work, MinValue(rows, double(STANDARD_VECTOR_SIZE)) / rows);
		}
		break;
	case CostOperation::MATERIALIZE:
		quote.cpu_work = AddCost(quote.cpu_work, source.local_rows);
		quote.startup_cpu = quote.cpu_work;
		quote.state_bytes = quote.write_bytes = MultiplyCost(source.local_rows, input.output.width_bytes);
		break;
	case CostOperation::SAMPLE:
	case CostOperation::SAMPLE_SCAN:
		if (operation == CostOperation::SAMPLE_SCAN) {
			quote.read_bytes = 0;
		}
		if (input.sample_blocking) {
			quote.startup_cpu = quote.cpu_work;
			quote.write_bytes = bytes;
		}
		break;
	default:
		throw InvalidInputException("Unsupported physical pipeline operation");
	}
	return quote;
}

cbo::LocalCost cbo::OrderingCostModel::Estimate(const LocalCostInput &input) const {
	if (input.operation != operation || input.inputs.size() != 1) {
		throw InvalidInputException("Invalid CBO ordering operator cost input");
	}
	LocalCost quote;
	auto &cpu = quote.cpu_work;
	auto &read_bytes = quote.read_bytes;
	auto &write_bytes = quote.write_bytes;
	cpu = input.expression_work;
	read_bytes = input.input_bytes;
	if (operation == CostOperation::SORT) {
		auto rows = input.inputs[0].local_rows;
		auto row_width = input.sort_key_bytes ? AddCost(input.sort_key_bytes, input.sort_payload_bytes)
		                                      : input.inputs[0].width_bytes;
		auto key_words = MaxValue(1.0, std::ceil(input.sort_key_bytes / double(sizeof(uint64_t))));
		cpu = AddCost(cpu, MultiplyCost(MultiplyCost(rows, std::log2(MaxValue(2.0, rows))), key_words));
		if (input.sort_key_bytes) {
			// Sink materialization and output gathering touch the packed row once each.
			cpu = AddCost(cpu, MultiplyCost(MultiplyCost(2, rows), std::ceil(row_width / double(sizeof(uint64_t)))));
			write_bytes = MultiplyCost(rows, row_width);
			read_bytes = AddCost(read_bytes, write_bytes);
		}
		quote.startup_cpu = cpu;
		quote.state_bytes = MultiplyCost(rows, row_width);
	} else if (operation == CostOperation::TOP_N) {
		const auto retained = MinValue(input.inputs[0].local_rows, input.retained_rows);
		// TopNEntry compares the string_t prefix first, then the inline suffix or remaining external bytes.
		const auto suffix = MaxValue(0.0, input.sort_key_bytes - string_t::PREFIX_LENGTH);
		const auto words = MaxValue(1.0, (string_t::PREFIX_LENGTH ? 1.0 : 0.0) + std::ceil(suffix / sizeof(uint64_t)));
		const auto comparisons = MultiplyCost(words, std::log2(MaxValue(2.0, retained)));
		// Sink checks the boundary before encoding keys. Under random arrival row i enters with probability K/i.
		const auto rows = input.inputs[0].local_rows;
		const auto initial = MinValue(rows, MaxValue(retained, double(STANDARD_VECTOR_SIZE)));
		const auto tail = rows - initial;
		const auto updates = tail > 0 ? MinValue(tail, MultiplyCost(retained, std::log(rows / initial))) : 0;
		cpu = AddCost(cpu, AddCost(tail, MultiplyCost(AddCost(initial, updates), comparisons)));
		// Before each replacement pop_heap compares children and moves the larger entry up each level.
		const auto levels = std::floor(std::log2(MaxValue(1.0, retained)));
		const auto move_words = std::ceil(double(sizeof(TopNEntry)) / sizeof(uint64_t));
		cpu = AddCost(cpu, MultiplyCost(updates, levels * (words + move_words)));
		// Local Finalize sorts the survivors. Combine pushes them into a second heap before global Finalize.
		const auto finalize = MultiplyCost(retained, comparisons);
		const auto combine = MultiplyCost(retained, comparisons);
		cpu = AddCost(cpu, AddCost(combine, MultiplyCost(2, finalize)));
		// Combine gathers the surviving payload and copies non-inline keys into the global heap.
		const auto external_key = input.sort_key_bytes > string_t::INLINE_LENGTH ? input.sort_key_bytes : 0;
		const auto copied_width = AddCost(input.inputs[0].width_bytes, external_key);
		write_bytes = MultiplyCost(retained, copied_width);
		read_bytes = AddCost(read_bytes, write_bytes);
		cpu = AddCost(cpu, MultiplyCost(retained, std::ceil(copied_width / sizeof(uint64_t))));
		quote.startup_cpu = cpu;
		// The local heap remains live while the global heap is built.
		const auto entry_bytes = AddCost(copied_width, sizeof(TopNEntry));
		quote.state_bytes = MultiplyCost(MultiplyCost(2, retained), entry_bytes);
	} else if (operation == CostOperation::TOP_KEY_FILTER) {
		const auto words = MaxValue(1.0, std::ceil(input.sort_key_bytes / double(sizeof(uint64_t))));
		const auto per_row = AddCost(words, std::log2(MaxValue(2.0, input.retained_rows)));
		cpu = AddCost(cpu, MultiplyCost(input.inputs[0].local_rows, per_row));
		quote.startup_cpu = MultiplyCost(MinValue(input.inputs[0].local_rows, double(STANDARD_VECTOR_SIZE)), per_row);
		read_bytes = 0;
	} else if (operation == CostOperation::LIMIT) {
		cpu = AddCost(cpu, MinValue(input.inputs[0].local_rows, input.output.local_rows));
	} else {
		throw InvalidInputException("Invalid physical ordering operation");
	}
	return quote;
}

cbo::LocalCost cbo::BlockingCostModel::Estimate(const LocalCostInput &input) const {
	if (input.operation != operation || input.inputs.size() != 1) {
		throw InvalidInputException("Invalid CBO blocking operator cost input");
	}
	LocalCost quote;
	auto &cpu = quote.cpu_work;
	auto &read_bytes = quote.read_bytes;
	cpu = input.expression_work;
	read_bytes = input.input_bytes;
	const auto rows = operation == CostOperation::LIMITED_DISTINCT ? input.processed_rows : input.inputs[0].local_rows;
	const auto slots = operation == CostOperation::PERFECT_HASH_AGGREGATE ? input.allocated_groups : 0;
	cpu = AddCost(AddCost(cpu, AddCost(rows, input.output.local_rows)), slots);
	quote.startup_cpu = AddCost(AddCost(rows, input.expression_work), slots);
	quote.startup_bytes = read_bytes;
	return quote;
}

cbo::LocalCost cbo::JoinCostModel::Estimate(const LocalCostInput &input) const {
	if (input.operation != operation || input.inputs.size() != 2 || input.build_child > 1 ||
	    (operation != CostOperation::HASH_JOIN && operation != CostOperation::NESTED_LOOP_JOIN)) {
		throw InvalidInputException("Invalid physical join cost request");
	}
	const auto &build = input.inputs[input.build_child];
	const auto &probe = input.inputs[1 - input.build_child];
	auto build_bytes = MultiplyCost(build.local_rows, build.width_bytes);
	auto bytes = AddCost(build_bytes, MultiplyCost(probe.local_rows, probe.width_bytes));
	// Both joins materialize the build input before probing, even when no probe rows arrive.
	auto startup = build.local_rows;
	double comparisons;
	if (operation == CostOperation::HASH_JOIN) {
		// Scattering the build payload writes one or more machine words per tuple.
		startup =
		    MultiplyCost(build.local_rows, MaxValue(1.0, std::ceil(build.width_bytes / double(sizeof(uint64_t)))));
		// Finalize visits the materialized tuples again to populate the hash index.
		startup = AddCost(startup, build.local_rows);
		comparisons = probe.local_rows;
	} else {
		comparisons = MultiplyCost(build.local_rows, probe.local_rows);
		bytes = AddCost(bytes, MultiplyCost(build_bytes, probe.local_rows));
	}
	const auto cpu = AddCost(input.expression_work, AddCost(comparisons, input.output.local_rows));
	return {AddCost(cpu, startup), bytes, build_bytes, startup, MultiplyCost(2, build_bytes)};
}

cbo::LocalCost cbo::RelationalCostModel::Estimate(const LocalCostInput &input) const {
	double cpu = input.expression_work;
	double read_bytes = 0;
	double startup_cpu = 0;
	switch (input.operation) {
	case CostOperation::PASS_THROUGH:
		break;
	case CostOperation::FILTER_SCAN:
	case CostOperation::SCAN:
		cpu = AddCost(cpu, input.operation == CostOperation::FILTER_SCAN ? input.inputs[0].local_rows
		                                                                 : input.output.local_rows);
		if (input.scan_work) {
			const auto &scan = *input.scan_work;
			read_bytes = AddCost(AddCost(scan.base_bytes, scan.delta_bytes), scan.index_bytes);
			for (auto work : {scan.base_gets, scan.delta_gets, scan.index_gets, scan.synopsis_gets,
			                  scan.storage_predicate_evaluations, scan.native_filter_rows, scan.candidate_batches,
			                  scan.selection_rows}) {
				cpu = AddCost(cpu, work);
			}
		} else {
			read_bytes = MultiplyCost(input.output.local_rows, input.output.width_bytes);
		}
		break;
	case CostOperation::FILTER:
	case CostOperation::PROJECTION:
		read_bytes = MultiplyCost(input.inputs[0].local_rows, input.inputs[0].width_bytes);
		// Charge result vector setup once before the first batch.
		if (input.finalize_source != CostFinalizeSource::NONE) {
			constexpr double dense_projection_setup = 96000;
			constexpr double ungrouped_projection_setup = 12800;
			startup_cpu = input.finalize_source == CostFinalizeSource::PERFECT_HASH ? dense_projection_setup
			                                                                        : ungrouped_projection_setup;
			cpu = AddCost(cpu, startup_cpu);
		}
		cpu = AddCost(cpu, input.inputs[0].local_rows);
		break;
	case CostOperation::VECTOR_PROJECTION:
		read_bytes = 0;
		cpu = AddCost(cpu, input.inputs[0].Batches().chunks);
		break;
	default:
		throw InvalidInputException("Invalid relational cost operation");
	}
	return {cpu, read_bytes, 0, startup_cpu};
}

double CostEstimate::AddToChildCost(double prefix) const {
	return AddCost(prefix, total);
}

CostEstimate NativeCostModel::Estimate(const CostInput &input, const CostResources &resources,
                                       const vector<CostEstimate> &children,
                                       optional_ptr<const cbo::LocalCostModel> local) const {
	auto cost = EstimateInternal(input, resources, children, false, local);
	if (check_interrupt) {
		check_interrupt();
	}
	return cost;
}

CostEstimate NativeCostModel::GetLowerBound(const CostInput &input, const CostResources &resources,
                                            const vector<CostEstimate> &children,
                                            optional_ptr<const cbo::LocalCostModel> local) const {
	if (!children.empty() && children.size() != input.inputs.size()) {
		throw InvalidInputException("CBO cost bound requires all selected children");
	}
	auto lower = EstimateInternal(input, resources, {}, true, local);
	// Fused scans replace child work. Window stages add work in pipeline order, so regrouping can round up.
	if (lower.feasible && !children.empty() && input.operation != CostOperation::FILTER_SCAN &&
	    input.operation != CostOperation::WINDOW) {
		// Match the summation order in EstimateInternal. Keep the memory bound local to this operator.
		CostPoll poll {check_interrupt};
		const idx_t count = input.operation == CostOperation::RECURSIVE_KEY_JOIN ? 1 : children.size();
		for (idx_t i = 0; i < count; i++) {
			poll.Step();
			ValidateCostNumber(children[i].total);
			lower.child_cost = children[i].AddToChildCost(lower.child_cost);
		}
		lower.total = AddCost(lower.child_cost, lower.total);
	}
	if (check_interrupt) {
		check_interrupt();
	}
	return lower;
}

CostEstimate NativeCostModel::EstimateInternal(const CostInput &input, const CostResources &resources,
                                               const vector<CostEstimate> &children, bool lower_bound,
                                               optional_ptr<const cbo::LocalCostModel> local) const {
	CostPoll poll {check_interrupt};
	input.topology.Validate();
	ValidateRelation(input.output, input.topology);
	ValidateCostNumber(resources.memory_limit_bytes);
	if (!input.consumption.empty() &&
	    (input.operation != CostOperation::PROVIDER || input.consumption.size() != input.inputs.size())) {
		throw InvalidInputException("CBO local quotes require one consumption mode per physical slot");
	}
	const bool recursive =
	    input.operation == CostOperation::RECURSIVE_UNION || input.operation == CostOperation::RECURSIVE_UNION_ALL;
	if ((input.ref_recurring || input.recursive_using_key) && !recursive) {
		throw InvalidInputException("Recurring storage requires a recursive union");
	}
	if (recursive && (input.can_spill || input.topology.hosts != 1 ||
	                  ((input.operation == CostOperation::RECURSIVE_UNION || input.recursive_using_key) &&
	                   !input.aggregate_memory_bytes))) {
		throw InvalidInputException("Recursive union requires local nonspillable state and a priced distinct table");
	}
	ValidateCostNumber(input.groups);
	ValidateCostNumber(input.allocated_groups);
	ValidateCostNumber(input.retained_rows);
	ValidateCostNumber(input.group_state_bytes);
	if (input.aggregate_memory_bytes) {
		ValidateCostNumber(*input.aggregate_memory_bytes);
		if (input.operation != CostOperation::HASH_AGGREGATE && input.operation != CostOperation::UNGROUPED_AGGREGATE &&
		    input.operation != CostOperation::LIMITED_DISTINCT && input.operation != CostOperation::HASH_JOIN &&
		    input.operation != CostOperation::RECURSIVE_UNION && !input.recursive_using_key) {
			throw InvalidInputException("Native aggregate memory requires a hash aggregate or hash join cost");
		}
		if (input.operation == CostOperation::HASH_JOIN &&
		    (!input.group_state_bytes || input.can_spill || input.can_spill_while_scanning)) {
			throw InvalidInputException("Native grouped MARK memory requires nonspillable aggregate state");
		}
	}
	ValidateCostNumber(input.sort_key_bytes);
	ValidateCostNumber(input.sort_payload_bytes);
	if (input.sample_memory_bytes) {
		ValidateCostNumber(*input.sample_memory_bytes);
		if ((input.operation != CostOperation::SAMPLE && input.operation != CostOperation::SAMPLE_SCAN) ||
		    *input.sample_memory_bytes < input.fixed_memory_bytes) {
			throw InvalidInputException("Invalid native SAMPLE memory cost");
		}
	}
	const auto &delivery = input.cte_delivery;
	if (input.cte_read_ahead_chunks && !delivery.buffered) {
		throw InvalidInputException("CTE read-ahead requires a buffered consumer");
	}
	if (input.direct_grouped_consumers &&
	    (delivery.direct != input.direct_grouped_consumers || delivery.buffered || delivery.materialized)) {
		throw InvalidInputException("Fixed grouped CTE delivery requires all consumers to be direct");
	}
	if (delivery.unresolved) {
		throw InvalidInputException("Unresolved CTE delivery cost");
	}
	if ((delivery.direct || delivery.buffered || delivery.materialized) &&
	    (input.operation != CostOperation::CTE || input.cte_policy != CTEExecutionPolicy::ADAPTIVE)) {
		throw InvalidInputException("Consumer delivery requires an adaptive CTE cost");
	}
	if (input.delim_producer.IsValid() && (input.operation != CostOperation::HASH_JOIN ||
	                                       input.delim_producer.GetIndex() > 1 || input.build_child != 1)) {
		throw InvalidInputException("Invalid Delim hash join producer");
	}
	const bool cache_delim = input.delim_producer.IsValid() && !input.delim_producer.GetIndex();
	if (input.column_data_block) {
		const auto &block = *input.column_data_block;
		if ((!cache_delim && !recursive && input.operation != CostOperation::CTE &&
		     input.operation != CostOperation::NESTED_LOOP_JOIN && input.operation != CostOperation::POSITIONAL_JOIN &&
		     input.operation != CostOperation::ASOF_LOOP_JOIN && input.operation != CostOperation::FOLDED_VALUES) ||
		    !block.column_count || !block.payload_bytes || block.payload_bytes > block.allocation_bytes) {
			throw InvalidInputException("Invalid CBO column data block layout");
		}
		idx_t next = 0;
		for (auto &heap : block.dedicated_heaps) {
			poll.Step();
			if (heap.descriptor_index < next || heap.descriptor_index >= block.vector_bytes.size() ||
			    heap.allocation_bytes <= block.payload_bytes || heap.ordinary_length > block.payload_bytes ||
			    !(heap.oversized_fraction > 0 && heap.oversized_fraction <= 1)) {
				throw InvalidInputException("Invalid CBO column data dedicated heap");
			}
			next = heap.descriptor_index + 1;
		}
		for (auto bytes : block.vector_bytes) {
			poll.Step();
			if (!bytes || bytes > block.payload_bytes) {
				throw InvalidInputException("Invalid CBO column data vector allocation");
			}
		}
	}
	if (input.top_key_memory_bytes) {
		ValidateCostNumber(*input.top_key_memory_bytes);
		if (input.operation != CostOperation::TOP_KEY_FILTER ||
		    *input.top_key_memory_bytes < input.fixed_memory_bytes) {
			throw InvalidInputException("Invalid native TopKey memory cost");
		}
	}
	if (input.projection_memory_bytes) {
		ValidateCostNumber(*input.projection_memory_bytes);
		if (input.operation != CostOperation::PROJECTION && input.operation != CostOperation::FILTER &&
		    input.operation != CostOperation::SCAN && input.operation != CostOperation::RUNTIME_VALUES) {
			throw InvalidInputException(
			    "Expression buffers require a native projection, filter, scan or runtime VALUES");
		}
	}
	if (input.operation == CostOperation::TOP_KEY_FILTER &&
	    (!input.top_key_memory_bytes || !input.retained_rows || !input.sort_key_bytes || input.can_spill ||
	     input.can_spill_while_scanning)) {
		throw InvalidInputException("Native TopKey cost requires bounded key state without spill");
	}
	if (input.scan_work) {
		if ((input.operation != CostOperation::SCAN && input.operation != CostOperation::FILTER_SCAN) ||
		    input.topology.hosts != 1) {
			throw InvalidInputException("Local scan work requires a local scan cost");
		}
		const auto &scan = *input.scan_work;
		for (auto value : {scan.base_gets, scan.delta_gets, scan.base_bytes, scan.delta_bytes, scan.index_gets,
		                   scan.index_bytes, scan.synopsis_gets, scan.storage_predicate_evaluations,
		                   scan.native_filter_rows, scan.candidate_batches, scan.selection_rows}) {
			ValidateCostNumber(value);
		}
	}
	if (input.operation == CostOperation::FILTER_SCAN && !input.scan_work) {
		throw InvalidInputException("Fused scan filter requires complete source work");
	}
	if (input.pivot_columns && input.operation != CostOperation::PIVOT) {
		throw InvalidInputException("Pivot column count requires a PIVOT operation");
	}
	ValidateCostNumber(input.fixed_memory_bytes);
	ValidateCostNumber(input.extra_cpu_work);
	if (input.finalize_source != CostFinalizeSource::NONE && input.operation != CostOperation::PROJECTION) {
		throw InvalidInputException("Aggregate finalization requires a projection");
	}
	if (input.aggregate_state_work) {
		if (input.operation != CostOperation::HASH_AGGREGATE && input.operation != CostOperation::UNGROUPED_AGGREGATE &&
		    input.operation != CostOperation::PERFECT_HASH_AGGREGATE &&
		    input.operation != CostOperation::PARTITIONED_AGGREGATE) {
			throw InvalidInputException("Invalid CBO aggregate state work");
		}
		auto &work = *input.aggregate_state_work;
		ValidateCostNumber(work.initialize_states);
		ValidateCostNumber(work.update_rows);
		ValidateCostNumber(work.validity_count_rows);
		if (work.validity_count_rows > work.update_rows ||
		    (work.validity_count_rows && input.operation != CostOperation::PERFECT_HASH_AGGREGATE)) {
			throw InvalidInputException("Invalid dense validity count work");
		}
		ValidateCostNumber(work.integer_accumulation_rows);
		if (work.integer_accumulation_rows > work.update_rows ||
		    (work.integer_accumulation_rows && input.operation != CostOperation::UNGROUPED_AGGREGATE &&
		     input.operation != CostOperation::PARTITIONED_AGGREGATE)) {
			throw InvalidInputException("Invalid clustered integer accumulation work");
		}
		ValidateCostNumber(work.state_pointer_writes);
		ValidateCostNumber(work.merge_key_work);
		ValidateCostNumber(work.combine_states);
		ValidateCostNumber(work.import_states);
		ValidateCostNumber(work.finalize_states);
		if (work.startup_merge_work) {
			ValidateCostNumber(*work.startup_merge_work);
			if (*work.startup_merge_work > AggregateMergeWork(work)) {
				throw InvalidInputException("CBO aggregate startup exceeds total merge work");
			}
		}
		if (work.startup_finalize_states) {
			ValidateCostNumber(*work.startup_finalize_states);
			if (*work.startup_finalize_states > work.finalize_states) {
				throw InvalidInputException("CBO aggregate startup exceeds total finalization work");
			}
		}
	}
	ValidateCostNumber(input.consumed_rows);
	ValidateCostNumber(input.executions);
	if (input.can_spill_while_scanning && !input.can_spill) {
		throw InvalidInputException("CBO source eviction requires spill support");
	}
	if (!input.executions) {
		throw InvalidInputException("CBO executions must be positive");
	}
	if (input.inputs.size() != CostArity(input.operation, input.inputs.size()) ||
	    (!lower_bound && children.size() != input.inputs.size())) {
		throw InvalidInputException("CBO cost implementation arity mismatch");
	}
	for (auto &relation : input.inputs) {
		poll.Step();
		ValidateRelation(relation, input.topology);
	}
	if (!input.distinct_inputs.empty() && input.operation != CostOperation::HASH_AGGREGATE &&
	    input.operation != CostOperation::UNGROUPED_AGGREGATE) {
		throw InvalidInputException("Native DISTINCT reads require hash aggregate inputs");
	}
	for (auto &source : input.distinct_inputs) {
		poll.Step();
		ValidateRelation(source, input.topology);
		if (source.global_rows > input.inputs[0].global_rows || source.local_rows > input.inputs[0].local_rows) {
			throw InvalidInputException("Native DISTINCT source exceeds its input");
		}
	}
	if (!input.window_inputs.empty() &&
	    ((input.operation != CostOperation::EXCEPT_ALL && input.operation != CostOperation::INTERSECT_ALL) ||
	     input.window_inputs.size() != input.inputs.size())) {
		throw InvalidInputException("CBO bag cost needs one Window description per input");
	}
	for (idx_t index = 0; index < input.window_inputs.size(); index++) {
		poll.Step();
		auto &window = input.window_inputs[index];
		ValidateRelation(window.grouping, input.topology);
		ValidateCostNumber(window.sort_key_bytes);
		ValidateCostNumber(window.sort_payload_bytes);
		if (window.grouping.global_rows != input.inputs[index].global_rows ||
		    window.grouping.local_rows != input.inputs[index].local_rows ||
		    (window.partitioned && !window.grouping.width_bytes) ||
		    (!window.partitioned && (window.grouping.width_bytes || window.sort_key_bytes ||
		                             window.sort_payload_bytes || window.variable_sort_width)) ||
		    (!window.sort_key_bytes && (window.sort_payload_bytes || window.variable_sort_width))) {
			throw InvalidInputException("CBO bag Window description does not match its input");
		}
	}
	const bool range_join =
	    input.operation == CostOperation::PIECEWISE_MERGE_JOIN || input.operation == CostOperation::IE_JOIN;
	if (input.operation == CostOperation::RECURSIVE_KEY_JOIN &&
	    (input.build_child != 1 || input.topology.hosts != 1 || input.can_spill)) {
		throw InvalidInputException("Recursive key probe requires local nonspillable right state");
	}
	if (input.operation == CostOperation::POSITIONAL_JOIN && input.build_child != 1) {
		throw InvalidInputException("Native positional join materializes the right input");
	}
	if ((range_join || input.operation == CostOperation::ASOF_JOIN) && input.build_child != 1) {
		throw InvalidInputException("Native range join builds the right input first");
	}
	if (input.range_join_residuals && !range_join) {
		throw InvalidInputException("Range residuals require a native range join");
	}
	if ((input.operation == CostOperation::HASH_JOIN || input.operation == CostOperation::NESTED_LOOP_JOIN) &&
	    input.build_child >= 2) {
		throw InvalidInputException("CBO join cost has an invalid build child");
	}
	if ((input.operation == CostOperation::HASH_AGGREGATE || input.operation == CostOperation::UNGROUPED_AGGREGATE ||
	     input.operation == CostOperation::LIMITED_DISTINCT ||
	     input.operation == CostOperation::PERFECT_HASH_AGGREGATE ||
	     input.operation == CostOperation::PARTITIONED_AGGREGATE || input.operation == CostOperation::UNION_DISTINCT ||
	     input.operation == CostOperation::EXCEPT_DISTINCT || input.operation == CostOperation::INTERSECT_DISTINCT) &&
	    input.output.local_rows > 0 && (!input.groups || !input.group_state_bytes)) {
		throw InvalidInputException("CBO aggregate state needs explicit groups and state width");
	}
	if (input.operation == CostOperation::PERFECT_HASH_AGGREGATE && input.allocated_groups < 1) {
		throw InvalidInputException("CBO perfect hash aggregate needs explicit dense slots");
	}
	CostEstimate result;
	const bool adaptive_cte = input.operation == CostOperation::CTE && input.cte_policy == CTEExecutionPolicy::ADAPTIVE;
	result.memory_check_deferred = input.memory_check_deferred || adaptive_cte || input.projection_memory_bytes;
	result.memory_is_estimate = result.memory_check_deferred;
	result.global_rows = input.output.global_rows;
	result.local_rows = input.output.local_rows;
	result.executions = input.executions;
	result.threads = input.threads;
	result.statistics_unknown = input.output.has_unknown_rows;
	if (!input.threads || input.threads > resources.max_threads || input.threads > input.topology.workers_per_host ||
	    (input.threads > 1 && !input.parallel)) {
		RejectCost(result, CostRejection::THREADS);
		return result;
	}
	if (input.operation != CostOperation::WINDOW && !input.window_stages.empty()) {
		throw InvalidInputException("Only Window cost can own lowering stages");
	}
	if (input.operation == CostOperation::WINDOW) {
		if (input.window_stages.empty() || input.window_stages.size() > 10000 || !input.window_inputs.empty() ||
		    input.fixed_memory_bytes || input.extra_cpu_work || input.groups || input.allocated_groups ||
		    input.retained_rows || input.consumed_rows || input.group_state_bytes || input.sort_key_bytes ||
		    input.sort_payload_bytes || input.variable_state || input.can_spill || input.can_spill_while_scanning ||
		    input.aggregate_memory_bytes || input.memory_check_deferred || input.sample_memory_bytes ||
		    input.top_key_memory_bytes || input.sample_blocking) {
			throw InvalidInputException("Invalid fixed Window cost pipeline");
		}
		auto same_relation = [](const CostRelation &a, const CostRelation &b) {
			return a.global_rows == b.global_rows && a.local_rows == b.local_rows && a.width_bytes == b.width_bytes &&
			       a.has_unknown_rows == b.has_unknown_rows && a.has_variable_width == b.has_variable_width &&
			       a.SameBatching(b);
		};
		CostEstimate running;
		if (!children.empty()) {
			running = children[0];
		}
		auto previous = input.inputs[0];
		for (const auto &description : input.window_stages) {
			poll.Step();
			auto stage = description;
			if (!stage.window_stages.empty() || !stage.window_inputs.empty() || stage.executions != 1 ||
			    stage.inputs.size() != 1 || !same_relation(stage.inputs[0], previous) ||
			    (stage.operation != CostOperation::MATERIALIZE && stage.operation != CostOperation::SORT &&
			     stage.operation != CostOperation::TOP_N && stage.operation != CostOperation::PROJECTION &&
			     stage.operation != CostOperation::VECTOR_PROJECTION &&
			     stage.operation != CostOperation::PASS_THROUGH)) {
				throw InvalidInputException("Invalid fixed Window cost stage");
			}
			stage.executions = input.executions;
			stage.topology = input.topology;
			stage.threads = input.threads;
			stage.parallel = input.parallel;
			previous = stage.output;
			running = EstimateInternal(stage, resources, {running}, lower_bound, local);
			if (!running.feasible) {
				return running;
			}
		}
		if (!same_relation(previous, input.output)) {
			throw InvalidInputException("Window cost pipeline output does not match its descriptor");
		}
		running.child_cost = children.empty() ? 0 : children[0].total;
		return running;
	}
	double child_memory = 0;
	double child_resident_memory = 0;
	double child_startup = 0;
	CostDeferredMemory conditional;
	bool has_conditional_memory = adaptive_cte || input.projection_memory_bytes;
	for (idx_t i = 0; i < children.size(); i++) {
		poll.Step();
		auto &child = children[i];
		const bool drain = !input.consumption.empty() && input.consumption[i] == InputConsumption::DRAIN;
		ValidateCostNumber(child.total);
		ValidateCostNumber(child.startup);
		ValidateCostNumber(child.cpu_work);
		ValidateCostNumber(child.read_bytes);
		ValidateCostNumber(child.write_bytes);
		ValidateCostNumber(child.peak_memory_bytes);
		ValidateCostNumber(child.reclaimable_memory_bytes);
		ValidateCostNumber(child.released_on_drain_bytes);
		if (child.deferred_memory) {
			auto &deferred = *child.deferred_memory;
			ValidateCostNumber(deferred.required_peak_bytes);
			ValidateCostNumber(deferred.conditional_peak_bytes);
			ValidateCostNumber(deferred.output_pipeline_bytes);
			ValidateCostNumber(deferred.retained_bytes);
			if (!child.memory_check_deferred || !child.memory_is_estimate ||
			    deferred.retained_bytes > deferred.output_pipeline_bytes ||
			    deferred.output_pipeline_bytes > deferred.conditional_peak_bytes ||
			    child.peak_memory_bytes != AddCost(deferred.required_peak_bytes, deferred.conditional_peak_bytes) ||
			    child.reclaimable_memory_bytes > deferred.required_peak_bytes) {
				throw InvalidInputException("Invalid CBO conditional child memory");
			}
			has_conditional_memory = true;
			conditional.conditional_peak_bytes =
			    AddCost(conditional.conditional_peak_bytes, deferred.conditional_peak_bytes);
			conditional.output_pipeline_bytes = AddCost(
			    conditional.output_pipeline_bytes, drain ? deferred.retained_bytes : deferred.output_pipeline_bytes);
			conditional.retained_bytes = AddCost(conditional.retained_bytes, deferred.retained_bytes);
		}
		if (child.reclaimable_memory_bytes > child.peak_memory_bytes) {
			throw InvalidInputException("CBO reclaimable child memory exceeds its peak");
		}
		if (child.released_on_drain_bytes > child.GetRequiredPeakMemory() - child.reclaimable_memory_bytes) {
			throw InvalidInputException("CBO drained memory exceeds resident state");
		}
		ValidateCostNumber(child.spill_bytes);
		if (child.startup > child.total) {
			throw InvalidInputException("CBO child startup exceeds its total cost");
		}
		if (!child.feasible) {
			RejectCost(result, CostRejection::CHILD);
			return result;
		}
		result.deferred_admission |= child.deferred_admission;
		// The state scan identifies the existing recursive index. Only the probe pipeline runs.
		if (input.operation == CostOperation::RECURSIVE_KEY_JOIN && i == 1) {
			continue;
		}
		result.child_cost = child.AddToChildCost(result.child_cost);
		result.cpu_work = AddCost(result.cpu_work, child.cpu_work);
		result.read_bytes = AddCost(result.read_bytes, child.read_bytes);
		result.write_bytes = AddCost(result.write_bytes, child.write_bytes);
		result.spill_bytes = AddCost(result.spill_bytes, child.spill_bytes);
		child_memory = AddCost(child_memory, child.GetRequiredPeakMemory());
		child_resident_memory =
		    AddCost(child_resident_memory, child.GetRequiredPeakMemory() - child.reclaimable_memory_bytes);
		child_startup = AddCost(child_startup, drain ? child.total : child.startup);
		result.statistics_unknown = result.statistics_unknown || child.statistics_unknown;
		result.memory_is_estimate = result.memory_is_estimate || child.memory_is_estimate;
		result.memory_check_deferred = result.memory_check_deferred || child.memory_check_deferred;
	}
	if (input.operation == CostOperation::FILTER_SCAN) {
		if (!children.empty() && (children[0].write_bytes || children[0].spill_bytes)) {
			throw InvalidInputException("Fused scan filter requires a read-only direct scan child");
		}
		// The logical scan child proves inputs; its work is executed and priced here once.
		result.child_cost = result.cpu_work = result.read_bytes = result.write_bytes = result.spill_bytes = 0;
		child_startup = 0;
	}
	double cpu = input.extra_cpu_work;
	double read_bytes = 0;
	double write_bytes = 0;
	double startup_cpu = 0;
	double startup_bytes = 0;
	double memory = input.fixed_memory_bytes;
	bool variable_memory = input.variable_state;
	bool memory_rows_unknown = false;
	for (auto &relation : input.inputs) {
		poll.Step();
		result.statistics_unknown = result.statistics_unknown || relation.has_unknown_rows;
		read_bytes = AddCost(read_bytes, MultiplyCost(relation.local_rows, relation.width_bytes));
	}
	for (auto &source : input.distinct_inputs) {
		poll.Step();
		result.statistics_unknown = result.statistics_unknown || source.has_unknown_rows;
		read_bytes = AddCost(read_bytes, MultiplyCost(source.local_rows, source.width_bytes));
	}
	cbo::ScopeWork scope;
	auto apply_local_cost = [&](const cbo::LocalCostModel &fallback, double processed_rows = 0) {
		const cbo::LocalCostModel &model = local ? *local : fallback;
		const cbo::LocalCostInput request {input.operation,
		                                   input.output,
		                                   input.inputs,
		                                   cpu,
		                                   input.scan_work,
		                                   input.finalize_source,
		                                   input.build_child,
		                                   read_bytes,
		                                   input.allocated_groups,
		                                   input.sort_key_bytes,
		                                   input.sort_payload_bytes,
		                                   input.retained_rows,
		                                   input.pivot_columns,
		                                   input.sample_blocking,
		                                   processed_rows,
		                                   write_bytes,
		                                   input.group_state_bytes,
		                                   input.threads,
		                                   &scope};
		const auto quote = lower_bound ? model.LowerBound(request) : model.Estimate(request);
		for (auto value : {quote.cpu_work, quote.read_bytes, quote.write_bytes, quote.startup_cpu, quote.startup_bytes,
		                   quote.state_bytes}) {
			ValidateCostNumber(value);
		}
		// Native nested loops charge the build before probing, even for an empty probe.
		if ((input.operation != CostOperation::NESTED_LOOP_JOIN && quote.startup_cpu > quote.cpu_work) ||
		    quote.startup_bytes > AddCost(quote.read_bytes, quote.write_bytes)) {
			throw InvalidInputException("CBO local startup exceeds total work");
		}
		cpu = quote.cpu_work;
		read_bytes = quote.read_bytes;
		write_bytes = quote.write_bytes;
		startup_cpu = quote.startup_cpu;
		startup_bytes = quote.startup_bytes;
		memory = AddCost(memory, quote.state_bytes);
	};
	switch (input.operation) {
	case CostOperation::UNION_ALL:
		apply_local_cost(cbo::MultiInputCostModel(input.operation));
		break;
	case CostOperation::UNION_DISTINCT:
	case CostOperation::EXCEPT_ALL:
	case CostOperation::EXCEPT_DISTINCT:
	case CostOperation::INTERSECT_ALL:
	case CostOperation::INTERSECT_DISTINCT: {
		const bool union_distinct = input.operation == CostOperation::UNION_DISTINCT;
		const bool bag_join =
		    input.operation == CostOperation::EXCEPT_ALL || input.operation == CostOperation::INTERSECT_ALL;
		double rows = 0;
		for (idx_t index = 0; index < input.inputs.size(); index++) {
			poll.Step();
			auto &relation = input.inputs[index];
			rows = AddCost(rows, relation.local_rows);
			if (bag_join) {
				if (input.window_inputs.empty() || input.window_inputs[index].partitioned) {
					double key_words = 1;
					if (!input.window_inputs.empty()) {
						auto &window = input.window_inputs[index];
						if (window.sort_key_bytes) {
							key_words = MaxValue(1.0, std::ceil(window.sort_key_bytes / double(sizeof(uint64_t))));
							auto row_width = AddCost(window.sort_key_bytes, window.sort_payload_bytes);
							cpu = AddCost(cpu, MultiplyCost(MultiplyCost(2, relation.local_rows),
							                                std::ceil(row_width / double(sizeof(uint64_t)))));
							auto bytes = MultiplyCost(relation.local_rows, row_width);
							write_bytes = AddCost(write_bytes, bytes);
							read_bytes = AddCost(read_bytes, bytes);
							memory = AddCost(memory, bytes);
							variable_memory = variable_memory || window.variable_sort_width;
						}
					}
					cpu = AddCost(cpu, MultiplyCost(MultiplyCost(relation.local_rows,
					                                             std::log2(MaxValue(2.0, relation.local_rows))),
					                                key_words));
				}
				if (input.window_inputs.empty()) {
					memory = AddCost(memory, MultiplyCost(relation.local_rows, AddCost(relation.width_bytes, 8)));
					write_bytes =
					    AddCost(write_bytes, MultiplyCost(relation.local_rows, AddCost(relation.width_bytes, 8)));
				}
			}
			variable_memory = variable_memory || relation.has_variable_width || relation.has_unknown_rows;
			memory_rows_unknown = memory_rows_unknown || relation.has_unknown_rows;
		}
		apply_local_cost(cbo::MultiInputCostModel(input.operation), rows);
		if (!union_distinct) {
			auto &build = input.inputs[1];
			result.build_rows = build.local_rows;
			result.probe_rows = input.inputs[0].local_rows;
			memory = AddCost(memory, MultiplyCost(build.local_rows, AddCost(build.width_bytes, bag_join ? 8 : 0)));
		}
		if (!bag_join) {
			result.groups = input.groups;
			result.group_state_bytes = input.group_state_bytes;

			memory = AddCost(memory, MultiplyCost(input.groups, input.group_state_bytes));
		}

		child_startup = result.child_cost;
		break;
	}
	case CostOperation::PROVIDER:
	case CostOperation::PASS_THROUGH:
	case CostOperation::FILTER_SCAN:
	case CostOperation::SCAN:
	case CostOperation::FILTER:
	case CostOperation::PROJECTION:
	case CostOperation::VECTOR_PROJECTION: {
		cbo::RelationalCostModel relational;
		if (!local && input.operation == CostOperation::PROVIDER) {
			throw InvalidInputException("Missing provider cost model");
		}
		apply_local_cost(relational);
		break;
	}
	case CostOperation::TABLE_IN_OUT:
	case CostOperation::PIVOT:
		variable_memory = true;
		DUCKDB_EXPLICIT_FALLTHROUGH;
	case CostOperation::UNNEST:
	case CostOperation::FOLDED_VALUES:
	case CostOperation::RUNTIME_VALUES:
		apply_local_cost(cbo::PipelineCostModel(input.operation));
		if (!lower_bound && input.operation == CostOperation::FOLDED_VALUES) {
			memory = AddCost(memory, ColumnDataBytes(input.output.local_rows, input.output.width_bytes,
			                                         input.column_data_block, poll));
		}
		break;
	case CostOperation::ASOF_LOOP_JOIN: {
		if (input.build_child != 0) {
			throw InvalidInputException("Inverse ASOF loop materializes the numbered left input");
		}
		const auto &build = input.inputs[0];
		const auto &probe = input.inputs[1];
		result.build_rows = build.local_rows;
		result.probe_rows = probe.local_rows;
		result.groups = input.output.local_rows;
		result.group_state_bytes = input.group_state_bytes;
		apply_local_cost(cbo::MultiInputCostModel(input.operation));
		const auto numbered = AddCost(build.width_bytes, sizeof(int64_t));
		const auto states = MultiplyCost(result.groups, AddCost(input.group_state_bytes, 2 * sizeof(int64_t)));
		auto buffered = ColumnDataBytes(build.local_rows, numbered, input.column_data_block, poll);
		memory = AddCost(memory, AddCost(buffered, states));
		variable_memory = true;
		memory_rows_unknown = build.has_unknown_rows || input.output.has_unknown_rows;
		child_startup = result.child_cost;
		break;
	}
	case CostOperation::ASOF_JOIN:
	case CostOperation::IE_JOIN: {
		const auto &right = input.inputs[1];
		const auto &left = input.inputs[0];
		result.build_rows = right.local_rows;
		result.probe_rows = left.local_rows;
		apply_local_cost(cbo::MultiInputCostModel(input.operation));
		variable_memory = true;
		memory_rows_unknown = left.has_unknown_rows || right.has_unknown_rows;
		child_startup = result.child_cost;
		break;
	}
	case CostOperation::PIECEWISE_MERGE_JOIN: {
		const auto &build = input.inputs[1];
		const auto &probe = input.inputs[0];
		result.build_rows = build.local_rows;
		result.probe_rows = probe.local_rows;
		apply_local_cost(cbo::MultiInputCostModel(input.operation));
		memory_rows_unknown = build.has_unknown_rows || probe.has_unknown_rows;
		variable_memory = variable_memory || build.has_variable_width || probe.has_variable_width;
		if (!children.empty()) {
			child_startup = AddCost(child_startup, children[1].total - children[1].startup);
		}
		break;
	}
	case CostOperation::POSITIONAL_SCAN:
	case CostOperation::POSITIONAL_JOIN: {
		const auto &left = input.inputs[0];
		const auto &right = input.inputs[1];
		apply_local_cost(cbo::MultiInputCostModel(input.operation));
		variable_memory = variable_memory || left.has_variable_width || right.has_variable_width;
		if (input.operation == CostOperation::POSITIONAL_SCAN) {
			break;
		}
		result.probe_rows = left.local_rows;
		result.build_rows = right.local_rows;
		memory = AddCost(memory, ColumnDataBytes(right.local_rows, right.width_bytes, input.column_data_block, poll));
		memory_rows_unknown = right.has_unknown_rows;
		if (!children.empty()) {
			child_startup = AddCost(child_startup, children[1].total - children[1].startup);
		}
		break;
	}
	case CostOperation::RECURSIVE_KEY_JOIN: {
		const auto &probe = input.inputs[0];
		result.probe_rows = probe.local_rows;
		apply_local_cost(cbo::MultiInputCostModel(input.operation));
		const auto &state = input.inputs[1];
		if (input.recursive_partial_key) {
			// The partial index grows by powers of two as new state groups arrive.
			result.build_rows = state.local_rows;
			const auto entries =
			    state.local_rows > 0 ? std::exp2(std::ceil(std::log2(MaxValue(1.0, state.local_rows)))) : 0;
			const auto heads = MaxValue(1024.0, entries);
			const auto entry_size = sizeof(RecursiveCTEPartialKeyIndex::Entry);
			memory = AddCost(memory, AddCost(MultiplyCost(heads, sizeof(idx_t)), MultiplyCost(entries, entry_size)));
			result.memory_is_estimate = true;
			cpu = AddCost(cpu, state.local_rows);
			write_bytes = MultiplyCost(state.local_rows, entry_size + sizeof(idx_t));
			const auto extra = MaxValue(0.0, input.output.local_rows - probe.local_rows);
			read_bytes = AddCost(read_bytes, MultiplyCost(extra, state.width_bytes));
		}
		break;
	}
	case CostOperation::HASH_JOIN:
	case CostOperation::NESTED_LOOP_JOIN: {
		auto &build = input.inputs[input.build_child];
		auto &probe = input.inputs[1 - input.build_child];
		result.build_rows = build.local_rows;
		result.probe_rows = probe.local_rows;
		apply_local_cost(cbo::JoinCostModel(input.operation));
		if (cache_delim) {
			const auto cached = MultiplyCost(probe.local_rows, probe.width_bytes);
			memory =
			    AddCost(memory, ColumnDataBytes(probe.local_rows, probe.width_bytes, input.column_data_block, poll));
			memory = AddCost(memory, MultiplyCost(build.local_rows, build.width_bytes));
			write_bytes = AddCost(write_bytes, cached);
			read_bytes = AddCost(read_bytes, cached);
			startup_bytes = AddCost(startup_bytes, cached);
			startup_cpu = AddCost(startup_cpu, probe.local_rows);
			cpu = AddCost(cpu, probe.local_rows);
		} else {
			memory =
			    AddCost(memory, ColumnDataBytes(build.local_rows, build.width_bytes, input.column_data_block, poll));
		}
		if (input.operation == CostOperation::HASH_JOIN && input.aggregate_memory_bytes) {
			memory = AddCost(memory, *input.aggregate_memory_bytes);
			result.groups = input.groups;
			result.group_state_bytes = input.group_state_bytes;
		}
		variable_memory = variable_memory || build.has_variable_width || build.has_unknown_rows;
		memory_rows_unknown = build.has_unknown_rows || (cache_delim && probe.has_unknown_rows);
		if (cache_delim) {
			child_startup = result.child_cost;
		} else if (!children.empty()) {
			child_startup =
			    AddCost(child_startup, children[input.build_child].total - children[input.build_child].startup);
		}
		break;
	}
	case CostOperation::PARTITIONED_AGGREGATE:
	case CostOperation::PERFECT_HASH_AGGREGATE:
	case CostOperation::LIMITED_DISTINCT:
	case CostOperation::UNGROUPED_AGGREGATE:
	case CostOperation::HASH_AGGREGATE: {
		const bool perfect = input.operation == CostOperation::PERFECT_HASH_AGGREGATE;
		const bool limited = input.operation == CostOperation::LIMITED_DISTINCT;
		auto consumed =
		    limited ? MinValue(input.inputs[0].local_rows, input.consumed_rows) : input.inputs[0].local_rows;
		if (limited) {
			read_bytes = MultiplyCost(consumed, input.inputs[0].width_bytes);
		}
		auto slots = perfect ? input.allocated_groups : input.groups;
		result.groups = input.groups;
		result.group_state_bytes = input.group_state_bytes;
		apply_local_cost(cbo::BlockingCostModel(input.operation), consumed);
		if (input.aggregate_state_work) {
			auto &work = *input.aggregate_state_work;
			// Validity-only updates avoid loading and adding the payload.
			constexpr double validity_count_weight = 0.625;
			const auto updates =
			    AddCost(work.update_rows - work.validity_count_rows, work.validity_count_rows * validity_count_weight);
			// Incremental payload work over a validity-only clustered update.
			constexpr double accumulation_weight = 2.0 / 3.0;
			const auto update_cpu = AddCost(AddCost(updates, work.state_pointer_writes),
			                                work.integer_accumulation_rows * accumulation_weight);
			const auto init_and_update_cpu = AddCost(work.initialize_states, update_cpu);
			const auto merge_cpu = AggregateMergeWork(work);
			cpu = AddCost(cpu, AddCost(init_and_update_cpu, AddCost(merge_cpu, work.finalize_states)));
			const auto startup_merge = work.startup_merge_work.value_or(merge_cpu);
			const auto startup_finalize = work.startup_finalize_states.value_or(work.finalize_states);
			startup_cpu = AddCost(startup_cpu, AddCost(init_and_update_cpu, AddCost(startup_merge, startup_finalize)));
		}
		startup_bytes = read_bytes;
		child_startup = result.child_cost;
		memory = input.aggregate_memory_bytes ? MaxValue(memory, *input.aggregate_memory_bytes)
		                                      : AddCost(memory, MultiplyCost(slots, input.group_state_bytes));
		variable_memory = variable_memory || input.output.has_unknown_rows;
		memory_rows_unknown = input.output.has_unknown_rows;
		break;
	}
	case CostOperation::TOP_N:
	case CostOperation::SORT: {
		apply_local_cost(cbo::OrderingCostModel(input.operation));
		variable_memory = variable_memory || input.inputs[0].has_variable_width || input.inputs[0].has_unknown_rows;
		memory_rows_unknown = input.inputs[0].has_unknown_rows;
		break;
	}
	case CostOperation::TOP_KEY_FILTER: {
		apply_local_cost(cbo::OrderingCostModel(input.operation));
		if (!lower_bound) {
			memory = *input.top_key_memory_bytes;
		}
		break;
	}

	case CostOperation::LIMIT:
		apply_local_cost(cbo::OrderingCostModel(input.operation));
		break;
	case CostOperation::SAMPLE_SCAN:
	case CostOperation::SAMPLE:
		apply_local_cost(cbo::PipelineCostModel(input.operation));
		if (!lower_bound && input.sample_memory_bytes) {
			memory = MaxValue(memory, *input.sample_memory_bytes);
		}
		break;
	case CostOperation::RECURSIVE_UNION:
	case CostOperation::RECURSIVE_UNION_ALL: {
		const auto &seed = input.inputs[0];
		const auto &step = input.inputs[1];
		const auto width = input.output.width_bytes;
		if (seed.width_bytes != step.width_bytes || (!input.recursive_using_key && seed.width_bytes != width)) {
			throw InvalidInputException("Recursive union requires matching input and output widths");
		}
		// A lower bound charges each child once and makes no assumption about convergence.
		read_bytes = 0;
		if (lower_bound) {
			break;
		}
		const auto iterations = double(RECURSIVE_CTE_ESTIMATED_ITERATIONS);
		const auto &repeated = children[1];
		auto repeat = [&](double &total, double work) {
			total = AddCost(total, MultiplyCost(iterations - 1, work));
		};
		repeat(result.child_cost, repeated.total);
		repeat(result.cpu_work, repeated.cpu_work);
		repeat(result.read_bytes, repeated.read_bytes);
		repeat(result.write_bytes, repeated.write_bytes);
		repeat(result.spill_bytes, repeated.spill_bytes);

		const auto rows = AddCost(seed.local_rows, MultiplyCost(iterations, step.local_rows));
		scope.using_key = input.recursive_using_key;
		scope.recurring = input.ref_recurring;
		apply_local_cost(cbo::ScopeCostModel(input.operation), rows);
		if (input.recursive_using_key) {
			// The hash table is also the recurring scan source. Only the iteration frontiers are materialized.
			const bool delta = input.operation == CostOperation::RECURSIVE_UNION;
			const auto frontier_width = delta ? width : seed.width_bytes;
			memory = AddCost(memory, *input.aggregate_memory_bytes);
			memory = AddCost(memory, ColumnDataBytes(MaxValue(seed.local_rows, step.local_rows), frontier_width,
			                                         input.column_data_block, poll));
			memory = AddCost(memory, ColumnDataBytes(step.local_rows, frontier_width, input.column_data_block, poll));
			result.memory_is_estimate = true;
			break;
		}
		child_startup = children[0].total;
		// The working and intermediate collections alternate. Only recurring scans keep the history.
		auto collection = [&](double count) {
			return ColumnDataBytes(count, width, input.column_data_block, poll);
		};
		memory = AddCost(memory, collection(MaxValue(seed.local_rows, step.local_rows)));
		memory = AddCost(memory, collection(step.local_rows));
		if (input.ref_recurring) {
			memory = AddCost(memory, collection(rows));
		}
		if (input.aggregate_memory_bytes) {
			memory = AddCost(memory, *input.aggregate_memory_bytes);
		}
		result.memory_is_estimate = true;
		break;
	}
	case CostOperation::CTE: {
		read_bytes = 0;
		if (lower_bound && adaptive_cte) {
			// Adaptive fanout can avoid materialization and stop an unconsumed producer early.
			break;
		}
		const auto &block = input.column_data_block;
		const auto rows = input.inputs[0].local_rows;
		const auto batch_rows = double(input.inputs[0].batch_rows);
		// UNION ALL forwards a partial final chunk before starting the next pipeline.
		const auto &pipelines = input.inputs[0].pipelines;
		const auto chunks = input.inputs[0].Batches().chunks;
		const auto width = input.inputs[0].width_bytes;
		const bool table = delivery.materialized || (!delivery.direct && !delivery.buffered);
		const bool spool = delivery.buffered && chunks > PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS &&
		                   BroadcastFanoutNeedsSpool(delivery.direct, delivery.buffered);
		// Direct pipelines reference the input. Buffered pipelines share one chunk pool and at most one spool.
		scope.direct = double(delivery.direct);
		double pool_bytes = 0;
		if (delivery.buffered) {
			const auto ahead = double(input.cte_read_ahead_chunks);
			const auto prefix = input.consumed_rows;
			auto pool_chunks = double(PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS);
			auto copied = rows;
			if (input.cte_read_ahead_chunks) {
				// Each streaming reader can hold its current chunk while a concurrent producer refills the queue.
				pool_chunks = AddCost(ahead, double(delivery.buffered));
				if (!spool && prefix > 0) {
					const auto needed = std::ceil(prefix / batch_rows);
					copied = MinValue(rows, MultiplyCost(AddCost(needed, ahead), batch_rows));
				}
			} else if (!spool) {
				// A serial reader drains each producer pipeline independently, including its last partial window.
				const auto window = pool_chunks * batch_rows;
				const auto fills = MaxValue(1.0, std::ceil(prefix / window));
				copied = MinValue(rows, MultiplyCost(fills, window));
				if (pipelines && delivery.buffered == 1 && !delivery.direct && prefix > 0) {
					copied = pipelines->Prefix(prefix, PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS).rows;
				}
			}
			// ChunkPool allocates full vectors even when only part of each vector is copied.
			const auto pool_rows = MultiplyCost(MinValue(chunks, pool_chunks), double(STANDARD_VECTOR_SIZE));
			scope.copied = copied;
			pool_bytes = MultiplyCost(pool_rows, width);
		}
		scope.collections = double(table) + double(spool);
		scope.lower_bound = lower_bound;
		scope.values = rows;
		if (scope.collections && !lower_bound && block) {
			const auto vectors = std::ceil(rows / double(STANDARD_VECTOR_SIZE));
			scope.vector_work = MultiplyCost(vectors, double(block->vector_bytes.size()));
			scope.values = MultiplyCost(rows, double(block->column_count));
		}
		apply_local_cost(cbo::ScopeCostModel(input.operation));
		if (!children.empty()) {
			child_startup = AddCost(child_startup, children[0].total - children[0].startup);
		}
		if (adaptive_cte) {
			if (input.direct_grouped_consumers) {
				break;
			}
			const auto estimated_bytes = ColumnDataBytes(rows, width, block, poll);
			// Keep the alternative working table reservation even when streaming is expected.
			auto retained = table && spool ? AddCost(estimated_bytes, estimated_bytes) : estimated_bytes;
			auto peak = AddCost(retained, pool_bytes);
			conditional.conditional_peak_bytes = AddCost(conditional.conditional_peak_bytes, peak);
			conditional.output_pipeline_bytes = AddCost(conditional.output_pipeline_bytes, peak);
			conditional.retained_bytes = AddCost(conditional.retained_bytes, retained);
			memory_rows_unknown = input.inputs[0].has_unknown_rows;
		} else if (input.cte_materialization_rows.IsValid()) {
			const auto rows = input.cte_materialization_rows.GetIndex();
			memory = AddCost(memory, ColumnDataBytes(double(rows), input.inputs[0].width_bytes, block, poll));
		} else {
			memory_rows_unknown = true;
			if (!lower_bound) {
				memory = AddCost(memory, ColumnDataBytes(rows, width, block, poll));
			}
		}
		variable_memory = variable_memory || input.inputs[0].has_variable_width;
		break;
	}
	case CostOperation::MATERIALIZE:
		apply_local_cost(cbo::PipelineCostModel(input.operation));
		variable_memory = variable_memory || input.inputs[0].has_variable_width || input.inputs[0].has_unknown_rows;
		memory_rows_unknown = input.inputs[0].has_unknown_rows;
		break;
	default:
		throw InternalException("Unknown CBO cost operation");
	}
	if (!lower_bound && input.range_join_residuals) {
		// Without a joint distribution, assume symmetric independent range keys for residual work only.
		const auto pairs = MultiplyCost(input.inputs[0].local_rows, input.inputs[1].local_rows);
		const auto fraction = input.operation == CostOperation::IE_JOIN ? 0.25 : 0.5;
		cpu = AddCost(cpu, MultiplyCost(MultiplyCost(pairs, fraction), double(input.range_join_residuals)));
	}
	for (auto &window : input.window_inputs) {
		poll.Step();
		if (!window.partitioned) {
			continue;
		}
		auto &grouping = window.grouping;
		auto bytes = MultiplyCost(grouping.local_rows, grouping.width_bytes);
		auto packing = MultiplyCost(MultiplyCost(2, grouping.local_rows),
		                            std::ceil(grouping.width_bytes / double(sizeof(uint64_t))));
		cpu = AddCost(cpu, packing);
		startup_cpu = AddCost(startup_cpu, packing);
		read_bytes = AddCost(read_bytes, bytes);
		write_bytes = AddCost(write_bytes, bytes);
		startup_bytes = AddCost(startup_bytes, MultiplyCost(2, bytes));
		memory = AddCost(memory, bytes);
		variable_memory = variable_memory || grouping.has_variable_width;
		memory_rows_unknown = memory_rows_unknown || grouping.has_unknown_rows;
		result.statistics_unknown = result.statistics_unknown || grouping.has_unknown_rows;
	}
	result.memory_is_estimate = result.memory_is_estimate || memory_rows_unknown || variable_memory;
	if (resources.require_known_memory && result.memory_is_estimate) {
		RejectCost(result, CostRejection::UNKNOWN_MEMORY);
		return result;
	}
	if (input.operation == CostOperation::CTE && input.cte_policy == CTEExecutionPolicy::MATERIALIZE &&
	    children.size() == 2) {
		// The working table overlaps both phases, but the consumer starts after the producer drains.
		const auto &consumer = children[1];
		const auto consumer_resident = consumer.GetRequiredPeakMemory() - consumer.reclaimable_memory_bytes;
		const auto separate = MinValue(children[0].released_on_drain_bytes, consumer_resident);
		child_memory -= separate;
		child_resident_memory -= separate;
	}
	auto own_resident_memory = input.can_spill ? input.fixed_memory_bytes : memory;
	auto own_reclaimable = memory - own_resident_memory;
	auto own_retained = memory;
	auto child_retained = child_memory;
	if (AddCost(child_memory, memory) > resources.memory_limit_bytes) {
		auto resident_floor = AddCost(child_resident_memory, own_resident_memory);
		if (resources.memory_limit_bytes <= resident_floor) {
			RejectCost(result, CostRejection::MEMORY);
			return result;
		}
		// Subtract from the budget, not from a potentially much larger estimate.
		own_retained = MaxValue(own_resident_memory, MaxValue(0.0, resources.memory_limit_bytes - child_memory));
		own_retained = MinValue(memory, own_retained);
		child_retained =
		    MaxValue(child_resident_memory, MinValue(child_memory, resources.memory_limit_bytes - own_retained));
		// Retain the existing full-pass charge when this operator starts spilling.
		auto spillable = AddCost(own_retained < memory ? own_reclaimable : 0, child_memory - child_retained);
		read_bytes = AddCost(read_bytes, spillable);
		write_bytes = AddCost(write_bytes, spillable);
		result.spill_bytes = AddCost(result.spill_bytes, MultiplyCost(MultiplyCost(2, spillable), input.executions));
		startup_bytes = AddCost(startup_bytes, MultiplyCost(2, spillable));
	}
	result.peak_memory_bytes = MinValue(resources.memory_limit_bytes, AddCost(child_retained, own_retained));
	result.reclaimable_memory_bytes =
	    MinValue(result.peak_memory_bytes,
	             AddCost(MaxValue(0.0, child_retained - child_resident_memory),
	                     input.can_spill_while_scanning ? MaxValue(0.0, own_retained - own_resident_memory) : 0));
	if (input.operation == CostOperation::HASH_AGGREGATE && input.aggregate_memory_bytes &&
	    input.can_spill_while_scanning) {
		// The single-scan radix source destroys its finished partitions, including the last active one.
		result.released_on_drain_bytes = own_resident_memory;
	} else if (children.size() == 1 &&
	           (input.operation == CostOperation::PASS_THROUGH || input.operation == CostOperation::PROJECTION ||
	            input.operation == CostOperation::VECTOR_PROJECTION)) {
		result.released_on_drain_bytes = children[0].released_on_drain_bytes;
	}
	result.released_on_drain_bytes =
	    MinValue(result.released_on_drain_bytes, result.peak_memory_bytes - result.reclaimable_memory_bytes);
	if (has_conditional_memory) {
		// PipelineTask releases local projection buffers before a blocking sink is finalized.
		switch (input.operation) {
		case CostOperation::UNGROUPED_AGGREGATE:
		case CostOperation::HASH_AGGREGATE:
		case CostOperation::PERFECT_HASH_AGGREGATE:
		case CostOperation::PARTITIONED_AGGREGATE:
		case CostOperation::ASOF_LOOP_JOIN:
		case CostOperation::ASOF_JOIN:
		case CostOperation::IE_JOIN:
		case CostOperation::RECURSIVE_UNION:
		case CostOperation::RECURSIVE_UNION_ALL:
		case CostOperation::SORT:
		case CostOperation::TOP_N:
			conditional.output_pipeline_bytes = conditional.retained_bytes;
			break;
		default:
			break;
		}
		if (input.projection_memory_bytes) {
			conditional.output_pipeline_bytes =
			    AddCost(conditional.output_pipeline_bytes, *input.projection_memory_bytes);
			conditional.conditional_peak_bytes =
			    MaxValue(conditional.conditional_peak_bytes, conditional.output_pipeline_bytes);
		}
		conditional.required_peak_bytes = result.peak_memory_bytes;
		result.deferred_memory = conditional;
		result.peak_memory_bytes = AddCost(result.peak_memory_bytes, conditional.conditional_peak_bytes);
	}
	if (result.memory_check_deferred) {
		// Compare both components before saturation. Conditional storage can still fit a hard limit.
		const auto limit = resources.memory_limit_bytes;
		result.deferred_admission |=
		    !result.deferred_memory || (input.memory_check_deferred && input.operation != CostOperation::CTE) ||
		    result.peak_memory_bytes > limit ||
		    conditional.required_peak_bytes > MaxValue(0.0, limit - conditional.conditional_peak_bytes) ||
		    conditional.conditional_peak_bytes > MaxValue(0.0, limit - conditional.required_peak_bytes);
	}
	cpu = MultiplyCost(cpu, input.executions);
	read_bytes = MultiplyCost(read_bytes, input.executions);
	write_bytes = MultiplyCost(write_bytes, input.executions);
	startup_cpu = MultiplyCost(startup_cpu, input.executions);
	startup_bytes = MultiplyCost(startup_bytes, input.executions);
	result.cpu_work = AddCost(result.cpu_work, cpu);
	result.read_bytes = AddCost(result.read_bytes, read_bytes);
	result.write_bytes = AddCost(result.write_bytes, write_bytes);
	// One work unit per CPU operation and per 4 KiB of data movement; not a latency calibration.
	const double bytes_per_unit = 4096;
	auto byte_cost = AddCost(read_bytes, write_bytes) / bytes_per_unit;
	result.total = AddCost(result.child_cost, AddCost(cpu / double(input.threads), byte_cost));
	if (input.recursive_using_key || input.operation == CostOperation::SORT ||
	    input.operation == CostOperation::TOP_N || input.operation == CostOperation::MATERIALIZE ||
	    ((input.operation == CostOperation::SAMPLE || input.operation == CostOperation::SAMPLE_SCAN) &&
	     input.sample_blocking)) {
		result.startup = result.total;
	} else {
		result.startup = MinValue(result.total, AddCost(child_startup, AddCost(startup_cpu / double(input.threads),
		                                                                       startup_bytes / bytes_per_unit)));
	}
	return result;
}

} // namespace duckdb
