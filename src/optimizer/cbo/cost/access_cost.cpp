#include "duckdb/optimizer/cbo/cost/access_cost.hpp"
#include "../metadata/source_statistics.hpp"
#include "duckdb/optimizer/cbo/operators/family_parameters.hpp"
#include "duckdb/optimizer/cbo/base/native_scalar_walk.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/optimizer/cbo/operators/native_relational.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/function/table/table_scan.hpp"
#include "duckdb/function/scalar/string_cost.hpp"
#include "duckdb/storage/arena_allocator.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/statistics/string_stats.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"

namespace duckdb {
namespace cbo {
PositionalInput PositionalScanCapability(const LogicalGet &get) {
	// A residual filter above a scan is not a valid positional input.
	if (get.table_filters.HasFilters() && get.function.supports_pushdown_type) {
		return PositionalInput::NONE;
	}
	if (!get.function.projection_pushdown && NeedsNativeScanProjection(get.GetColumnIds(), get.returned_types.size())) {
		return PositionalInput::SCAN_OR_PROJECTION;
	}
	return PositionalInput::SCAN;
}

idx_t SourceStatistics::NativeRowGroupWorkers(const LogicalGet &get) const {
	if (native_threads == 1 || verify_parallelism || !statistics_enabled || !get.function.get_partition_stats_bounded ||
	    !TableScanFunction::SupportsBindDataCopy(get.function)) {
		return 1;
	}
	const auto &bind = get.bind_data->Cast<TableScanBindData>();
	if (bind.is_index_scan || bind.is_create_index || bind.order_options || bind.partitions_to_scan) {
		return 1;
	}
	return MinValue(native_threads, bind.table.Cast<DuckTableEntry>().GetStorage().MaxThreads(context));
}

bool SourceStatistics::ReadPartitionStatistics(const LogicalGet &get, ProjectionIndex column, NativeCandidateWork &work,
                                               PartitionReadProgress &cursor, const std::function<void()> &validate) {
	static constexpr idx_t MAX_ROW_GROUPS = 64;
	static constexpr idx_t MAX_EXTERNAL_GROUPS = 1024;
	const bool native = TableScanFunction::SupportsBindDataCopy(get.function);
	if (!cursor.ranges) {
		if (native && !cursor.count.IsValid()) {
			const auto &bind = get.bind_data->Cast<TableScanBindData>();
			auto &storage = bind.table.Cast<DuckTableEntry>().GetStorage();
			const auto count = storage.GetRowGroupCountWithoutLoading(context);
			if (count < 2 || count > MAX_ROW_GROUPS) {
				return false;
			}
			cursor.count = count;
		}
		// Prepay enumeration and column capture. No row group lease may cross a stage boundary.
		const auto count = native ? cursor.count.GetIndex() : MAX_EXTERNAL_GROUPS;
		while (cursor.paid < 2 * count) {
			work.Step();
			cursor.paid++;
		}
		cursor.ranges = CaptureSourcePartitionColumnStatistics(context, get, column, count,
		                                                       [&]() { work.budget.CheckInterrupt(); });
		work.budget.CheckInterrupt();
		validate();
		if (!cursor.ranges || cursor.ranges->size() < 2 || (native && cursor.ranges->size() != count)) {
			return false;
		}
	}
	return true;
}

double StringScanWork(const NativeStatisticsColumns &input, double rows, const vector<idx_t> &slots,
                      NativeCandidateWork &work, optional_ptr<StringScanProgress> progress) {
	StringScanProgress scratch;
	auto &cursor = progress ? *progress : scratch;
	auto &bytes_per_row = cursor.bytes_per_row;
	for (; cursor.next < slots.size(); cursor.next++) {
		work.Step();
		const auto slot = slots[cursor.next];
		const auto &column = input.GetColumn(slot);
		if (!column.statistics || column.statistics->GetStatsType() != StatisticsType::STRING_STATS ||
		    !StringStats::HasMaxStringLength(*column.statistics)) {
			continue;
		}
		bytes_per_row = NativeCandidateAdd(bytes_per_row, cbo::StringScanWidth(*column.statistics));
	}
	// Use the same word-sized work unit as native key comparisons.
	return NativeCandidateAdd(0, rows * (bytes_per_row / sizeof(uint64_t)));
}

double StringScanWidth(const BaseStatistics &stats) {
	const auto maximum = StringStats::MaxStringLength(stats);
	const auto minimum = StringStats::MinStringLength(stats);
	return minimum.IsValid() ? (double(minimum.GetIndex()) + maximum) / 2 : double(maximum);
}

static double EstimateStringArenaBytes(idx_t rows, idx_t width) {
	if (width <= string_t::INLINE_LENGTH) {
		return 0;
	}
	auto capacity = MaxValue<idx_t>(NextPowerOfTwo(width), 2 * ArenaAllocator::ARENA_ALLOCATOR_INITIAL_CAPACITY);
	const auto plateau = MaxValue(capacity, ArenaAllocator::ARENA_ALLOCATOR_MAX_CAPACITY);
	double bytes = 0;
	// Model a batch of uniformly sized strings using the native arena's block growth.
	for (; rows && capacity < plateau; capacity *= 2) {
		bytes += double(capacity);
		rows -= MinValue(rows, capacity / width);
	}
	return NativeCandidateAdd(bytes, std::ceil(double(rows) / double(plateau / width)) * double(plateau));
}

double ConversionBufferBytes(const BaseStatistics &stats, idx_t batch_rows) {
	const auto width =
	    MaxCaseConvertedStringLength(StringStats::MaxStringLength(stats), StringStats::CanContainUnicode(stats));
	return double(sizeof(string_t) * STANDARD_VECTOR_SIZE) + EstimateStringArenaBytes(batch_rows, width);
}

namespace {
struct ScanPruningProgress : PartitionReadProgress {
	double rows = 0;
	double skipped = 0;
};

bool SupportsScanPruningEstimate(const Expression &predicate) {
	if (predicate.GetExpressionType() != ExpressionType::CONJUNCTION_OR) {
		return ExpressionFilter::IsSmallNativeInFilter(predicate);
	}
	auto &terms = predicate.Cast<BoundConjunctionExpression>().GetChildren();
	if (terms.size() > 16) {
		return false;
	}
	for (auto &term : terms) {
		if (!BoundComparisonExpression::IsComparison(*term)) {
			return false;
		}
		auto &comparison = term->Cast<BoundFunctionExpression>();
		if (BoundComparisonExpression::Left(comparison).GetExpressionClass() != ExpressionClass::BOUND_REF ||
		    BoundComparisonExpression::Right(comparison).GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			return false;
		}
	}
	return true;
}

void PrepareOptionalScanWork(CostInput &cost, const LogicalGet &get, NativeCandidateWork &work,
                             unique_ptr<ScanPruningProgress> &progress, const RequestCostInputs &inputs) {
	if (!inputs.sources.statistics_enabled || cost.topology.hosts != 1 || cost.output.has_unknown_rows ||
	    get.table_filters.ColumnFilterCount() != 1 || get.table_filters.HasMultiColumnFilters() ||
	    !get.function.get_partition_stats_bounded || !get.bind_data || get.dynamic_filters ||
	    get.extra_info.sample_options) {
		return;
	}
	if (TableScanFunction::SupportsBindDataCopy(get.function)) {
		const auto &bind = get.bind_data->Cast<TableScanBindData>();
		if (bind.is_index_scan || bind.is_create_index || bind.order_options || bind.partitions_to_scan) {
			return;
		}
	}
	for (auto &entry : get.table_filters.ColumnFilters()) {
		if (!ExpressionFilter::IsOptionalFilter(entry.Filter())) {
			return;
		}
		const auto &filter = ExpressionFilter::GetExpressionFilter(entry.Filter(), "PrepareOptionalScanWork");
		auto predicate = ExpressionFilter::GetOptionalFilterChild(*filter.expr);
		if (!predicate || !SupportsScanPruningEstimate(*predicate)) {
			return;
		}
		if (!progress) {
			progress = make_uniq<ScanPruningProgress>();
		}
		auto &cursor = *progress;
		if (!inputs.sources.ReadPartitionStatistics(get, entry.GetIndex(), work, cursor, inputs.validate)) {
			return;
		}
		for (; cursor.range < cursor.ranges->size(); cursor.range++) {
			work.Step();
			auto &range = (*cursor.ranges)[cursor.range];
			if (range.count_type != CountType::COUNT_EXACT || !range.min_max_exact || !range.statistics) {
				return;
			}
			cursor.rows += double(range.count);
			auto result = ExpressionFilter::CheckExpressionStatistics(*predicate, *range.statistics);
			if (result == FilterPropagateResult::FILTER_ALWAYS_FALSE ||
			    result == FilterPropagateResult::FILTER_FALSE_OR_NULL) {
				cursor.skipped += double(range.count);
			}
		}
		// A zonemap hint saves reads, but the residual filter still owns selectivity.
		if (cursor.skipped && cursor.rows == cost.output.local_rows) {
			TableScanWork scan;
			scan.synopsis_gets = double(cursor.ranges->size());
			scan.base_bytes = (cursor.rows - cursor.skipped) * cost.output.width_bytes;
			cost.scan_work = scan;
		}
	}
}

struct ScanStringProgress {
	vector<NativeScalarWalk::PendingExpression> pending;
	idx_t scans = 0;
	idx_t conversions = 0;
};

void PrepareScanStringWork(CostInput &cost, GroupExpressionId expression, const LogicalGet &get,
                           const SearchEnvironment &environment, NativeCandidateWork &work,
                           unique_ptr<ScanStringProgress> &progress, const RequestCostInputs &inputs) {
	if (!TableScanFunction::SupportsBindDataCopy(get.function) || get.table_filters.ColumnFilterCount() != 1 ||
	    get.table_filters.HasMultiColumnFilters() || get.dynamic_filters || get.extra_info.sample_options ||
	    inputs.memo.GetPartitionedSource(expression).IsValid()) {
		return;
	}
	// A single mandatory predicate sees the source rows before selection.
	for (auto &entry : get.table_filters.ColumnFilters()) {
		if (get.GetColumnType(get.GetColumnIndex(entry.GetIndex())).id() != LogicalTypeId::VARCHAR ||
		    ExpressionFilter::IsOptionalFilter(entry.Filter())) {
			return;
		}
		if (!progress) {
			const auto &filter = ExpressionFilter::GetExpressionFilter(entry.Filter(), "PrepareScanStringWork");
			progress = make_uniq<ScanStringProgress>();
			progress->pending.push_back({*filter.expr, 0, false, 0});
		}
		auto &state = *progress;
		while (!state.pending.empty()) {
			work.Step();
			auto item = state.pending.back();
			state.pending.pop_back();
			const auto &node = item.expression.get();
			const auto source = GetStringScanSource<BoundReferenceExpression>(node, item.case_conversions);
			if (source.column && source.column->Index() == 0) {
				state.scans += source.ScanCount();
				state.conversions += source.case_conversions;
			}
			ExpressionIterator::EnumerateChildren(node, [&](const Expression &child) {
				state.pending.push_back({child, item.depth + 1, false, source.case_conversions});
			});
		}
		if (!state.scans) {
			return;
		}
		const auto view = inputs.statistics.GetExpressionStatistics(expression);
		const auto &relation = view.relation;
		auto column = relation.GetColumnStats(ColumnBinding(get.table_index, entry.GetIndex()));
		if (!view.rows.IsValid() || relation.row_retention.IsZero() || !column || !column->base_stats ||
		    column->base_stats->GetStatsType() != StatisticsType::STRING_STATS ||
		    !StringStats::HasMaxStringLength(*column->base_stats)) {
			return;
		}
		const auto rows = (relation.cardinality / relation.row_retention).GetDouble();
		const auto &stats = *column->base_stats;
		cost.extra_cpu_work =
		    NativeCandidateAdd(cost.extra_cpu_work, rows * state.scans * StringScanWidth(stats) / sizeof(uint64_t));
		if (state.conversions && rows > 0) {
			const auto workers =
			    MinValue(inputs.sources.native_threads,
			             MinValue(environment.resources.max_threads, environment.topology.workers_per_host));
			const auto batch = idx_t(std::ceil(MinValue(rows, double(STANDARD_VECTOR_SIZE))));
			cost.projection_memory_bytes =
			    ConversionBufferBytes(stats, batch) * double(state.conversions) * double(workers);
		}
	}
}

class ScanRequest final : public RequestCostTask {
public:
	explicit ScanRequest(ScanPath path) : path(path) {
	}
	bool Derive(const RequestCostInputs &inputs, const MemoSlotMapping &outputs,
	            DerivedProperties &properties) override {
		const auto &get = inputs.memo.GetOperatorSnapshot(inputs.expression).GetOperator().Cast<LogicalGet>();
		auto &work = inputs.work;
		if (path != ScanPath::ORDINARY && !program) {
			auto callback = path == ScanPath::LOOKUP ? get.function.get_lookup_scan : get.function.get_staged_scan;
			if (inputs.required.sample_scan_input || inputs.environment.topology.hosts != 1 || !callback ||
			    !get.bind_data) {
				return false;
			}
			auto &facts = get.function.get_scan_work ? inputs.sources.scan_work_states[get.function.get_scan_work]
			                                         : inputs.sources.staged_scan_states[callback];
			work.budget.CheckInterrupt();
			program = callback(inputs.context, get, facts);
			work.budget.CheckInterrupt();
			inputs.validate();
			if (!program) {
				return false;
			}
		}
		if (get.function.get_partition_info ||
		    (path == ScanPath::ORDINARY && inputs.sources.NativeRowGroupWorkers(get) > 1)) {
			properties.partition_source.source = optional_idx(inputs.expression.index);
			partitions.resize(outputs.GetColumnCount());
			while (next < outputs.GetColumnCount()) {
				work.Step();
				partitions[outputs.GetTarget(next)] = optional_idx(next);
				++next;
			}
			properties.partition_source.columns = partitions;
		}
		const auto &required = inputs.required.single_value_partitions;
		if (required.empty()) {
			return true;
		}
		if (path != ScanPath::ORDINARY || !get.function.get_partition_data) {
			return false;
		}
		while (positions.size() < required.size()) {
			work.Step();
			auto position = outputs.FindSource(required[positions.size()]);
			if (!position.IsValid()) {
				return false;
			}
			positions.push_back(position.GetIndex());
		}
		if (!checked && !PhysicalPlanGenerator::HasSingleValuePartitions(inputs.context, get, positions)) {
			return false;
		}
		work.budget.CheckInterrupt();
		checked = true;
		properties.single_value_partitions = required;
		return true;
	}
	bool Quote(const RequestCostInputs &inputs, CostInput &cost,
	           shared_ptr<const FamilyParameters> &parameters) override {
		const auto &get = inputs.memo.GetOperatorSnapshot(inputs.expression).GetOperator().Cast<LogicalGet>();
		auto &work = inputs.work;
		if (program) {
			cost.scan_work = program->work;
			parameters = FreezeParameters(program);
			return true;
		}
		if (inputs.environment.topology.hosts == 1 && get.function.get_scan_work && get.bind_data) {
			work.budget.CheckInterrupt();
			auto observed = get.function.get_scan_work(inputs.context, get,
			                                           inputs.sources.scan_work_states[get.function.get_scan_work]);
			work.budget.CheckInterrupt();
			inputs.validate();
			if (observed) {
				cost.scan_work = *observed;
			}
		}
		if (!cost.scan_work) {
			PrepareScanStringWork(cost, inputs.expression, get, inputs.environment, work, strings, inputs);
			PrepareOptionalScanWork(cost, get, work, pruning, inputs);
		}
		return true;
	}

private:
	const ScanPath path;
	shared_ptr<const TableScanPlan> program;
	vector<optional_idx> partitions;
	idx_t next = 0;
	vector<idx_t> positions;
	bool checked = false;
	unique_ptr<ScanStringProgress> strings;
	unique_ptr<ScanPruningProgress> pruning;
};

class ScanPricing final : public CostProgram {
public:
	ScanPricing(ScanPath path, idx_t nodes) : path(path), nodes(nodes) {
	}
	unique_ptr<RequestCostTask> StartRequest() const override {
		return make_uniq<ScanRequest>(path);
	}
	double ExpressionWork(const CostInput &cost) const override {
		// Pushed predicates are priced on source rows, independently of selected output.
		double work = nodes ? MinValue(std::numeric_limits<double>::max(), double(nodes) * cost.output.local_rows)
		                    : cost.extra_cpu_work;
		if (path == ScanPath::ORDINARY && !cost.scan_work && cost.output.local_rows == 0) {
			return MaxValue(work, 1.0);
		}
		return work;
	}

private:
	const ScanPath path;
	const idx_t nodes;
};
} // namespace
shared_ptr<const CostProgram> ScanCost(ScanPath path, const NativeScalarProperties &scalar) {
	return make_shared_ptr<const ScanPricing>(path, scalar.node_count);
}
} // namespace cbo
} // namespace duckdb
