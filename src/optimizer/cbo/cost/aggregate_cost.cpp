#include "duckdb/optimizer/cbo/cost/aggregate_cost.hpp"
#include "duckdb/execution/perfect_hash_group.hpp"
#include "duckdb/optimizer/cbo/operators/physical_blocking.hpp"
#include "duckdb/optimizer/grouping_sets_optimizer.hpp"
#include "../metadata/cost_metadata.hpp"
#include "duckdb/optimizer/cbo/base/native_type_width.hpp"
#include "duckdb/optimizer/cbo/base/native_scalar_walk.hpp"
#include "duckdb/optimizer/cbo/engine/selection_catalog.hpp"
#include "duckdb/optimizer/projection_batch.hpp"
#include "duckdb/optimizer/aggregate_function_rewriter.hpp"
#include "duckdb/optimizer/cse_optimizer.hpp"
#include "duckdb/optimizer/runtime_filter_cast.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_helper.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_extractor.hpp"
#include "duckdb/function/aggregate/update_cost.hpp"
#include "duckdb/function/scalar/projection_cost.hpp"
#include "duckdb/function/scalar/string_cost.hpp"
#include "duckdb/execution/operator/aggregate/physical_limited_distinct.hpp"
#include "duckdb/execution/aggregate_plan.hpp"
#include "duckdb/execution/radix_ht_memory.hpp"
#include "duckdb/execution/radix_partitioned_hashtable.hpp"
#include "duckdb/execution/aggregate_state_spilling.hpp"
#include "duckdb/execution/aggregate_hashtable.hpp"
#include "duckdb/execution/base_aggregate_hashtable.hpp"
#include "duckdb/common/clustered_aggregate.hpp"
#include "duckdb/execution/ht_entry.hpp"
#include "duckdb/execution/operator/aggregate/distinct_aggregate_data.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/statistics/string_stats.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/main/client_context.hpp"

namespace duckdb {
namespace cbo {
static CostBatchWork UniformClusterBatches(double rows, idx_t width, double offset = 0) {
	constexpr double sample = ClusteredAggr::SAMPLE_SIZE;
	if (width < sample) {
		return {};
	}
	const auto first = MinValue(rows, double(width) - offset);
	const auto remaining = rows - first;
	const auto tail = std::fmod(remaining, width);
	const auto full = std::floor(remaining / width);
	return {(first >= sample ? first : 0) + full * width + (tail >= sample ? tail : 0),
	        (first >= sample) + full + (tail >= sample)};
}

// Only the first and last repetitions can be clipped by a streaming limit.
template <class FUNC>
static void VisitBatchPeriods(double offset, double rows, double period, FUNC visit) {
	if (offset > 0) {
		const auto first = MinValue(rows, period - offset);
		visit(offset, first, 1.0);
		rows -= first;
	}
	const auto whole = std::floor(rows / period);
	if (whole > 0) {
		visit(0, period, whole);
	}
	const auto tail = std::fmod(rows, period);
	if (tail > 0) {
		visit(0, tail, 1.0);
	}
}

CostBatchWork ClusteredBatchWork(const CostPipelineLayout::BatchRun &run, double rows) {
	const auto &cycle = run.cycle;
	if (!cycle.full_rows) {
		return UniformClusterBatches(rows, run.batch_rows, run.first_offset);
	}
	CostBatchWork result {};
	auto add = [&](double offset, double count, idx_t width, double copies) {
		const auto batches = UniformClusterBatches(count, width, std::fmod(offset, double(width)));
		result.rows += copies * batches.rows;
		result.chunks += copies * batches.chunks;
	};
	VisitBatchPeriods(run.first_offset, rows, cycle.Rows(), [&](double start, double count, double periods) {
		const auto prefix = MinValue(count, MaxValue(0.0, cycle.prefix_rows - start));
		add(start, prefix, STANDARD_VECTOR_SIZE, periods);
		const auto offset = MaxValue(0.0, start - cycle.prefix_rows);
		VisitBatchPeriods(std::fmod(offset, cycle.ScanRows()), count - prefix, cycle.ScanRows(),
		                  [&](double pos, double length, double scans) {
			                  const auto full = MinValue(length, MaxValue(0.0, cycle.full_rows - pos));
			                  add(pos, full, STANDARD_VECTOR_SIZE, scans * periods);
			                  add(MaxValue(0.0, pos - cycle.full_rows), length - full, run.batch_rows, scans * periods);
		                  });
	});
	return result;
}

namespace {
struct AggregateEstimator {
	explicit AggregateEstimator(CostMetadata &metadata)
	    : metadata(metadata), context(metadata.context), memo(metadata.memo), sources(metadata.sources),
	      native_threads(sources.native_threads), statistics_enabled(sources.statistics_enabled),
	      force_external(metadata.force_external) {
	}
	CostMetadata &metadata;
	ClientContext &context;
	const Memo &memo;
	SourceStatistics &sources;
	const idx_t native_threads;
	const bool statistics_enabled;
	const bool force_external;
	double AggregateHashBytes(double rows) {
		if (rows >= double(uint64_t(1) << 62)) {
			return std::numeric_limits<double>::max();
		}
		return double(GroupedAggregateHashTable::GetCapacityForCount(NativeCandidateEstimatedRows(rows))) *
		       double(sizeof(ht_entry_t));
	}

	static void AddAggregateUpdates(CostAggregateStateWork &work, const BoundAggregateFunction &function, double rows,
	                                CostOperation operation) {
		work.update_rows = NativeCandidateAdd(work.update_rows, rows);
		if (operation != CostOperation::UNGROUPED_AGGREGATE && operation != CostOperation::PARTITIONED_AGGREGATE) {
			return;
		}
		if (!function.HasStateClusterUpdateCallback()) {
			work.state_pointer_writes = NativeCandidateAdd(work.state_pointer_writes, rows);
		} else if (function.GetProperties().GetBooleanProperty(INTEGER_ACCUMULATION_PROPERTY)) {
			work.integer_accumulation_rows = NativeCandidateAdd(work.integer_accumulation_rows, rows);
		}
	}

	struct SinkCopyProgress : cbo::PartitionReadProgress {
		Memo::SlotMappingProgress mapping;
		optional_idx position;
		idx_t nonempty = 0;
		idx_t workers = 0;
		double rows = 0;
		map<hugeint_t, int32_t> endpoints;
		optional<map<hugeint_t, int32_t>::const_iterator> point;
		hugeint_t previous;
		int32_t active = 0;
		double covered = 0;
		double copies = 0;
	};

	optional<double> EstimateSinkStateCopies(GroupExpressionId expression, const Expression &key,
	                                         const CostContext &input, NativeCandidateWork &work,
	                                         SinkCopyProgress &cursor) {
		const auto &source = input.properties.partition_source;
		const auto &type = key.GetReturnType();
		if (!source.source.IsValid() || key.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
		    !type.IsIntegral() || type.InternalType() == PhysicalType::INT128 ||
		    type.InternalType() == PhysicalType::UINT128 || input.input.output.has_unknown_rows) {
			return {};
		}
		if (!cursor.position.IsValid()) {
			const auto &ref = key.Cast<BoundColumnRefExpression>();
			const auto &bindings = memo.GetOperatorSnapshot(expression).GetChildOutputBindings()[0];
			auto binding = std::find(bindings.begin(), bindings.end(), ref.Binding());
			if (ref.Depth() || binding == bindings.end()) {
				return {};
			}
			const auto child = memo.GetChildGroups(expression)[0];
			const auto slot = memo.GetSlotMapping(
			                          child, input.key->group, [&]() { work.Step(); }, cursor.mapping)
			                      .GetTarget(idx_t(binding - bindings.begin()));
			cursor.position = source.columns[slot];
			if (!cursor.position.IsValid()) {
				return {};
			}
		}
		const auto position = cursor.position;
		auto &get =
		    memo.GetOperatorSnapshot(GroupExpressionId(source.source.GetIndex())).GetOperator().Cast<LogicalGet>();
		if (!cursor.workers) {
			cursor.workers = sources.NativeRowGroupWorkers(get);
			if (cursor.workers < 2) {
				return {};
			}
		}
		const auto column =
		    get.projection_ids.empty() ? ProjectionIndex(position.GetIndex()) : get.projection_ids[position.GetIndex()];
		if (!sources.ReadPartitionStatistics(get, column, work, cursor, [&]() { metadata.GetVersion(); })) {
			return {};
		}
		auto &endpoints = cursor.endpoints;
		for (; cursor.range < cursor.ranges->size(); cursor.range++) {
			work.Step();
			const auto &range = (*cursor.ranges)[cursor.range];
			if (!range.count) {
				continue;
			}
			const auto &stats = range.statistics;
			if (range.count_type != CountType::COUNT_EXACT || !range.min_max_exact || !stats || stats->CanHaveNull() ||
			    !NumericStats::HasMinMax(*stats)) {
				return {};
			}
			const auto lower = NumericStats::Min(*stats).GetValue<hugeint_t>();
			const auto upper = NumericStats::Max(*stats).GetValue<hugeint_t>();
			endpoints[lower]++;
			endpoints[upper + 1]--;
			cursor.nonempty++;
			cursor.rows += double(range.count);
		}
		if (cursor.nonempty < 2 || cursor.rows != input.input.output.local_rows) {
			return {};
		}
		// Weight each key interval by the number of workers that could see it.
		if (!cursor.point) {
			cursor.point = endpoints.cbegin();
			cursor.previous = endpoints.begin()->first;
		}
		for (auto &it = *cursor.point; it != endpoints.cend(); ++it) {
			work.Step();
			if (cursor.active > 0) {
				const auto width = Hugeint::Cast<double>(it->first - cursor.previous);
				cursor.covered += width;
				cursor.copies += width * double(MinValue(idx_t(cursor.active), cursor.workers));
			}
			cursor.previous = it->first;
			cursor.active += it->second;
		}
		return cursor.covered > 0 ? optional<double>(cursor.copies / cursor.covered) : nullopt;
	}

	struct DistinctReplayProgress {
		unique_ptr<LogicalAggregate> grouping;
		CostRelation replay;
		double qualifying_rows = 0;
		bool estimated = false;
		idx_t width = 0;
		NativeTypeWidthWalk walk;
	};

	struct HashGroupingProgress {
		GroupingSet::const_iterator key;
		vector<LogicalType> types;
		vector<ProjectionIndex> keys;
		shared_ptr<TupleDataLayout> layout;
		bool regular_done = false;
		unique_ptr<DistinctAggregateData> data;
		unordered_set<idx_t> priced;
		idx_t replay_index = 0;
		optional<DistinctReplayProgress> replay;
		idx_t table = 0;
		bool table_started = false;
	};

	struct ClusterProgress {
		idx_t run = 0;
		CostBatchWork batches {};
	};

	struct AggregateHashProgress {
		ClusterProgress cluster;
		double heap_bytes_per_group = 0;
		double heap_comparisons = 0;
		idx_t binary_heaps = 0;

		void AddHeap(const BoundAggregateExpression &bound, double input_width) {
			const auto entry = bound.Function().GetProperties().GetProperty(BINARY_HEAP_ENTRY_BYTES_PROPERTY);
			if (!entry || bound.IsDistinct() || bound.GetChildren().size() != 3 ||
			    bound.GetChildren()[2]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
				return;
			}
			const auto &limit = bound.GetChildren()[2]->Cast<BoundConstantExpression>().GetValue();
			if (limit.IsNull() || limit.type() != LogicalType::BIGINT || limit.GetValue<int64_t>() <= 0) {
				return;
			}
			const auto n = double(limit.GetValue<int64_t>());
			// Include encoded key and argument storage in addition to the generic heap slots.
			const auto bytes = double(entry->GetValue<uint64_t>()) + input_width;
			heap_bytes_per_group = NativeCandidateAdd(heap_bytes_per_group, n * bytes);
			heap_comparisons += std::log2(n + 1);
			binary_heaps++;
		}

		TupleDataValidityType group_validity = TupleDataValidityType::CAN_HAVE_NULL_VALUES;
		vector<idx_t> state_sizes;
		vector<AggregateObject> objects;
		bool has_filters = false;
		idx_t clustered_count = 0;
		bool has_non_distinct = false;
		bool has_distinct = false;
		GroupingSet all;
		vector<unique_ptr<Expression>> expressions;
		vector<unique_ptr<Expression>> filters;
		unique_ptr<Expression> copy;
		idx_t child = 0;
		idx_t filter = 0;
		idx_t next_reference = 0;
		unique_ptr<DistinctAggregateCollectionInfo> info;
		optional<CostInput> cost;
		double empty_state_bytes = 0;
		bool awaiting_first_output = false;
		idx_t set_index = 0;
		optional<HashGroupingProgress> grouping;
		optional<AggregateStateMemoryInfo> state;
		unique_ptr<SinkCopyProgress> sink;

		void PrepareBindings(LogicalAggregate &aggregate, NativeCandidateWork &work) {
			D_ASSERT(state_sizes.size() == aggregate.expressions.size());
			while (objects.size() < aggregate.expressions.size()) {
				work.Step();
				const auto index = objects.size();
				auto &bound = aggregate.expressions[index]->Cast<BoundAggregateExpression>();
				objects.push_back(MakeAggregateObject(bound, state_sizes[index]));
				has_filters |= bool(bound.GetFilter());
				has_non_distinct |= !bound.IsDistinct();
			}
			if (aggregate.grouping_sets.empty()) {
				while (all.size() < aggregate.groups.size()) {
					work.Step();
					all.insert(ProjectionIndex(all.size()));
				}
			}
			if (!has_distinct) {
				return;
			}
			while (expressions.size() < aggregate.expressions.size()) {
				if (!copy) {
					work.Step();
					copy = aggregate.expressions[expressions.size()]->Copy();
				}
				auto &aggr = copy->Cast<BoundAggregateExpression>();
				if (aggr.IsDistinct()) {
					// Native extraction gives each DISTINCT argument its own projected column.
					auto &arguments = aggr.GetChildrenMutable();
					for (; child < arguments.size(); child++) {
						work.Step();
						auto &argument = arguments[child];
						argument = make_uniq<BoundReferenceExpression>(argument->GetReturnType(), next_reference++);
					}
					if (aggr.GetFilter()) {
						auto &predicate = aggr.GetFilterMutable();
						for (; filter < filters.size(); filter++) {
							work.Step();
							if (!predicate->IsVolatile() && Expression::Equals(*filters[filter], *predicate)) {
								break;
							}
						}
						if (filter == filters.size()) {
							filters.push_back(predicate->Copy());
						}
						predicate = make_uniq<BoundReferenceExpression>(predicate->GetReturnType(), filter);
						next_reference++;
					}
				}
				expressions.push_back(std::move(copy));
				child = filter = 0;
			}
			info = DistinctAggregateCollectionInfo::Create(expressions);
		}
	};

	static CostBatchWork ClusterBatches(const CostRelation &input, NativeCandidateWork &work, ClusterProgress &cursor) {
		if (!input.pipelines) {
			return UniformClusterBatches(input.local_rows, input.batch_rows);
		}
		const auto &runs = input.pipelines->Runs();
		for (auto &i = cursor.run; i < runs.size(); ++i) {
			work.Step();
			const auto &run = runs[i];
			const auto rows = run.end_rows - (i ? runs[i - 1].end_rows : 0);
			const auto batches = ClusteredBatchWork(run, rows);
			cursor.batches.rows += batches.rows;
			cursor.batches.chunks += batches.chunks;
		}
		return cursor.batches;
	}

	static bool PricePermutation(idx_t clustered_count, double groups) {
		return BaseAggregateHashTable::CanCluster(clustered_count) && groups < ClusteredAggr::MAX_HOTKEYS / 2;
	}

	idx_t BindGroupingUpdates(GroupingSetBindings &binding, vector<AggregateObject> &objects, idx_t removed,
	                          optional_ptr<const DistinctAggregateCollectionInfo> distinct_info,
	                          NativeCandidateWork &work) const {
		binding.Apply(objects);
		auto clustered = BaseAggregateHashTable::CountAggregatesClustered(objects);
		if (!BaseAggregateHashTable::CanCluster(clustered)) {
			return clustered;
		}
		if (distinct_info && metadata.distinct_rewrite_enabled) {
			for (auto index : distinct_info->indices) {
				work.budget.RecordMandatoryWork();
				auto &object = objects[index];
				if (!object.filter && object.function.HasStateClusterUpdateCallback()) {
					removed++;
				}
			}
		}
		if (BaseAggregateHashTable::CanCluster(clustered - removed)) {
			return clustered;
		}
		// Freeze the same callbacks for execution and layout pricing.
		auto &states = binding.states;
		// Direct states arrive in expression order. Appended overrides need no lookup.
		const auto direct_count = states.size();
		idx_t next = 0;
		for (idx_t i = 0; i < objects.size(); i++) {
			work.budget.RecordMandatoryWork();
			auto &object = objects[i];
			if (object.IsDistinct() || object.filter || !CanSeparateUpdates(object.function)) {
				continue;
			}
			object.function.SetStateClusterUpdateCallback(nullptr);
			clustered--;
			auto state = make_shared_ptr<AggregateObject>(object);
			while (next < direct_count && states[next].first < i) {
				next++;
			}
			if (next < direct_count && states[next].first == i) {
				states[next].second = std::move(state);
			} else {
				states.emplace_back(i, std::move(state));
			}
		}
		return clustered;
	}

	void PrepareAggregateHashState(LogicalAggregate &aggregate, const SearchEnvironment &environment,
	                               NativeCandidateWork &work, CostInput &output, AggregateHashProgress &cursor,
	                               optional_ptr<vector<GroupingSetBindings>> bindings, idx_t filtered_clustered,
	                               const vector<idx_t> &set_filters, const vector<CardinalityValue> &grouping_set_rows,
	                               optional_ptr<const RelationStats> input_statistics,
	                               const unordered_map<idx_t, RelationStats> &distinct_filters, bool ungrouped,
	                               GroupExpressionId expression, optional_ptr<const CostContext> selected_input) {
		auto &buffer_manager = BufferManager::GetBufferManager(context);
		const auto threads = TaskScheduler::GetScheduler(context).NumberOfThreads();
		const auto block_size = buffer_manager.GetBlockAllocSize();
		const auto operator_limit = metadata.memory.per_operator;
		const auto budget = MinValue(environment.resources.memory_limit_bytes, double(metadata.memory.global));
		const auto count = MaxValue<idx_t>(1, aggregate.grouping_sets.size());
		D_ASSERT(grouping_set_rows.empty() || grouping_set_rows.size() == count);
		if (!cursor.cost) {
			cursor.PrepareBindings(aggregate, work);
			if (!ungrouped && !bindings) {
				cursor.clustered_count = BaseAggregateHashTable::CountAggregatesClustered(cursor.objects);
			}
			work.budget.CheckInterrupt();
			cursor.awaiting_first_output = !cursor.has_distinct && (threads == 1 || count == 1);
			cursor.empty_state_bytes = ungrouped ? output.group_state_bytes : 0;
			output.group_state_bytes = cursor.empty_state_bytes;
			output.fixed_memory_bytes = cursor.empty_state_bytes;
			output.aggregate_memory_bytes = cursor.empty_state_bytes;
			output.can_spill = true;
			output.can_spill_while_scanning = true;
			output.memory_check_deferred = false;
			cursor.cost.emplace(output);
		}
		auto &cost = *cursor.cost;
		auto &empty_state_bytes = cursor.empty_state_bytes;
		const auto has_distinct = cursor.has_distinct;
		auto describe = [&](const TupleDataLayout &layout, double groups, bool distinct, bool emits_on_empty,
		                    bool first_output) {
			if (first_output) {
				cost.aggregate_state_work->startup_merge_work = 0;
			}
			const auto width = layout.GetRowWidth();
			if (width > block_size) {
				throw InternalException("Native aggregate row exceeds its reservation block");
			}
			if (!cursor.state) {
				work.Step();
				cursor.state.emplace(AggregateStateSpilling::DescribeStateMemory(layout));
				work.budget.CheckInterrupt();
			}
			const auto &state = *cursor.state;
			const auto empty_state = emits_on_empty ? double(width) : 0;
			auto record_layout = [&]() {
				cost.group_state_bytes = NativeCandidateAdd(cost.group_state_bytes, double(width));
				cost.can_spill = cost.can_spill && state.kind != AggregateStateMemoryKind::UNKNOWN;
				// Radix scan releases completed partitions, including their tuple heaps.
				const bool spillable_keys = layout.AllConstant() || buffer_manager.HasTemporaryDirectory();
				cost.can_spill_while_scanning =
				    cost.can_spill_while_scanning && spillable_keys && state.kind == AggregateStateMemoryKind::FIXED;
				empty_state_bytes = NativeCandidateAdd(empty_state_bytes, empty_state);
			};
			if (!cost.inputs[0].has_unknown_rows && cost.inputs[0].local_rows == 0) {
				record_layout();
				cost.aggregate_memory_bytes = NativeCandidateAdd(*cost.aggregate_memory_bytes, empty_state);
				cost.fixed_memory_bytes = NativeCandidateAdd(cost.fixed_memory_bytes, empty_state);
				return;
			}
			RadixHTMemoryConfig memory(width, layout.AllConstant(), bool(state.export_plan), threads, operator_limit,
			                           block_size);
			const auto sink_bits = MaxValue(memory.InitialSinkRadixBits(threads), memory.MaximumSinkRadixBits());
			const auto sink_capacity = memory.SinkCapacity();
			// The capacity-sized reservation is a demand estimate, not mandatory occupied row storage.
			// Reserve the executor's per-thread headroom even when all excess rows can spill.
			const auto sink_floor =
			    memory.RequiredSinkReservation(memory.MinimumReservation(sink_bits, sink_capacity, 0));
			const auto occupancy =
			    MinValue(sink_capacity, GroupedAggregateHashTable::GetCapacityForCount(
			                                MinValue<idx_t>(sink_capacity, NativeCandidateEstimatedRows(groups))));
			auto demand = memory.MinimumReservation(sink_bits, occupancy);
			demand += threads * (sink_capacity - occupancy) * sizeof(ht_entry_t);
			const auto tuples_per_block = block_size / width;
			auto row_bytes = [&](double rows) {
				return MinValue(std::numeric_limits<double>::max(),
				                std::ceil(rows / double(tuples_per_block)) * double(block_size));
			};
			const auto heap_width = layout.AllConstant() ? 0 : cost.inputs[0].width_bytes;
			const bool fixed = state.kind == AggregateStateMemoryKind::FIXED;
			const auto slot_bytes = distinct ? 0.0 : cursor.heap_bytes_per_group;
			const bool heap_only = slot_bytes > 0 && state.export_plan && layout.AllConstant() &&
			                       cursor.binary_heaps == layout.GetAggregates().size() &&
			                       !cost.inputs[0].has_variable_width;
			auto peak_for = [&](double rows) {
				auto peak = NativeCandidateAdd(
				    row_bytes(rows),
				    MaxValue(AggregateHashBytes(rows), double(threads) * double(sink_capacity) * sizeof(ht_entry_t)));
				if (heap_width > 0 && fixed && buffer_manager.HasTemporaryDirectory()) {
					peak = NativeCandidateAdd(peak, rows * heap_width);
				}
				// ArenaDemand reserves up to twice the live arena before state export.
				peak = NativeCandidateAdd(peak, 2 * slot_bytes * rows);
				return MaxValue(peak, double(memory.RequiredSinkReservation(demand)));
			};
			auto available = budget;
			if (selected_input) {
				const auto &child = selected_input->cost;
				const auto retained = child.GetRequiredPeakMemory() - child.reclaimable_memory_bytes;
				available = MaxValue(0.0, budget - retained);
			}
			const bool grows = groups > double(GroupedAggregateHashTable::ResizeThreshold(sink_capacity));
			auto materialized = distinct || grows
			                        ? MaxValue(groups, cost.inputs[0].local_rows)
			                        : MaxValue(groups, MinValue(cost.inputs[0].local_rows, groups * double(threads)));
			auto peak = peak_for(materialized);
			// A serial sink keeps its groups across resizes if UpdateSinkReservation can reserve twice the demand.
			if (threads == 1 && !force_external && (fixed || heap_only) && !has_distinct && !distinct && count == 1 &&
			    materialized > groups && (layout.AllConstant() || buffer_manager.HasTemporaryDirectory()) &&
			    peak_for(groups) <= available / 2) {
				materialized = groups;
				// Both pointer tables are live during the final doubling.
				peak = NativeCandidateAdd(peak_for(groups), AggregateHashBytes(groups) / 2);
			}
			const bool force_export = force_external && state.export_plan;
			auto source_bits = sink_bits;
			bool external_rows = peak > budget && state.kind != AggregateStateMemoryKind::UNKNOWN;
			if (peak > budget) {
				source_bits = memory.ExternalRadixBits(0, false);
			} else if (peak > available && fixed && buffer_manager.HasTemporaryDirectory()) {
				source_bits = MaxValue(sink_bits, memory.ExternalRadixBits(LossyNumericCast<idx_t>(available), true));
				external_rows = true;
			}
			optional<double> sink_copies;
			// Export at the end of a worker's sink moves the partial rows it has already formed.
			// Under pressure the sink can abandon its table repeatedly, adding copies within a worker.
			if (!ungrouped && !has_distinct && !external_rows && selected_input &&
			    selected_input->properties.partition_source.source.IsValid() && aggregate.groups.size() == 1 &&
			    !emits_on_empty && (aggregate.grouping_sets.empty() || aggregate.grouping_sets.size() == 1) &&
			    groups + STANDARD_VECTOR_SIZE < double(GroupedAggregateHashTable::ResizeThreshold(sink_capacity))) {
				if (!cursor.sink) {
					cursor.sink = make_uniq<SinkCopyProgress>();
				}
				sink_copies =
				    EstimateSinkStateCopies(expression, *aggregate.groups[0], *selected_input, work, *cursor.sink);
				cursor.sink.reset();
			}
			record_layout();
			// The first chunk creates a local table and clears every pointer, even for a single key.
			if (!distinct) {
				cost.extra_cpu_work = NativeCandidateAdd(cost.extra_cpu_work, double(sink_capacity));
			}
			if (!ungrouped && !has_distinct && (force_export || external_rows || sink_copies)) {
				auto &state_work = *cost.aggregate_state_work;
				const auto functions = double(layout.GetAggregates().size());
				const auto merge_rows = sink_copies ? MinValue(materialized, groups * *sink_copies) : materialized;
				const auto duplicates = (merge_rows - groups) * functions;
				const auto key_work = NativeCandidateAdd(0, merge_rows * double(layout.ColumnCount() - 1));
				const auto imports = force_export ? NativeCandidateAdd(0, merge_rows * functions) : 0;
				// Only repeated keys combine states. A new key moves the source row into the result table.
				state_work.merge_key_work = NativeCandidateAdd(state_work.merge_key_work, key_work);
				state_work.combine_states = NativeCandidateAdd(state_work.combine_states, duplicates);
				state_work.initialize_states = NativeCandidateAdd(state_work.initialize_states, duplicates);
				state_work.import_states = NativeCandidateAdd(state_work.import_states, imports);
				if (first_output) {
					// Source workers finish one partition before scanning it. Use the initial radix layout
					// for startup, as reservation changes may add further partitions during the sink.
					const auto initial_bits = memory.InitialSinkRadixBits(threads);
					const auto partitions = MinValue(double(uint64_t(1) << initial_bits), MaxValue(1.0, groups));
					const auto merge_work = NativeCandidateAdd(NativeCandidateAdd(key_work, duplicates), imports);
					state_work.startup_merge_work = merge_work / partitions;
					const auto first_finalize = groups / partitions * functions;
					state_work.startup_finalize_states = MinValue(
					    state_work.startup_finalize_states.value_or(state_work.finalize_states), first_finalize);
				}
			}
			const auto partitions = double(uint64_t(1) << source_bits);
			const auto partition_rows = std::ceil(materialized / partitions);
			const auto source_workers = MinValue(double(threads), partitions);
			const auto source_floor = MinValue(
			    std::numeric_limits<double>::max(),
			    source_workers * NativeCandidateAdd(row_bytes(partition_rows), AggregateHashBytes(partition_rows)));
			// Keep room for variable data in the active partitions even when other blocks are evictable.
			const auto heap = source_workers * partition_rows * heap_width;
			const auto resident = MaxValue(double(sink_floor), NativeCandidateAdd(source_floor, heap));
			if (!distinct && cursor.heap_bytes_per_group > 0) {
				cost.extra_cpu_work =
				    NativeCandidateAdd(cost.extra_cpu_work, cursor.heap_comparisons * cost.inputs[0].local_rows);
			}
			cost.fixed_memory_bytes = NativeCandidateAdd(cost.fixed_memory_bytes, resident);
			cost.aggregate_memory_bytes = NativeCandidateAdd(*cost.aggregate_memory_bytes, MaxValue(peak, resident));
		};
		auto &distinct_info = cursor.info;
		const auto skip_regular_sink = CanSkipRegularHashAggregateSink(!aggregate.expressions.empty(),
		                                                               cursor.has_non_distinct, cursor.has_filters);
		auto add_group_work = [&](const GroupingSet &set, const CostRelation &input, double permutation) {
			// The regular sink and each DISTINCT replay build their own permutation for the same state layout.
			cost.extra_cpu_work = NativeCandidateAdd(cost.extra_cpu_work, permutation);
			// The synthetic key for the empty grouping set is constant within each chunk.
			const auto key_work = set.empty() ? input.Batches().chunks : double(set.size()) * input.local_rows;
			cost.extra_cpu_work = NativeCandidateAdd(cost.extra_cpu_work, key_work);
		};
		for (auto &set_index = cursor.set_index; set_index < count; set_index++) {
			const auto &set = aggregate.grouping_sets.empty() ? cursor.all : aggregate.grouping_sets[set_index];
			if (!cursor.grouping) {
				work.Step();
				cursor.grouping.emplace();
				cursor.grouping->key = set.begin();
				if (statistics_enabled && count == 1 && !set.empty() && set.size() == aggregate.groups.size() &&
				    aggregate.group_stats.size() == set.size()) {
					cursor.group_validity = TupleDataValidityType::CANNOT_HAVE_NULL_VALUES;
				}
			}
			auto &group = *cursor.grouping;
			if (!group.layout) {
				for (; group.key != set.end(); ++group.key) {
					work.Step();
					if (cursor.group_validity == TupleDataValidityType::CANNOT_HAVE_NULL_VALUES) {
						const auto &stats = aggregate.group_stats[*group.key];
						if (!stats || stats->CanHaveNull()) {
							cursor.group_validity = TupleDataValidityType::CAN_HAVE_NULL_VALUES;
						}
					}
					group.keys.push_back(*group.key);
					group.types.push_back(aggregate.groups[*group.key]->GetReturnType());
				}
				// Each layout owns its descriptors, including any set-specific state replacements.
				auto objects = set_index + 1 == count ? std::move(cursor.objects) : cursor.objects;
				if (bindings) {
					cursor.clustered_count =
					    BindGroupingUpdates(bindings->at(set_index), objects,
					                        set_filters.empty() ? filtered_clustered : set_filters.at(set_index),
					                        distinct_info.get(), work);
				}
				group.layout = RadixPartitionedHashTable::CreateLayout(std::move(group.types), std::move(objects),
				                                                       cursor.group_validity);
			}
			const auto set_groups = grouping_set_rows.empty() ? cost.groups : grouping_set_rows[set_index].GetDouble();
			const bool permute = PricePermutation(cursor.clustered_count, set.empty() ? 1 : set_groups);
			if (!group.regular_done) {
				if (ungrouped) {
					const auto state = AggregateStateSpilling::DescribeStateMemory(*group.layout);
					work.budget.CheckInterrupt();
					cost.can_spill = cost.can_spill && state.kind == AggregateStateMemoryKind::FIXED;
					cost.can_spill_while_scanning = false;
				} else {
					const auto permutation =
					    !skip_regular_sink && permute ? ClusterBatches(cost.inputs[0], work, cursor.cluster).rows : 0;
					const auto first_output = cursor.awaiting_first_output && (set.empty() || set_groups > 0);
					describe(*group.layout, set.empty() ? 1 : set_groups, false, set.empty(), first_output);
					cursor.state.reset();
					cursor.awaiting_first_output = cursor.awaiting_first_output && !first_output;
					if (!skip_regular_sink) {
						add_group_work(set, cost.inputs[0], permutation);
					}
				}
				group.regular_done = true;
			}
			if (distinct_info) {
				if (!group.data) {
					group.data = make_uniq<DistinctAggregateData>(*distinct_info, set, &aggregate.groups,
					                                              aggregate.distinct_validity);
				}
				auto &data = *group.data;
				for (auto &i = group.replay_index; i < distinct_info->indices.size(); i++) {
					const auto index = distinct_info->indices[i];
					const auto &bound = aggregate.expressions[index]->Cast<BoundAggregateExpression>();
					const auto filtered = distinct_filters.find(index);
					const bool conditioned = filtered != distinct_filters.end();
					if (!group.replay) {
						work.Step();
						group.replay.emplace();
						auto rows = cost.inputs[0].local_rows;
						if (conditioned) {
							rows = MinValue(rows, filtered->second.GetCardinalityForCost().GetDouble());
						}
						group.replay->qualifying_rows = rows;
						group.replay->replay.has_unknown_rows = cost.inputs[0].has_unknown_rows;
						if (input_statistics && (!conditioned || rows > 0)) {
							group.replay->grouping = make_uniq<LogicalAggregate>(TableIndex(0), TableIndex(1),
							                                                     vector<unique_ptr<Expression>> {});
						}
					}
					auto &item = *group.replay;
					auto &replay = item.replay;
					const auto qualifying_rows = item.qualifying_rows;
					if (!item.estimated) {
						auto rows = qualifying_rows;
						if (item.grouping) {
							auto &keys = item.grouping->groups;
							while (keys.size() < group.keys.size() + bound.GetChildren().size()) {
								work.Step();
								auto &key = keys.size() < group.keys.size()
								                ? aggregate.groups[group.keys[keys.size()]]
								                : bound.GetChildren()[keys.size() - group.keys.size()];
								keys.push_back(key->Copy());
							}
							auto groups = RelationStatisticsHelper::ExtractAggregationStats(
							    *item.grouping, conditioned ? filtered->second : *input_statistics, context);
							work.budget.CheckInterrupt();
							metadata.GetVersion();
							if (groups) {
								rows = MinValue(rows, groups->GetCardinalityForCost().GetDouble());
							}
							item.grouping.reset();
						}
						replay.global_rows = replay.local_rows = rows;
						item.estimated = true;
					}
					const auto rows = replay.local_rows;
					auto table = distinct_info->table_map.at(index);
					auto &types = data.grouped_aggregate_data[table]->group_types;
					for (; item.width < types.size(); item.width++) {
						replay.width_bytes = NativeCandidateAdd(
						    replay.width_bytes,
						    item.walk.Run(types[item.width], replay.has_variable_width, [&]() { work.Step(); }));
					}
					cost.distinct_inputs.push_back(replay);
					group.replay.reset();
					// Each aggregate replays its input groups after FILTER and deduplication.
					AddAggregateUpdates(*cost.aggregate_state_work, bound.Function(), rows, cost.operation);
					if (!ungrouped) {
						const auto permutation =
						    permute ? UniformClusterBatches(rows, cost.distinct_inputs.back().batch_rows).rows : 0;
						add_group_work(set, cost.distinct_inputs.back(), permutation);
					}
					if (!group.priced.insert(table).second) {
						continue;
					}
					auto keys = data.grouped_aggregate_data[table]->groups.size();
					// Price the native dedup table with the ordinary hash aggregate model.
					const auto &layout = data.radix_tables[table]->GetLayout();
					CostInput grouping_cost;
					grouping_cost.operation = CostOperation::HASH_AGGREGATE;
					grouping_cost.topology = cost.topology;
					auto dedup_input = cost.inputs[0];
					dedup_input.global_rows = MinValue(dedup_input.global_rows, qualifying_rows);
					dedup_input.local_rows = qualifying_rows;
					dedup_input.pipelines.reset();
					dedup_input.uncached_pipelines.reset();
					grouping_cost.inputs = {dedup_input};
					grouping_cost.output = {rows, rows, double(layout.GetRowWidth()), cost.inputs[0].has_unknown_rows,
					                        !layout.AllConstant()};
					grouping_cost.groups = rows;
					grouping_cost.group_state_bytes = double(layout.GetRowWidth());
					grouping_cost.extra_cpu_work = NativeCandidateAdd(0, 2.0 * double(keys) * qualifying_rows);
					if (qualifying_rows > 0 || dedup_input.has_unknown_rows) {
						RadixHTMemoryConfig memory(layout.GetRowWidth(), layout.AllConstant(), false, threads,
						                           operator_limit, block_size);
						grouping_cost.extra_cpu_work =
						    NativeCandidateAdd(grouping_cost.extra_cpu_work, double(memory.SinkCapacity()));
					}
					auto estimate = NativeCostModel().GetLowerBound(grouping_cost, CostResources());
					if (!estimate.feasible) {
						throw InternalException("Native distinct table is infeasible without resource limits");
					}
					cost.extra_cpu_work = NativeCandidateAdd(cost.extra_cpu_work, estimate.cpu_work);
				}
				for (; group.table < data.radix_tables.size(); group.table++) {
					if (!group.table_started) {
						work.Step();
						group.table_started = true;
					}
					auto &table = data.radix_tables[group.table];
					if (table) {
						describe(table->GetLayout(), cost.inputs[0].local_rows, true, false, false);
						cursor.state.reset();
					}
					group.table_started = false;
				}
			}
			cursor.grouping.reset();
		}
		cost.can_spill_while_scanning = cost.can_spill_while_scanning && cost.can_spill;
		if (cost.fixed_memory_bytes > budget) {
			// Sink allocates the HT only after receiving rows; empty inputs can still finish.
			cost.memory_check_deferred = true;
			cost.aggregate_memory_bytes = empty_state_bytes;
			cost.fixed_memory_bytes = empty_state_bytes;
			cost.can_spill_while_scanning = false;
		}
		output = std::move(cost);
	}

	struct PerfectHashProgress {
		ClusterProgress cluster;
		idx_t group = 0;
		bool started = false;
		idx_t dependency = 0;
		Memo::SlotMappingProgress mapping;
		optional<vector<idx_t>> bits;
		idx_t bit = 0;
		idx_t total_bits = 0;
		vector<AggregateObject> objects;
		optional_idx width;
		idx_t clustered_count = 0;
		vector<shared_ptr<const BaseStatistics>> statistics;
	};

	static bool CanSeparateUpdates(const BoundAggregateFunction &function) {
		return function.HasStateClusterUpdateCallback() && function.HasStateUpdateCallback() &&
		       function.GetOrderDependent() == AggregateOrderDependent::ORDER_DEPENDENT;
	}

	static void DisableOrderSensitiveClustering(BoundAggregateExpression &bound) {
		if (!bound.IsDistinct() && !bound.GetFilter() && CanSeparateUpdates(bound.Function())) {
			bound.FunctionMutable().SetStateClusterUpdateCallback(nullptr);
		}
	}

	bool PreparePerfectHashAggregate(GroupExpressionId expression, LogicalAggregate &aggregate,
	                                 optional_ptr<const CostContext> selected_input, NativeCandidateWork &work,
	                                 CostInput &cost, optional<NativeStatisticsColumns> &child_columns,
	                                 PerfectHashProgress &cursor, bool separate_updates) {
		aggregate.group_stats.resize(aggregate.groups.size());
		const auto &snapshot = memo.GetOperatorSnapshot(expression);
		const auto &source = snapshot.GetOperator().Cast<LogicalAggregate>();
		const auto &bindings = snapshot.GetChildOutputBindings()[0];
		for (auto &group_idx = cursor.group; group_idx < aggregate.groups.size(); group_idx++, cursor.started = false) {
			if (!cursor.started) {
				work.Step();
				cursor.started = true;
				cursor.dependency = 0;
			}
			auto &key = *aggregate.groups[group_idx];
			if (key.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				continue;
			}
			auto binding = key.Cast<BoundColumnRefExpression>().Binding();
			const bool preserves_range =
			    source.grouping_sets.empty() ||
			    (source.grouping_sets.size() == 1 && source.grouping_sets[0].count(ProjectionIndex(group_idx)));
			// Propagation has already copied the input statistics for an unchanged direct key.
			if (statistics_enabled && preserves_range && binding.table_index != source.group_index &&
			    group_idx < source.groups.size() && key.Equals(*source.groups[group_idx])) {
				continue;
			}
			if (!child_columns) {
				child_columns.emplace(
				    metadata.GetFunctionInputColumns(expression, work, selected_input, cursor.mapping));
			}
			const auto dependencies = snapshot.GetChildStatisticsColumns([&]() { work.Step(); });
			for (auto &i = cursor.dependency; i < dependencies->local[0].size(); i++) {
				const auto slot = dependencies->local[0][i].slot;
				work.Step();
				if (bindings[slot] != binding) {
					continue;
				}
				const auto &column = child_columns->GetColumn(slot);
				if (column.statistics && column.type == key.GetReturnType()) {
					aggregate.group_stats[group_idx] = make_uniq<BaseStatistics>(column.statistics->Copy());
					break;
				}
			}
		}
		if (!cursor.bits) {
			cursor.bits.emplace();
			if (!PhysicalPlanGenerator::CanUsePerfectHashAggregate(context, aggregate, *cursor.bits)) {
				return false;
			}
		}
		for (; cursor.bit < cursor.bits->size(); cursor.bit++) {
			work.Step();
			cursor.total_bits += (*cursor.bits)[cursor.bit];
		}
		if (cursor.total_bits >= 63) {
			return false;
		}
		cost.allocated_groups = double(uint64_t(1) << cursor.total_bits);
		if (!cursor.width.IsValid()) {
			while (cursor.objects.size() < aggregate.expressions.size()) {
				work.Step();
				auto &bound = aggregate.expressions[cursor.objects.size()]->Cast<BoundAggregateExpression>();
				if (!bound.Function().HasStateSizeCallback()) {
					return false;
				}
				if (separate_updates) {
					DisableOrderSensitiveClustering(bound);
				}
				cursor.objects.emplace_back(bound);
			}
			cursor.clustered_count = BaseAggregateHashTable::CountAggregatesClustered(cursor.objects);
			TupleDataLayout layout;
			layout.Initialize(std::move(cursor.objects));
			cursor.width = layout.GetRowWidth() + sizeof(bool);
			work.budget.CheckInterrupt();
		}
		cost.group_state_bytes = double(cursor.width.GetIndex());
		return true;
	}

	struct AggregateProjectionProgress {
		struct Pending {
			reference<const Expression> expression;
			idx_t conversions;
			bool reused;
			bool inline_filter;
		};
		AggregateExpressionSlots projections;
		AggregateExpressionSlots filters;
		idx_t next_projection = 0;
		idx_t next_filter = 0;
		idx_t group = 0;
		idx_t function = 0;
		idx_t argument = 0;
		vector<Pending> pending;
		idx_t nodes = 0;
		idx_t vector_expressions = 0;
		idx_t string_keys = 0;
		idx_t case_extra_words = 0;
		column_binding_map_t<idx_t> string_scans;
		InputSlots input_slots;
		idx_t scan = 0;
		vector<idx_t> scan_slots;
		StringScanProgress scans;
		Memo::SlotMappingProgress mapping;

		void CountBatchInputs(const Expression &expression) {
			if (NativeScalarProperties::IsBatchProjection(expression)) {
				vector_expressions++;
			} else if (PassesProjectionBatch(expression, 0)) {
				pending.push_back({expression, 0, false, false});
			}
		}

		void Bind(const Expression &expression, bool share) {
			if (projections.BindProjection(expression, share, next_projection) == next_projection) {
				next_projection++;
				CountBatchInputs(expression);
			} else {
				pending.push_back({expression, 0, true, false});
			}
		}

		void Run(const LogicalAggregate &aggregate, bool extract_filters, NativeCandidateWork &work) {
			while (group < aggregate.groups.size()) {
				work.Step();
				auto &key = *aggregate.groups[group++];
				const auto type = key.GetReturnType().InternalType();
				string_keys += type == PhysicalType::VARCHAR;
				if (key.GetExpressionClass() == ExpressionClass::BOUND_CASE && !key.GetReturnType().IsNested()) {
					// Mixed branches scatter a result vector. The scalar node already covers the first word.
					const auto width = GetTypeIdSize(type);
					if (width > sizeof(uint64_t)) {
						case_extra_words += (width - 1) / sizeof(uint64_t);
					}
				}
				Bind(key, false);
			}
			while (!pending.empty() || function < aggregate.expressions.size()) {
				if (!pending.empty()) {
					work.Step();
					const auto entry = pending.back();
					pending.pop_back();
					const auto &node = entry.expression.get();
					if (!entry.reused && !entry.inline_filter) {
						idx_t child_index = 0;
						ExpressionIterator::EnumerateChildren(node, [&](const Expression &child) {
							if (PassesProjectionBatch(node, child_index++)) {
								CountBatchInputs(child);
							}
						});
						continue;
					}
					if (entry.inline_filter && node.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
						Bind(node, true);
						continue;
					}
					idx_t conversions = 0;
					if (entry.reused) {
						nodes++;
						const auto source = GetStringScanSource(node, entry.conversions);
						conversions = source.case_conversions;
						if (source.column) {
							string_scans[source.column->Binding()] += source.ScanCount();
						}
					}
					ExpressionIterator::EnumerateChildren(node, [&](const Expression &child) {
						pending.push_back({child, conversions, entry.reused, entry.inline_filter});
					});
					continue;
				}
				auto &bound = aggregate.expressions[function]->Cast<BoundAggregateExpression>();
				if (argument < bound.GetChildren().size()) {
					work.Step();
					Bind(*bound.GetChildren()[argument++], !bound.IsDistinct());
					continue;
				}
				auto &filter = bound.GetFilter();
				if (filter && ProjectAggregateFilter(*filter, extract_filters)) {
					work.Step();
					Bind(*filter, true);
				} else if (filter) {
					// DISTINCT sinks apply their filters while building their distinct tables.
					const bool reused = !bound.IsDistinct() && filters.Bind(*filter, next_filter) != next_filter;
					if (!bound.IsDistinct() && !reused) {
						next_filter++;
					}
					pending.push_back({*filter, 0, reused, true});
				}
				function++;
				argument = 0;
			}
		}
	};

	double AggregateProjectionWork(GroupExpressionId expression, const LogicalAggregate &aggregate,
	                               const NativeScalarProperties &scalar, bool extract_filters,
	                               const CostBatchWork &input, optional_ptr<const CostContext> selected_input,
	                               optional<NativeStatisticsColumns> &child_columns, NativeCandidateWork &work,
	                               AggregateProjectionProgress &cursor) {
		cursor.Run(aggregate, extract_filters, work);
		const auto state_expressions = aggregate.expressions.size();
		D_ASSERT(cursor.nodes + state_expressions <= scalar.node_count);
		const auto scalar_expressions = scalar.node_count - cursor.nodes - state_expressions;
		D_ASSERT(cursor.vector_expressions <= scalar_expressions);
		const auto result = EstimateProjectionExpressionWork(
		    input, double(scalar_expressions + cursor.case_extra_words), double(cursor.vector_expressions));
		if (scalar.string_scan_inputs.empty()) {
			return result;
		}
		const auto &snapshot = memo.GetOperatorSnapshot(expression);
		for (auto &i = cursor.scan; i < scalar.string_scan_inputs.size(); i++) {
			const auto &binding = scalar.string_scan_inputs[i].binding;
			auto shared = cursor.string_scans.find(binding);
			if (shared != cursor.string_scans.end() && shared->second) {
				work.Step();
				shared->second--;
			} else {
				cursor.scan_slots.push_back(cursor.input_slots.Require(snapshot, 0, binding, work));
			}
		}
		if (cursor.scan_slots.empty()) {
			return result;
		}
		if (!child_columns) {
			child_columns.emplace(metadata.GetFunctionInputColumns(expression, work, selected_input, cursor.mapping));
		}
		return NativeCandidateAdd(result,
		                          StringScanWork(*child_columns, input.rows, cursor.scan_slots, work, cursor.scans));
	}

	struct AggregateInputProgress {
		unique_ptr<FunctionMetadataProgress> metadata;
		optional<NativeStatisticsColumns> columns;
		unique_ptr<LogicalOperator> prepared;
		NativeScalarWalk scalar;
		AggregateProjectionProgress projection;
		unique_ptr<PerfectHashProgress> perfect;
	};

	LogicalAggregate &PrepareAggregateInput(GroupExpressionId expression,
	                                        optional_ptr<const CostContext> selected_input, NativeCandidateWork &work,
	                                        AggregateInputProgress &cursor,
	                                        shared_ptr<const NativeStatisticsSnapshot> representative = nullptr) {
		auto &child_columns = cursor.columns;
		if (!cursor.prepared) {
			if (representative && !child_columns) {
				D_ASSERT(!selected_input);
				child_columns.emplace(std::move(representative));
			}
			if (!cursor.metadata) {
				cursor.metadata = make_uniq<FunctionMetadataProgress>();
			}
			cursor.prepared = metadata.PrepareFunctionMetadata(expression, work, selected_input, child_columns,
			                                                   cursor.metadata.get());
		}
		return cursor.prepared->Cast<LogicalAggregate>();
	}

	struct GroupingOrderProgress {
		vector<ProjectionIndex> keys;
		vector<ProjectionIndex> previous;
		shared_ptr<AggregateObject> direct;
		idx_t next_set = 0;
	};
	struct AggregateCostProgress : AggregateInputProgress {
		idx_t sorted = 0;
		vector<unique_ptr<Expression>> order_groups;
		unique_ptr<GroupingOrderProgress> order;
		shared_ptr<vector<GroupingSetBindings>> bindings;
		idx_t filtered_clustered = 0;
		vector<idx_t> set_filters;
		vector<idx_t> removed_conjunctions;
		reference_map_t<const Expression, unique_ptr<Expression>> sharing_inputs;
		idx_t regular_clustered = 0;
		idx_t distinct_clustered = 0;
		optional<bool> separate_updates;
		bool checked_order_groups = false;
		bool update_started = false;
		bool has_distinct = false;
		bool order_dependent = false;
		bool integral_inputs = true;
		optional<GroupingSetsOptimizer::Rewrite> grouping_rewrite;
		idx_t max_sample_runs = 0;
		unique_ptr<AggregateHashProgress> hash;
		idx_t first_set = 0;
		optional<double> first_groups;
		idx_t update = 0;
		Memo::SlotMappingProgress relation_mapping;
		optional<RelationStats> input_statistics;
		unordered_map<idx_t, RelationStats> distinct_filters;
		optional<CostAggregateStateWork> updates;
		double group_state_bytes = 0;
	};

	GroupingSetsOptimizer::Rewrite GroupingRewrite(const LogicalAggregate &original,
	                                               AggregateCostProgress &cursor) const {
		if (!cursor.grouping_rewrite) {
			cursor.grouping_rewrite = metadata.grouping_sets_enabled && original.grouping_sets.size() > 1
			                              ? GroupingSetsOptimizer::Classify(original)
			                              : GroupingSetsOptimizer::Rewrite::NONE;
		}
		return *cursor.grouping_rewrite;
	}

	void BindGroupingOrders(const LogicalAggregate &original, LogicalAggregate &aggregate,
	                        const vector<unique_ptr<Expression>> &order_groups, BoundAggregateExpression &bound,
	                        AggregateCostProgress &cursor, NativeCandidateWork &work) const {
		auto &sets = aggregate.grouping_sets;
		// Preserve the direct state only where all remaining ordering keys are group keys.
		if (bound.GetChildren().empty() || bound.StateExportMode() != AggregateStateExportMode::NONE ||
		    GroupingRewrite(original, cursor) != GroupingSetsOptimizer::Rewrite::EXPAND) {
			return;
		}
		if (!cursor.order) {
			auto order = bound.GetOrderBys()->Copy();
			if (order->Simplify(order_groups, sets)) {
				return;
			}
			auto progress = make_uniq<GroupingOrderProgress>();
			expression_map_t<ProjectionIndex> keys;
			for (auto i : ProjectionIndex::GetIndexes(order_groups.size())) {
				auto entry = keys.emplace(*order_groups[i], i);
				if (!entry.second) {
					// Simplification can make several grouping slots refer to the same expression.
					if (progress->previous.empty()) {
						progress->previous.resize(order_groups.size());
					}
					progress->previous[i] = entry.first->second;
					entry.first->second = i;
				}
			}
			for (auto &key : order->orders) {
				auto entry = keys.find(*key.expression);
				if (entry == keys.end()) {
					return;
				}
				progress->keys.push_back(entry->second);
			}
			cursor.order = std::move(progress);
		}
		auto &progress = *cursor.order;
		for (; progress.next_set < sets.size(); progress.next_set++) {
			if (progress.next_set) {
				work.Step();
			}
			auto &set = sets[progress.next_set];
			if (!std::all_of(progress.keys.begin(), progress.keys.end(), [&](ProjectionIndex key) {
				    while (!set.count(key)) {
					    if (progress.previous.empty() || !progress.previous[key].IsValid()) {
						    return false;
					    }
					    key = progress.previous[key];
				    }
				    return true;
			    })) {
				continue;
			}
			if (!cursor.bindings) {
				cursor.bindings = make_shared_ptr<vector<GroupingSetBindings>>(sets.size());
			}
			if (!progress.direct) {
				progress.direct = make_shared_ptr<AggregateObject>(bound);
				// The filter is rebound against the final shared payload.
				progress.direct->filter = nullptr;
			}
			cursor.bindings->at(progress.next_set).states.emplace_back(cursor.sorted, progress.direct);
		}
		cursor.order.reset();
	}

	static bool IsSafeConstantCast(const Expression &expr) {
		if (!BoundCastExpression::IsCast(expr)) {
			return false;
		}
		auto &cast = expr.Cast<BoundFunctionExpression>();
		if (!BoundCastExpression::HasValidBindData(cast) || BoundCastExpression::IsTryCast(cast)) {
			return false;
		}
		auto &child = BoundCastExpression::Child(cast);
		auto &bound = BoundCastExpression::GetBoundCast(cast);
		if (child.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
		    RuntimeFilterCastUtil::RuntimeFilterCastCanFail(child.GetReturnType(), cast.GetReturnType()) ||
		    cast.IsVolatile() || bound.IsFallible() || bound.GetCastData() || bound.HasInitLocalState()) {
			return false;
		}
		// A shared statistics callback alone does not identify the function that will evaluate the literal.
		CastFunctionSet defaults;
		auto input = GetCastFunctionInput::Default();
		return bound.Equals(defaults.GetCastFunction(child.GetReturnType(), cast.GetReturnType(), input));
	}

	bool SimplifyProjectedPredicate(unique_ptr<Expression> &predicate, AggregateCostProgress &cursor,
	                                NativeCandidateWork &work) const {
		// Do not invoke arbitrary functions again when folding projected predicates.
		vector<reference<const Expression>> pending {*predicate};
		while (!pending.empty()) {
			work.budget.RecordMandatoryWork();
			auto &expr = pending.back().get();
			pending.pop_back();
			auto type = expr.GetExpressionType();
			if (expr.GetExpressionClass() != ExpressionClass::BOUND_CONJUNCTION &&
			    expr.GetExpressionClass() != ExpressionClass::BOUND_REF &&
			    expr.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF &&
			    expr.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT &&
			    type != ExpressionType::OPERATOR_IS_NULL && type != ExpressionType::OPERATOR_IS_NOT_NULL &&
			    !BoundComparisonExpression::IsComparison(expr) && !IsSafeConstantCast(expr)) {
				return false;
			}
			ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) { pending.emplace_back(child); });
		}
		StatisticsPropagator propagator(context, [&]() { work.budget.RecordMandatoryWork(); });
		auto &columns = cursor.metadata->columns;
		propagator.PropagateExpressionStatistics(predicate, std::move(columns));
		columns = propagator.GetStatisticsMap();
		return predicate->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT;
	}

	bool SeparateUpdates(const LogicalAggregate &aggregate, AggregateCostProgress &cursor,
	                     NativeCandidateWork &work) const {
		auto clustered = cursor.regular_clustered + cursor.distinct_clustered;
		if (!cursor.bindings && (!cursor.order_dependent || !BaseAggregateHashTable::CanCluster(clustered))) {
			return false;
		}
		const auto &sets = aggregate.grouping_sets;
		using Rewrite = GroupingSetsOptimizer::Rewrite;
		const auto rewrite = GroupingRewrite(aggregate, cursor);
		if (rewrite == Rewrite::CASCADE) {
			return false;
		}
		// Statistics can remove an all-true conjunction. A projected operand remains a column,
		// so the conjunction cannot fold away as it would before common expression extraction.
		if (!cursor.removed_conjunctions.empty() && !aggregate.groups.empty() &&
		    (cursor.bindings || BaseAggregateHashTable::CanCluster(cursor.regular_clustered))) {
			auto survives = [&](unique_ptr<Expression> predicate) {
				return SimplifyProjectedPredicate(predicate, cursor, work);
			};
			auto filtered_count = [&](optional_idx set) {
				return cursor.filtered_clustered + CommonSubExpressionOptimizer::CountSharedConjunctionFilters(
				                                       aggregate, cursor.removed_conjunctions, cursor.sharing_inputs,
				                                       survives, set, [&]() { work.budget.RecordMandatoryWork(); });
			};
			if (rewrite == Rewrite::EXPAND) {
				// Column references do not contribute common expressions. Scalar branches keep filters inline.
				const bool columns_only = std::all_of(
				    aggregate.groups.begin(), aggregate.groups.end(), [&](const unique_ptr<Expression> &group) {
					    work.budget.RecordMandatoryWork();
					    return group->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF;
				    });
				optional_idx scalar, grouped;
				auto branch_count = [&](idx_t index) {
					work.budget.RecordMandatoryWork();
					const bool empty = sets[index].empty();
					if (!empty && !columns_only)
						return filtered_count(index);
					auto &count = empty ? scalar : grouped;
					if (!count.IsValid())
						count = filtered_count(index);
					return count.GetIndex();
				};
				auto first = branch_count(0);
				for (idx_t i = 1; i < sets.size(); i++) {
					auto count = branch_count(i);
					if (count != first) {
						if (cursor.set_filters.empty()) {
							cursor.set_filters.resize(sets.size(), first);
							if (!cursor.bindings) {
								cursor.bindings = make_shared_ptr<vector<GroupingSetBindings>>(sets.size());
							}
						}
						cursor.set_filters[i] = count;
					}
				}
				cursor.filtered_clustered = first;
			} else {
				cursor.filtered_clustered = filtered_count(optional_idx());
			}
			cursor.removed_conjunctions.clear();
			cursor.sharing_inputs.clear();
		}

		if (cursor.bindings) {
			// The number of clustered updates depends on the surviving sort keys.
			return false;
		}
		clustered -= cursor.filtered_clustered;
		const bool independent = sets.empty() || (sets.size() == 1 && sets.front().size() == aggregate.groups.size()) ||
		                         rewrite == Rewrite::EXPAND;
		if (independent && metadata.distinct_rewrite_enabled) {
			clustered -= cursor.distinct_clustered;
		}
		return !BaseAggregateHashTable::CanCluster(clustered);
	}
	shared_ptr<const NativeAggregateRecipe>
	PrepareAggregateCost(GroupExpressionId expression, CostOperation implementation,
	                     const SearchEnvironment &environment, optional_ptr<const CostContext> selected_input,
	                     const vector<CardinalityValue> &grouping_set_rows, NativeCandidateWork &work, CostInput &cost,
	                     vector<shared_ptr<const BaseStatistics>> &group_statistics,
	                     shared_ptr<const NativeStatisticsSnapshot> representative, AggregateCostProgress &cursor) {
		const bool ungrouped = implementation == CostOperation::UNGROUPED_AGGREGATE;
		const bool partitioned = implementation == CostOperation::PARTITIONED_AGGREGATE;
		cost.memory_check_deferred = false;
		cost.fixed_memory_bytes = 0;
		cost.aggregate_memory_bytes.reset();
		cost.aggregate_state_work.reset();
		cost.distinct_inputs.clear();
		cost.allocated_groups = 0;
		cost.group_state_bytes = 0;
		cost.can_spill = false;
		cost.can_spill_while_scanning = false;
		auto &child_columns = cursor.columns;
		auto &aggregate = PrepareAggregateInput(expression, selected_input, work, cursor, std::move(representative));
		const auto &snapshot = memo.GetOperatorSnapshot(expression);
		// Collect deferred filters before the full set of DISTINCT states is known.
		const bool perfect = implementation == CostOperation::PERFECT_HASH_AGGREGATE;
		const bool grouped_hash = implementation == CostOperation::HASH_AGGREGATE || perfect;
		const bool check_filters = metadata.case_filter_enabled && grouped_hash;
		for (auto &i = cursor.sorted; i < aggregate.expressions.size(); i++) {
			if (!cursor.order) {
				work.Step();
			}
			auto &bound = aggregate.expressions[i]->Cast<BoundAggregateExpression>();
			if (bound.GetOrderBys()) {
				auto &source = snapshot.GetOperator().Cast<LogicalAggregate>();
				if (!cursor.checked_order_groups && metadata.common_subexpressions_enabled) {
					// Derived alternatives may already have removed a filter sharing the entire key.
					std::function<bool(unique_ptr<Expression> &)> simplify;
					if (!memo.GetExpressionOrigin(expression)) {
						simplify = [&](unique_ptr<Expression> &predicate) {
							return SimplifyProjectedPredicate(predicate, cursor, work);
						};
					}
					cursor.order_groups = CommonSubExpressionOptimizer::AggregateOrderGroups(
					    source, aggregate.groups, simplify, [&]() { work.budget.RecordMandatoryWork(); });
					cursor.checked_order_groups = true;
				}
				auto &groups = cursor.order_groups.empty() ? aggregate.groups : cursor.order_groups;
				if (implementation == CostOperation::HASH_AGGREGATE) {
					BindGroupingOrders(source, aggregate, groups, bound, cursor, work);
				}
				FunctionBinder::BindSortedAggregate(context, bound, groups, aggregate.grouping_sets);
				work.budget.CheckInterrupt();
			}
			cursor.has_distinct |= bound.IsDistinct();
			if (!bound.GetFilter() && bound.Function().HasStateClusterUpdateCallback()) {
				(bound.IsDistinct() ? cursor.distinct_clustered : cursor.regular_clustered)++;
				if (!bound.IsDistinct()) {
					auto &original = *snapshot.GetOperator().expressions[i];
					unique_ptr<Expression> sharing_input;
					if (check_filters &&
					    AggregateFunctionRewriter::AnalyzeCaseUpdate(
					        original, bound, metadata.common_subexpressions_enabled ? &sharing_input : nullptr)) {
						cursor.filtered_clustered++;
					} else if (sharing_input) {
						cursor.sharing_inputs.emplace(original, std::move(sharing_input));
						cursor.removed_conjunctions.push_back(i);
					} else if (metadata.common_subexpressions_enabled) {
						auto &filter = original.Cast<BoundAggregateExpression>().GetFilter();
						if (filter && filter->GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION) {
							cursor.removed_conjunctions.push_back(i);
						}
					}
				}
			}
			const auto &args = bound.GetChildren();
			cursor.integral_inputs &= args.empty() || (args.size() == 1 && args.front()->GetReturnType().IsIntegral());
			cursor.order_dependent |= bound.Function().GetOrderDependent() == AggregateOrderDependent::ORDER_DEPENDENT;
		}
		if (!cursor.separate_updates) {
			cursor.separate_updates =
			    grouped_hash && SeparateUpdates(snapshot.GetOperator().Cast<LogicalAggregate>(), cursor, work);
			cursor.metadata.reset();
		}
		cursor.scalar.Run(
		    aggregate, [&]() { work.Step(); }, nullptr);
		const auto &scalar = cursor.scalar.result;
		if (!scalar.supported_bindings ||
		    ungrouped != (aggregate.groups.empty() && aggregate.grouping_sets.size() <= 1) ||
		    (partitioned && !PhysicalPlanGenerator::CanUsePartitionedAggregate(aggregate))) {
			return nullptr;
		}
		const auto state_expressions = aggregate.expressions.size();
		const auto &input_bindings = snapshot.GetChildOutputBindings()[0];
		const double input_rows = cost.inputs[0].local_rows;
		cost.extra_cpu_work =
		    AggregateProjectionWork(expression, aggregate, scalar, !ungrouped, cost.inputs[0].Batches(), selected_input,
		                            child_columns, work, cursor.projection);
		if (implementation == CostOperation::HASH_AGGREGATE && cursor.projection.string_keys &&
		    aggregate.grouping_sets.size() <= 1) {
			// Hash the string descriptor and compare it again for an existing group.
			const auto hits = MaxValue(0.0, input_rows - cost.output.local_rows);
			constexpr auto extra_words = sizeof(string_t) / sizeof(uint64_t) - 1;
			cost.extra_cpu_work = NativeCandidateAdd(
			    cost.extra_cpu_work, double(cursor.projection.string_keys * extra_words) * (input_rows + hits));
		}
		const bool separate_updates = *cursor.separate_updates;
		if (perfect) {
			if (!cursor.perfect) {
				cursor.perfect = make_uniq<PerfectHashProgress>();
			}
			if (!PreparePerfectHashAggregate(expression, aggregate, selected_input, work, cost, child_columns,
			                                 *cursor.perfect, separate_updates)) {
				return nullptr;
			}
			const auto clustered = cursor.perfect->clustered_count;
			if (!cursor.order_dependent && cursor.integral_inputs && BaseAggregateHashTable::CanCluster(clustered) &&
			    cost.allocated_groups >= ClusteredAggr::MAX_HOTKEYS / 2) {
				// Larger domains need consecutive runs to amortize the permutation.
				cursor.max_sample_runs = ClusteredAggr::SAMPLE_SIZE / ClusteredAggr::RUNLENGTH_THRESHOLD;
				cost.extra_cpu_work = NativeCandidateAdd(
				    cost.extra_cpu_work,
				    ClusterBatches(cost.inputs[0], work, cursor.perfect->cluster).chunks * ClusteredAggr::SAMPLE_SIZE);
			} else if (PricePermutation(clustered, cost.allocated_groups)) {
				cost.extra_cpu_work = NativeCandidateAdd(
				    cost.extra_cpu_work, ClusterBatches(cost.inputs[0], work, cursor.perfect->cluster).rows);
			}
		}
		cost.aggregate_state_work = CostAggregateStateWork();
		auto &state_work = *cost.aggregate_state_work;
		const double functions = double(state_expressions);
		const double grouping_sets = double(MaxValue<idx_t>(1, aggregate.grouping_sets.size()));
		const auto drivers =
		    MaxValue<idx_t>(1, MinValue(native_threads, MinValue(environment.resources.max_threads,
		                                                         environment.topology.workers_per_host)));
		const auto output_groups = ungrouped ? 1.0 : cost.output.local_rows;
		state_work.finalize_states = MinValue(std::numeric_limits<double>::max(), output_groups * functions);
		if (!ungrouped && !partitioned) {
			// A serial hash source returns a chunk from one grouping set before advancing to the next.
			if (native_threads == 1 && !cursor.first_groups) {
				while (cursor.first_set < grouping_set_rows.size()) {
					work.Step();
					const auto &rows = grouping_set_rows[cursor.first_set++];
					if (!rows.IsZero()) {
						cursor.first_groups = MinValue(output_groups, MaxValue(1.0, rows.GetDouble()));
						break;
					}
				}
			}
			state_work.startup_finalize_states =
			    MinValue(cursor.first_groups.value_or(output_groups), double(STANDARD_VECTOR_SIZE)) * functions;
		}
		if (ungrouped) {
			// All functions initialize a global state and one state per sink task.
			state_work.initialize_states = (1.0 + double(drivers)) * functions;
			// Ordinary states combine at the sink, DISTINCT states during replay.
			state_work.combine_states = double(drivers) * functions;
		} else if (perfect) {
			// Dense tables initialize every slot in the global and each estimated local table.
			state_work.initialize_states = MinValue(std::numeric_limits<double>::max(),
			                                        double(cost.allocated_groups) * (double(drivers) + 1) * functions);
			const auto occupied_local_slots = MinValue(input_rows, output_groups * double(drivers));
			state_work.combine_states = MinValue(std::numeric_limits<double>::max(), occupied_local_slots * functions);
		} else if (partitioned) {
			// Each output group has a global state and at least one local state to combine.
			state_work.combine_states = state_work.finalize_states;
			state_work.initialize_states = NativeCandidateAdd(state_work.finalize_states, state_work.combine_states);
		} else {
			// Each output group needs an initial state. Local duplicates can create additional states.
			state_work.initialize_states = MinValue(std::numeric_limits<double>::max(), output_groups * functions);
		}

		if (ungrouped) {
			cost.operation = CostOperation::UNGROUPED_AGGREGATE;
		} else if (perfect) {
			cost.operation = CostOperation::PERFECT_HASH_AGGREGATE;
		} else {
			cost.operation = partitioned ? CostOperation::PARTITIONED_AGGREGATE : CostOperation::HASH_AGGREGATE;
		}
		cost.groups = cost.output.local_rows;
		if (!perfect) {
			cost.group_state_bytes = NativeCandidateAdd(64, cost.output.width_bytes);
		}
		if (partitioned) {
			cost.extra_cpu_work = NativeCandidateAdd(cost.extra_cpu_work,
			                                         double(aggregate.groups.size()) * cost.inputs[0].Batches().chunks);
		}
		cost.variable_state = true;
		const auto has_distinct = cursor.has_distinct;
		const auto hash = implementation == CostOperation::HASH_AGGREGATE || (ungrouped && has_distinct);
		if (hash && !cursor.hash) {
			cursor.hash = make_uniq<AggregateHashProgress>();
			cursor.hash->has_distinct = has_distinct;
			cursor.hash->state_sizes.reserve(state_expressions);
		}
		auto &input_statistics = cursor.input_statistics;
		auto get_input_statistics = [&]() -> const RelationStats & {
			if (!input_statistics) {
				input_statistics =
				    metadata.FunctionInputRelation(expression, work, selected_input, 0, cursor.relation_mapping);
			}
			return *input_statistics;
		};
		auto &distinct_filters = cursor.distinct_filters;
		if (cursor.updates) {
			state_work = *cursor.updates;
			cost.group_state_bytes = cursor.group_state_bytes;
		}
		for (auto &index = cursor.update; index < aggregate.expressions.size(); index++) {
			if (!cursor.update_started) {
				work.Step();
				cursor.update_started = true;
			}
			auto &bound = aggregate.expressions[index]->Cast<BoundAggregateExpression>();
			optional<RelationStats> filtered;
			const auto &filter = bound.GetFilter();
			if (!perfect && separate_updates) {
				DisableOrderSensitiveClustering(bound);
			}
			if (filter && input_rows > 0 && !cost.inputs[0].has_unknown_rows && !filter->IsVolatile() &&
			    !filter->CanThrow() && !filter->HasParameter()) {
				const auto &input = get_input_statistics();
				work.Step();
				filtered = RelationStatisticsHelper::TryConditionFilterStats(context, input, *filter, input_bindings);
			}
			if (bound.IsDistinct()) {
				if (filtered) {
					distinct_filters.emplace(index, std::move(*filtered));
				}
			} else {
				const auto rows =
				    filtered ? MinValue(input_rows, filtered->GetCardinalityForCost().GetDouble()) : input_rows;
				const auto updates = MinValue(std::numeric_limits<double>::max(), rows * grouping_sets);
				AddAggregateUpdates(state_work, bound.Function(), updates, cost.operation);
				if (perfect && bound.Function().GetProperties().GetBooleanProperty(VALIDITY_COUNT_UPDATE_PROPERTY)) {
					state_work.validity_count_rows = NativeCandidateAdd(state_work.validity_count_rows, updates);
				}
			}
			if (!bound.Function().HasStateSizeCallback()) {
				return nullptr;
			}
			if (!perfect) {
				const auto size = bound.Function().GetStateSize(bound.BindInfo().get());
				if (hash) {
					cursor.hash->state_sizes.push_back(size);
					cursor.hash->AddHeap(bound, cost.inputs[0].width_bytes);
				}
				cost.group_state_bytes = NativeCandidateAdd(cost.group_state_bytes, double(size));
			}
			work.budget.CheckInterrupt();
			cursor.updates = state_work;
			cursor.group_state_bytes = cost.group_state_bytes;
			cursor.update_started = false;
		}
		if (ungrouped && has_distinct) {
			// Each DISTINCT replay task creates a local state for every function.
			state_work.initialize_states =
			    NativeCandidateAdd(state_work.initialize_states, double(drivers) * functions);
		}
		if (hash) {
			optional_ptr<const RelationStats> input;
			if (has_distinct) {
				input = get_input_statistics();
			}
			PrepareAggregateHashState(aggregate, environment, work, cost, *cursor.hash, cursor.bindings.get(),
			                          cursor.filtered_clustered, cursor.set_filters, grouping_set_rows, input,
			                          distinct_filters, ungrouped, expression, selected_input);
		}
		if (perfect) {
			// Only executable candidates retain ranges. Transfer the private metadata after costing.
			auto &ranges = cursor.perfect->statistics;
			ranges.reserve(aggregate.group_stats.size());
			while (ranges.size() < aggregate.group_stats.size()) {
				work.Step();
				ranges.emplace_back(std::move(aggregate.group_stats[ranges.size()]));
			}
			group_statistics = std::move(ranges);
		}
		const auto validity = cursor.hash ? cursor.hash->group_validity : TupleDataValidityType::CAN_HAVE_NULL_VALUES;
		return make_shared_ptr<const NativeAggregateRecipe>(std::move(aggregate.expressions),
		                                                    std::move(aggregate.groups), cursor.order_dependent,
		                                                    validity, std::move(cursor.bindings));
	}

	struct LimitedDistinctProgress : AggregateInputProgress {
		bool checked = false;
		optional<NativeStatisticsView> view;
		idx_t column = 0;
		vector<LogicalType> types;
		NativeTypeWidthWalk vector_width;
		double vectors = 0;
	};

	bool PrepareLimitedDistinctCost(GroupExpressionId expression, const NativeLimitedDistinctPlan &program,
	                                const CostContext &owner, NativeCandidateWork &work, FinalizedCandidate &result,
	                                LimitedDistinctProgress &cursor) {
		auto &cost = result.cost;
		auto &aggregate = PrepareAggregateInput(expression, owner.children[0].get(), work, cursor);
		cursor.metadata.reset();
		if (!cursor.checked) {
			program.Validate(aggregate);
			if (!cursor.perfect) {
				cursor.perfect = make_uniq<PerfectHashProgress>();
			}
			CostInput dense;
			if (PreparePerfectHashAggregate(expression, aggregate, *owner.children[0], work, dense, cursor.columns,
			                                *cursor.perfect, false) &&
			    dense.allocated_groups <= double(program.limit)) {
				return false;
			}
			cursor.perfect.reset();
			cursor.checked = true;
		}
		const double local_bound = program.limit ? double(program.limit) + STANDARD_VECTOR_SIZE - 1 : 0;
		const double global_bound = local_bound * double(native_threads);
		if (!result.statistics) {
			result.statistics.emplace();
		}
		auto &pair = *result.statistics;
		auto refine = [&](const shared_ptr<const NativeStatisticsSnapshot> &source,
		                  shared_ptr<const NativeStatisticsSnapshot> &target) {
			if (target) {
				return;
			}
			if (!cursor.view) {
				cursor.view.emplace(source->CopyDerivationInput(work.budget));
				auto &view = *cursor.view;
				RelationStatisticsHelper::ApplyCardinality(
				    view.relation, MinValue(view.relation.cardinality, CardinalityValue(global_bound)));
				if (view.rows.IsValid()) {
					view.rows = optional_idx(view.relation.cardinality.GetIndex());
				}
			}
			auto &view = *cursor.view;
			for (auto &i = cursor.column; i < view.columns.size(); i++) {
				work.Step();
				if (view.columns[i].distinct_count.IsValid()) {
					view.columns[i].distinct_count = optional_idx(
					    MinValue(view.columns[i].distinct_count.GetIndex(), view.relation.cardinality.GetIndex()));
				}
			}
			target = make_shared_ptr<const NativeStatisticsSnapshot>(source->version, source->group, view, work.budget,
			                                                         source->group_version, source->dependencies);
			cursor.view.reset();
			cursor.column = 0;
		};
		refine(owner.statistics, pair.current);
		if (owner.statistics == owner.baseline_statistics) {
			pair.baseline = pair.current;
		} else {
			refine(owner.baseline_statistics, pair.baseline);
		}
		cost.output = CostRelation::FromSingleHostStatistics(*pair.current);
		const auto groups = owner.statistics->GetCardinalityForCost().GetDouble();
		const auto rows = cost.inputs[0].local_rows;
		auto rows_to_limit = rows;
		if (!CostRelation::FromSingleHostStatistics(*owner.statistics).has_unknown_rows &&
		    double(program.limit) < groups) {
			// Invert the uniform occupancy estimate, then account for whole input batches per driver.
			rows_to_limit = -groups * std::log1p(-double(program.limit) / groups);
		}
		const auto &input = cost.inputs[0];
		CostBatchWork consumed {0, 0};
		if (program.limit && input.pipelines) {
			consumed = input.pipelines->Prefix(rows_to_limit, 1);
		} else if (program.limit) {
			const auto batch_rows = double(input.batch_rows);
			consumed.rows = MinValue(rows, std::ceil(rows_to_limit / batch_rows) * batch_rows * double(native_threads));
			consumed.chunks = std::ceil(consumed.rows / batch_rows);
		}
		cost.consumed_rows = consumed.rows;
		cursor.scalar.Run(
		    aggregate, [&]() { work.Step(); }, nullptr);
		const auto &scalar = cursor.scalar.result;
		if (!scalar.supported_bindings) {
			return false;
		}

		const auto projection_work =
		    AggregateProjectionWork(expression, aggregate, scalar, true, consumed, owner.children[0].get(),
		                            cursor.columns, work, cursor.projection);
		cost.extra_cpu_work = NativeCandidateAdd(projection_work, double(aggregate.groups.size()) * cost.consumed_rows);
		cost.groups = cost.output.local_rows;
		auto &types = cursor.types;
		auto &vectors = cursor.vectors;
		while (types.size() < aggregate.groups.size()) {
			const auto &type = aggregate.groups[types.size()]->GetReturnType();
			const auto bytes = cursor.vector_width.VectorBytes(type, [&]() { work.Step(); });
			vectors = NativeCandidateAdd(vectors, bytes);
			types.push_back(type);
		}
		types.push_back(LogicalType::HASH);
		TupleDataLayout layout;
		layout.Initialize(std::move(types), vector<AggregateObject> {}, TupleDataValidityType::CAN_HAVE_NULL_VALUES);
		auto &buffers = BufferManager::GetBufferManager(context);
		const auto rows_per_block = buffers.GetBlockSize() / layout.GetRowWidth();
		if (!rows_per_block) {
			return false;
		}
		auto memory = [&](double count) {
			auto rows = NativeCandidateEstimatedRows(count);
			auto initial_capacity = GroupedAggregateHashTable::InitialCapacity();
			auto capacity = rows <= GroupedAggregateHashTable::ResizeThreshold(initial_capacity)
			                    ? initial_capacity
			                    : GroupedAggregateHashTable::GetCapacityForCount(rows);
			return NativeCandidateAdd(double(capacity) * sizeof(ht_entry_t),
			                          std::ceil(count / double(rows_per_block)) * buffers.GetBlockAllocSize());
		};
		cost.group_state_bytes = double(layout.GetRowWidth());
		cost.aggregate_memory_bytes =
		    NativeCandidateAdd(memory(global_bound), double(native_threads) * memory(local_bound));
		cost.aggregate_memory_bytes =
		    NativeCandidateAdd(*cost.aggregate_memory_bytes, vectors * double(native_threads + 1));
		cost.memory_check_deferred = !layout.AllConstant();
		cost.variable_state = !layout.AllConstant();
		cost.can_spill = false;
		cost.can_spill_while_scanning = false;
		return true;
	}

	shared_ptr<const FamilyParameters> Quote(CostOperation operation, GroupExpressionId expression,
	                                         const SearchEnvironment &environment, NativeCandidateWork &work,
	                                         CostInput &cost, optional_ptr<const CostContext> selected,
	                                         const vector<CardinalityValue> &groups,
	                                         shared_ptr<const NativeStatisticsSnapshot> representative,
	                                         AggregateCostProgress &progress) {
		vector<shared_ptr<const BaseStatistics>> ranges;
		auto recipe = PrepareAggregateCost(expression, operation, environment, selected, groups, work, cost, ranges,
		                                   std::move(representative), progress);
		if (!recipe) {
			return nullptr;
		}
		vector<column_t> partitions;
		if (selected && operation == CostOperation::PARTITIONED_AGGREGATE) {
			auto columns =
			    metadata.PartitionColumns(*selected, selected->key->required.single_value_partitions, work.budget);
			if (!columns) {
				return nullptr;
			}
			partitions = std::move(*columns);
		}
		return FreezeParameters<false>(
		    make_shared_ptr<const NativeAggregateCandidateProgram>(NativeAggregateCandidateProgram {
		        std::move(ranges), std::move(recipe), std::move(partitions), progress.max_sample_runs}));
	}
};
class AggregateRequest final : public RequestCostTask {
public:
	explicit AggregateRequest(CostOperation operation_p) : operation(operation_p) {
	}
	bool RequireInputs(const RequestCostInputs &inputs, vector<RequiredProperties> &requests) override {
		const auto &snapshot = inputs.memo.GetOperatorSnapshot(inputs.expression);
		const auto &op = snapshot.GetOperator();
		auto &work = inputs.work;
		if (operation == CostOperation::PERFECT_HASH_AGGREGATE) {
			const auto &aggregate = op.Cast<LogicalAggregate>();
			if (aggregate.grouping_sets.size() > 1 || !aggregate.grouping_functions.empty()) {
				return false;
			}
			while (group < aggregate.groups.size()) {
				work.Step();
				if (!SupportsPerfectHashGroup(aggregate.groups[group++]->GetReturnType().InternalType())) {
					return false;
				}
			}
		} else if (operation == CostOperation::PARTITIONED_AGGREGATE) {
			const auto &groups = op.Cast<LogicalAggregate>().groups;
			auto &keys = requests.at(0).single_value_partitions;
			while (keys.size() < groups.size()) {
				auto slot = input_slots.Resolve(snapshot, *groups[keys.size()], work);
				if (!slot.IsValid()) {
					return false;
				}
				keys.push_back(slot.GetIndex());
			}
		}

		return true;
	}
	bool NeedsColumns() const override {
		return true;
	}
	bool Quote(const RequestCostInputs &inputs, CostInput &cost,
	           shared_ptr<const FamilyParameters> &parameters) override {
		auto expression = inputs.expression;
		// Only the representative input is shared. Each selected child still gets its own quote.
		const bool reusable = inputs.work.mandatory || !inputs.work.budget.HasLocalLimit();
		auto &requests = inputs.metadata.aggregate_requests;
		const auto key = make_pair(expression.index, operation);
		if (reusable) {
			auto found = requests.find(key);
			if (found != requests.end()) {
				const auto &prior = found->second;
				if (prior.input == inputs.representative_input && prior.environment == inputs.environment &&
				    prior.statistics == inputs.statistics.GetVersion()) {
					inputs.work.Step();
					cost = prior.cost;
					parameters = prior.parameters;
					return true;
				}
			}
		}
		auto estimate = inputs.statistics.GetExpressionEstimate(expression);
		AggregateEstimator estimator(inputs.metadata);
		parameters = estimator.Quote(cost.operation, expression, inputs.environment, inputs.work, cost, nullptr,
		                             estimate.grouping_set_rows, inputs.representative_input, progress);
		// A different selected child can make this implementation feasible.
		if (!parameters) {
			cost.memory_check_deferred = true;
		} else if (reusable) {
			requests.insert_or_assign(key, AggregateRequestEstimate {inputs.statistics.GetVersion(), inputs.environment,
			                                                         inputs.representative_input, cost, parameters});
		}
		return true;
	}

private:
	const CostOperation operation;
	idx_t group = 0;
	InputSlots input_slots;
	AggregateEstimator::AggregateCostProgress progress;
};
class AggregateTask final : public CostPreparationTask {
public:
	bool Apply(const SelectedCostInputs &inputs, CostInput &cost) override {
		const auto &owner = inputs.owner;
		AggregateEstimator estimator(inputs.metadata);
		inputs.parameters =
		    estimator.Quote(cost.operation, owner.expression, inputs.environment, inputs.work, cost,
		                    *owner.children.at(0), owner.statistics->GetGroupingSetRows(), nullptr, progress);
		return bool(inputs.parameters);
	}

private:
	AggregateEstimator::AggregateCostProgress progress;
};
class DistinctRequest final : public RequestCostTask {
public:
	explicit DistinctRequest(CostOperation) {
	}
	bool Derive(const RequestCostInputs &inputs, const MemoSlotMapping &, DerivedProperties &properties) override {
		const auto &required = inputs.required;
		const auto &memo = inputs.memo;
		const auto expression = inputs.expression;
		if (!required.distinct_limit.IsValid() || !required.order.keys.empty() ||
		    required.distinct_limit.GetIndex() > NativeLimitedDistinctPlan::MAXIMUM_LIMIT) {
			return false;
		}
		auto &logical = memo.GetOperatorSnapshot(expression).GetOperator().Cast<LogicalAggregate>();
		if (!NativeLimitedDistinctPlan::SupportsGroups(logical.groups.size(), logical.expressions.size(),
		                                               logical.grouping_sets.size(),
		                                               logical.grouping_functions.size())) {
			return false;
		}
		const auto limit = required.distinct_limit.GetIndex();
		program = make_shared_ptr<const NativeLimitedDistinctPlan>(limit);
		program->Validate(logical);

		properties.distinct_limit = optional_idx(limit);
		return true;
	}
	bool Quote(const RequestCostInputs &, CostInput &cost, shared_ptr<const FamilyParameters> &parameters) override {
		parameters = FreezeParameters(program);
		cost.extra_cpu_work = 0;
		return true;
	}

private:
	shared_ptr<const NativeLimitedDistinctPlan> program;
};
class DistinctTask final : public CostPreparationTask {
public:
	bool Apply(const SelectedCostInputs &inputs, CostInput &cost) override {
		auto limited = ReadParameters<NativeLimitedDistinctPlan>(inputs.initial);
		if (!limited) {
			throw InternalException("Missing limited distinct input contract");
		}
		AggregateEstimator estimator(inputs.metadata);
		return estimator.PrepareLimitedDistinctCost(inputs.owner.expression, *limited, inputs.owner, inputs.work,
		                                            inputs.selection, progress);
	}

private:
	AggregateEstimator::LimitedDistinctProgress progress;
};
template <class REQUEST, class TASK>
class AggregatePricing final : public CostProgram {
public:
	explicit AggregatePricing(CostOperation operation) : operation(operation) {
	}
	double ExpressionWork(const CostInput &cost) const override {
		return cost.extra_cpu_work;
	}
	unique_ptr<RequestCostTask> StartRequest() const override {
		return make_uniq<REQUEST>(operation);
	}
	unique_ptr<CostPreparationTask> Start() const override {
		return make_uniq<TASK>();
	}

private:
	const CostOperation operation;
};
} // namespace

shared_ptr<const CostProgram> AggregateCost(CostOperation operation) {
	if (operation == CostOperation::LIMITED_DISTINCT) {
		return make_shared_ptr<const AggregatePricing<DistinctRequest, DistinctTask>>(operation);
	}
	return make_shared_ptr<const AggregatePricing<AggregateRequest, AggregateTask>>(operation);
}
} // namespace cbo
} // namespace duckdb
