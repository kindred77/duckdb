#include "duckdb/optimizer/cbo/operators/pipeline_cost.hpp"
#include "source_statistics.hpp"
#include "duckdb/execution/operator/aggregate/physical_limited_distinct.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"

namespace duckdb {
namespace cbo {
optional_idx PhysicalDistinctLimit(const LogicalLimit &limit) {
	return NativeLimitedDistinctPlan::GetLimit(limit);
}

namespace {
// UNION ALL connects child pipelines without combining their chunks.
static void AddUnionBatch(CostRelation &output, const CostRelation &input, idx_t index) {
	auto batch = input.batch_rows;
	if (input.has_unknown_rows || input.local_rows <= 0) {
		batch = STANDARD_VECTOR_SIZE;
	} else if (input.local_rows < double(batch)) {
		batch = idx_t(std::ceil(input.local_rows));
	} else if (std::fmod(input.local_rows, double(batch)) != 0) {
		batch = STANDARD_VECTOR_SIZE;
	}
	output.batch_rows = !index || output.batch_rows == batch ? batch : STANDARD_VECTOR_SIZE;
}

// CrossProductExecutor repeats the larger chunk for each row of the smaller one.
static idx_t CrossProductBatch(double rows, idx_t batch, double offset, double right, bool cache) {
	const auto left = MinValue(rows, double(batch));
	const auto width = MaxValue(left, right);
	// A short first or last chunk can change the repeated width within this pipeline.
	if (left > right && rows + offset > double(batch) && (offset || std::fmod(rows, double(batch)) != 0)) {
		return STANDARD_VECTOR_SIZE;
	}
	const auto size = idx_t(std::ceil(width));
	// The cache appends whole chunks and flushes before the next chunk would overflow.
	if (cache && size && size <= CachingPhysicalOperator::CACHE_THRESHOLD) {
		return (STANDARD_VECTOR_SIZE / size) * size;
	}
	return size;
}

static void AppendCrossProductBatches(CostPipelineLayout &layout, double rows, idx_t batch, double offset, double right,
                                      double limit, bool continuation, bool cache, bool may_stop_early) {
	cache = cache && !may_stop_early;
	const auto first = offset ? MinValue(rows, double(batch) - offset) : 0;
	const auto tail = std::fmod(rows - first, double(batch));
	const auto complete = rows - first - tail;
	auto emit = [&](double count, idx_t width) {
		if (count > 0 && layout.Rows() < limit) {
			layout.Append(MinValue(count, limit - layout.Rows()), width, 0, continuation, may_stop_early);
			continuation = true;
		}
	};
	const bool packed = right > STANDARD_VECTOR_SIZE;
	if (std::floor(rows) != rows || std::floor(right) != right || (!packed && right >= double(batch))) {
		emit(rows * right, packed ? STANDARD_VECTOR_SIZE : CrossProductBatch(rows, batch, offset, right, cache));
		return;
	}
	const auto remainder = packed ? std::fmod(right, double(STANDARD_VECTOR_SIZE)) : right;
	auto append = [&](double count, double width) {
		if (count <= 0 || layout.Rows() >= limit) {
			return;
		}
		if (packed) {
			if (width == STANDARD_VECTOR_SIZE || !remainder) {
				emit(count * right, STANDARD_VECTOR_SIZE);
				return;
			}
			if (count > width) {
				// Each short probe chunk starts a fresh scan of the same packed build input.
				const auto size = CrossProductBatch(width, batch, 0, remainder, cache);
				layout.Append(MinValue(count * right, limit - layout.Rows()), size, 0, continuation, may_stop_early,
				              {width * (right - remainder), width * remainder});
				continuation = true;
				return;
			}
			emit(count * (right - remainder), STANDARD_VECTOR_SIZE);
		}
		emit(count * remainder, CrossProductBatch(width, batch, 0, remainder, cache));
	};
	append(first, first);
	append(complete, double(batch));
	append(tail, tail);
}

struct PipelineProgress {
	CostPipelineLayout layout;
	idx_t child = 0;
	idx_t run = 0;
	double skip = 0;
};

struct CrossProductInput {
	double rows;
	bool cache;
};

static void AppendCrossProductRun(CostPipelineLayout &layout, double rows, idx_t batch, double offset,
                                  CostPipelineLayout::Cycle cycle, CrossProductInput build, double limit,
                                  bool continuation, bool may_stop_early) {
	auto append = [&](double count, idx_t width, double skip) {
		if (count > 0 && layout.Rows() < limit) {
			AppendCrossProductBatches(layout, count, width, skip, build.rows, limit, continuation, build.cache,
			                          may_stop_early);
			continuation = true;
		}
	};
	if (!cycle.full_rows) {
		append(rows, batch, offset);
		return;
	}
	const auto right = build.rows;
	const auto probe = MinValue(cycle.tail_rows, double(batch));
	const bool uniform = std::fmod(cycle.tail_rows, probe) == 0;
	const bool cache = build.cache && !may_stop_early;
	auto complete = [&](double count, double prefix, double repetitions) {
		if (!count || layout.Rows() >= limit) {
			return;
		}
		const auto rows_out = MinValue(count * right, limit - layout.Rows());
		if (right <= STANDARD_VECTOR_SIZE && std::floor(right) == right && (right >= probe || uniform)) {
			const auto width = CrossProductBatch(probe, batch, 0, right, cache);
			layout.Append(rows_out, width, 0, continuation, may_stop_early,
			              {cycle.full_rows * right, cycle.tail_rows * right, prefix * right, repetitions});
		} else if (right > STANDARD_VECTOR_SIZE && std::floor(right) == right && uniform && repetitions == 1) {
			const auto remainder = std::fmod(right, double(STANDARD_VECTOR_SIZE));
			if (!remainder || probe == STANDARD_VECTOR_SIZE) {
				layout.Append(rows_out, STANDARD_VECTOR_SIZE, 0, continuation, may_stop_early);
			} else {
				// Each short probe restarts the packed build after the full-width prefix.
				const auto width = CrossProductBatch(probe, batch, 0, remainder, cache);
				layout.Append(rows_out, width, 0, continuation, may_stop_early,
				              {probe * (right - remainder), probe * remainder, (prefix + cycle.full_rows) * right,
				               cycle.tail_rows / probe});
			}
		} else {
			// More nesting or unequal probe tails require additional widths within each scan.
			append(count, STANDARD_VECTOR_SIZE, 0);
			return;
		}
		continuation = true;
	};
	// Only boundary scans can have shortened chunks. Keep the intervening scans compressed.
	auto scan = [&](double start, double count) {
		const auto full = MinValue(count, MaxValue(0.0, cycle.full_rows - start));
		append(full, STANDARD_VECTOR_SIZE, std::fmod(start, double(STANDARD_VECTOR_SIZE)));
		const auto tail_offset = MaxValue(0.0, start - cycle.full_rows);
		append(count - full, batch, std::fmod(tail_offset, double(batch)));
	};
	auto slice = [&](double start, double count) {
		const auto prefix = MinValue(count, MaxValue(0.0, cycle.prefix_rows - start));
		append(prefix, STANDARD_VECTOR_SIZE, std::fmod(start, double(STANDARD_VECTOR_SIZE)));
		count -= prefix;
		const auto in_scan = std::fmod(MaxValue(0.0, start - cycle.prefix_rows), cycle.ScanRows());
		if (in_scan) {
			const auto first = MinValue(count, cycle.ScanRows() - in_scan);
			scan(in_scan, first);
			count -= first;
		}
		const auto tail = std::fmod(count, cycle.ScanRows());
		complete(count - tail, 0, 1);
		scan(0, tail);
	};
	if (offset) {
		const auto first = MinValue(rows, cycle.Rows() - offset);
		slice(offset, first);
		rows -= first;
	}
	const auto tail = std::fmod(rows, cycle.Rows());
	complete(rows - tail, cycle.prefix_rows, cycle.repetitions);
	slice(0, tail);
}

static void PreparePipelines(CostInput &cost, double offset, NativeCandidateWork &work,
                             unique_ptr<PipelineProgress> &progress, optional<CrossProductInput> cross = nullopt,
                             bool uncached = false) {
	auto &output = uncached ? cost.output.uncached_pipelines : cost.output.pipelines;
	if (output || !cost.output.local_rows || cost.output.has_unknown_rows) {
		return;
	}
	if (!progress) {
		progress = make_uniq<PipelineProgress>();
		progress->skip = offset;
	}
	auto &cursor = *progress;
	auto &layout = cursor.layout;
	// A cross product streams the left pipelines and scans its packed right input for each left chunk.
	const auto inputs = cross ? idx_t(1) : cost.inputs.size();
	for (auto &i = cursor.child; i < inputs && layout.Rows() < cost.output.local_rows; i++) {
		const auto &input = cost.inputs[i];
		const auto &pipelines = uncached && input.uncached_pipelines ? input.uncached_pipelines : input.pipelines;
		const auto count = pipelines ? pipelines->Runs().size() : 1;
		for (auto &j = cursor.run; j < count && layout.Rows() < cost.output.local_rows; j++) {
			work.Step();
			auto rows = input.local_rows;
			auto batch = input.batch_rows;
			CostPipelineLayout::Cycle cycle {};
			double first_offset = 0;
			bool continuation = false;
			bool may_stop_early = cost.operation == CostOperation::LIMIT;
			if (pipelines) {
				const auto &entries = pipelines->Runs();
				rows = entries[j].end_rows - (j ? entries[j - 1].end_rows : 0);
				batch = entries[j].batch_rows;
				cycle = entries[j].cycle;
				first_offset = entries[j].first_offset;
				continuation = entries[j].first_run != j;
				may_stop_early |= entries[j].may_stop_early;
			}
			if (cross) {
				AppendCrossProductRun(layout, rows, batch, first_offset, cycle, *cross, cost.output.local_rows,
				                      continuation, may_stop_early);
				continue;
			}
			const auto skipped = MinValue(cursor.skip, rows);
			cursor.skip -= skipped;
			if (skipped > 0) {
				first_offset = std::fmod(first_offset + skipped, cycle.full_rows ? cycle.Rows() : double(batch));
			}
			layout.Append(MinValue(rows - skipped, cost.output.local_rows - layout.Rows()), batch, first_offset,
			              continuation, may_stop_early, cycle);
		}
		cursor.run = 0;
	}
	if (layout.Rows() == cost.output.local_rows) {
		output = make_shared_ptr<CostPipelineLayout>(std::move(layout));
	}
}

class LimitTask final : public CostPreparationTask {
public:
	bool Apply(const SelectedCostInputs &inputs, CostInput &cost) override {
		auto &input = cost.inputs[0];
		// Pipeline::CanStopSourceEarly disables caching along the streaming path.
		if (input.uncached_pipelines) {
			input.pipelines = std::move(input.uncached_pipelines);
			if (input.pipelines->Runs().size() == 1 && !input.pipelines->Runs().front().cycle.full_rows) {
				input.batch_rows = input.pipelines->Runs().front().batch_rows;
			}
		}
		cost.output.batch_rows = input.batch_rows;
		if (inputs.sources.native_threads == 1) {
			const auto &offset = inputs.logical.Cast<LogicalLimit>().offset_val;
			if (offset.Type() == LimitNodeType::CONSTANT_VALUE || offset.Type() == LimitNodeType::UNSET) {
				const auto skip = offset.Type() == LimitNodeType::UNSET ? 0 : double(offset.GetConstantValue());
				// Even an aligned limit changes caching for later operators in this pipeline.
				PreparePipelines(cost, skip, inputs.work, pipelines);
			}
		} else if (cost.output.global_rows == input.local_rows) {
			cost.output.uncached_pipelines = input.uncached_pipelines;
			cost.output.pipelines = input.pipelines;
		}

		return true;
	}

private:
	unique_ptr<PipelineProgress> pipelines;
};
class UnionTask final : public CostPreparationTask {
public:
	bool Apply(const SelectedCostInputs &inputs, CostInput &cost) override {
		for (; next < cost.inputs.size(); ++next) {
			inputs.work.Step();
			AddUnionBatch(cost.output, cost.inputs[next], next);
			has_uncached |= bool(cost.inputs[next].uncached_pipelines);
		}
		if (inputs.sources.native_threads == 1) {
			PreparePipelines(cost, 0, inputs.work, pipelines);
			if (has_uncached) {
				PreparePipelines(cost, 0, inputs.work, uncached, nullopt, true);
			}
		}
		return true;
	}

private:
	idx_t next = 0;
	unique_ptr<PipelineProgress> pipelines;
	unique_ptr<PipelineProgress> uncached;
	bool has_uncached = false;
};
class CrossProductTask final : public CostPreparationTask {
public:
	bool Apply(const SelectedCostInputs &inputs, CostInput &cost) override {
		PrepareCrossProduct(cost, inputs);
		return true;
	}

private:
	unique_ptr<PipelineProgress> pipelines;
	unique_ptr<PipelineProgress> uncached;
	idx_t cache_column = 0;
	bool cache_supported = true;
	void PrepareCrossProduct(CostInput &cost, const SelectedCostInputs &inputs) {
		auto &work = inputs.work;
		const auto cache_operators = Settings::Get<EnableCachingOperatorsSetting>(inputs.context);
		const auto &left = cost.inputs[0];
		const auto &right = cost.inputs[1];
		if (left.has_unknown_rows || right.has_unknown_rows || left.local_rows <= 0 || right.local_rows <= 0) {
			return;
		}
		if (inputs.sources.native_threads != 1) {
			const auto width = MaxValue(left.local_rows, right.local_rows);
			if (left.local_rows <= double(left.batch_rows) && right.local_rows <= double(right.batch_rows) &&
			    width > CachingPhysicalOperator::CACHE_THRESHOLD) {
				cost.output.batch_rows = idx_t(std::ceil(width));
			}
			return;
		}
		const bool uneven =
		    left.local_rows > double(left.batch_rows) && std::fmod(left.local_rows, double(left.batch_rows)) != 0;
		const auto build_tail = std::fmod(right.local_rows, double(STANDARD_VECTOR_SIZE));
		const bool small =
		    build_tail > 0 && build_tail <= CachingPhysicalOperator::CACHE_THRESHOLD &&
		    (left.pipelines || uneven ||
		     MinValue(left.local_rows, double(left.batch_rows)) <= CachingPhysicalOperator::CACHE_THRESHOLD);
		if (small && cache_operators && cache_supported) {
			// PhysicalCrossProduct checks its complete output before a parent projection can drop columns.
			const auto &types = inputs.logical.types;
			for (auto &i = cache_column; i < types.size(); i++) {
				work.Step();
				if (!CachingPhysicalOperator::CanCacheType(types[i])) {
					cache_supported = false;
					break;
				}
			}
		}
		const bool cache = cache_operators && cache_supported;
		if (left.pipelines || uneven || right.local_rows > STANDARD_VECTOR_SIZE) {
			PreparePipelines(cost, 0, work, pipelines, CrossProductInput {right.local_rows, cache});
		} else {
			cost.output.batch_rows = CrossProductBatch(left.local_rows, left.batch_rows, 0, right.local_rows, cache);
		}
		if ((small && cache) || left.uncached_pipelines) {
			PreparePipelines(cost, 0, work, uncached, CrossProductInput {right.local_rows, false}, true);
		}
	}
};
template <class TASK>
class PipelinePricing final : public CostProgram {
public:
	explicit PipelinePricing(idx_t nodes) : nodes(nodes) {
	}
	double ExpressionWork(const CostInput &input) const override {
		return MinValue(std::numeric_limits<double>::max(), double(nodes) * input.inputs.at(0).local_rows);
	}
	unique_ptr<CostPreparationTask> Start() const override {
		return make_uniq<TASK>();
	}

private:
	const idx_t nodes;
};
} // namespace
shared_ptr<const CostProgram> LimitCost(const NativeScalarProperties &scalar) {
	return make_shared_ptr<const PipelinePricing<LimitTask>>(scalar.node_count);
}
shared_ptr<const CostProgram> CrossProductCost(const NativeScalarProperties &scalar) {
	return make_shared_ptr<const PipelinePricing<CrossProductTask>>(scalar.node_count);
}
shared_ptr<const CostProgram> UnionCost(const NativeScalarProperties &scalar) {
	return make_shared_ptr<const PipelinePricing<UnionTask>>(scalar.node_count);
}
} // namespace cbo
} // namespace duckdb
