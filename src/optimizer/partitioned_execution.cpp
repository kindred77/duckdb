#include "duckdb/optimizer/partitioned_execution.hpp"

#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/planner/operator/list.hpp"
#include "duckdb/planner/logical_operator_deep_copy.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/function/partition_stats.hpp"
#include "duckdb/common/value_operations/value_operations.hpp"

namespace duckdb {

PartitionedExecution::PartitionedExecution(Optimizer &optimizer_p, unique_ptr<LogicalOperator> &root_p)
    : optimizer(optimizer_p), root(root_p),
      num_threads(TaskScheduler::GetScheduler(optimizer.context).NumberOfThreads()) {
}

bool PartitionedExecution::CanPartitionWindow(const LogicalWindow &window) {
	if (window.expressions.empty() || window.expressions[0]->GetExpressionClass() != ExpressionClass::BOUND_WINDOW) {
		return false;
	}
	const auto &first = window.expressions[0]->Cast<BoundWindowExpression>();
	if (first.Partitions().empty()) {
		return false;
	}
	for (idx_t i = 1; i < window.expressions.size(); i++) {
		if (window.expressions[i]->GetExpressionClass() != ExpressionClass::BOUND_WINDOW ||
		    !first.PartitionsAreEquivalent(window.expressions[i]->Cast<BoundWindowExpression>())) {
			return false;
		}
	}
	return true;
}

struct PartitionedExecutionConfig {
	//! Maximum number of columns to try to use for splitting ranges
	static constexpr idx_t MAXIMUM_COLUMNS = 3;
	//! Minimum number of row groups per thread per partition to split on
	static constexpr idx_t MIN_ROW_GROUPS_PER_THREAD_PER_PARTITION = 32;
	//! Maximum overlap (as fraction of partition size) that we allow for a split
	static constexpr double MAX_OVERLAP_RATIO = 0.1;
	//! Minimum result cardinality before we even consider splitting
	static constexpr idx_t MINIMUM_RESULT_CARDINALITY = 4194304;
};

struct PartitionedExecutionColumn {
	explicit PartitionedExecutionColumn(idx_t original_idx_p, const Expression &expr,
	                                    OrderType order_type_p = OrderType::ASCENDING)
	    : original_idx(original_idx_p), column_binding(expr.Cast<BoundColumnRefExpression>().Binding()),
	      order_type(order_type_p) {
	}

	idx_t original_idx;
	ColumnBinding column_binding;
	OrderType order_type;
	ColumnIndex column_index;
	StorageIndex storage_index;
};

static bool PartitionedExecutionGetColumns(const LogicalOperator &op, vector<PartitionedExecutionColumn> &columns) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
		const auto &agg = op.Cast<LogicalAggregate>();
		if (agg.grouping_sets.size() > 1 || !agg.grouping_functions.empty() || agg.groups.empty()) {
			return false; // Only regular grouped aggregations
		}
		for (idx_t group_index = 0; group_index < agg.groups.size(); group_index++) {
			auto &group = agg.groups[group_index];
			if (group->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
				columns.emplace_back(group_index, *group); // We can partition on any colref
			}
		}
		return true;
	}
	case LogicalOperatorType::LOGICAL_ORDER_BY: {
		const auto &order = op.Cast<LogicalOrder>();
		for (auto &order_by_node : order.orders) {
			if (order_by_node.expression->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				break; // Have to break on the first non-colref
			}
			columns.emplace_back(columns.size(), *order_by_node.expression, order_by_node.type);
		}
		return true;
	}
	case LogicalOperatorType::LOGICAL_WINDOW: {
		if (!PartitionedExecution::CanPartitionWindow(op.Cast<LogicalWindow>())) {
			return false;
		}
		const auto &partitions = op.expressions[0]->Cast<BoundWindowExpression>().Partitions();
		for (idx_t i = 0; i < partitions.size(); i++) {
			if (partitions[i]->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
				columns.emplace_back(i, *partitions[i]);
			}
		}
		return true;
	}
	default:
		return false;
	}
}

static vector<PartitionedExecutionColumn>::iterator
PartitionedExecutionHandleColumnRemoval(const LogicalOperatorType type, vector<PartitionedExecutionColumn> &columns,
                                        vector<PartitionedExecutionColumn>::iterator &it) {
	switch (type) {
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
	case LogicalOperatorType::LOGICAL_WINDOW:
		return columns.erase(it); // We can partition on any colref so we can freely remove any
	case LogicalOperatorType::LOGICAL_ORDER_BY:
		columns.erase(it, columns.end()); // Have to remove from the first non-colref onward
		return columns.end();
	default:
		throw NotImplementedException("PartitionedExecutionHandleColumnRemoval for %s", EnumUtil::ToString(type));
	}
}

bool PartitionedExecution::CanTraceInput(LogicalOperatorType type, idx_t child_count) {
	return (type == LogicalOperatorType::LOGICAL_GET && child_count == 0) ||
	       ((type == LogicalOperatorType::LOGICAL_PROJECTION || type == LogicalOperatorType::LOGICAL_FILTER) &&
	        child_count == 1);
}

struct PartitionTraceProgress {
	idx_t input = 1;
	idx_t column = 0;
	bool started = false;
};

static optional_ptr<const LogicalGet>
PartitionedExecutionTraceColumns(const vector<reference<const LogicalOperator>> &chain,
                                 vector<PartitionedExecutionColumn> &columns,
                                 const std::function<ColumnBinding(idx_t, const ColumnBinding &)> &map_child_column,
                                 const std::function<void()> &checkpoint, PartitionTraceProgress &progress) {
	if (chain.size() < 2) {
		return nullptr;
	}
	const auto type = chain[0].get().type;
	auto &input = progress.input;
	for (; input < chain.size(); input++) {
		if (!progress.started && checkpoint) {
			checkpoint();
		}
		progress.started = true;
		const auto &op = chain[input].get();
		if (!PartitionedExecution::CanTraceInput(op.type, input + 1 < chain.size() ? 1 : 0)) {
			return nullptr;
		}
		if (map_child_column) {
			for (; progress.column < columns.size(); progress.column++) {
				auto &column = columns[progress.column];
				column.column_binding = map_child_column(input - 1, column.column_binding);
			}
		}
		progress.started = false;
		progress.column = 0;
		if (op.type == LogicalOperatorType::LOGICAL_GET) {
			break;
		}
		if (op.type == LogicalOperatorType::LOGICAL_PROJECTION) {
			const auto &projection = op.Cast<LogicalProjection>();
			for (auto it = columns.begin(); it != columns.end();) {
				const auto &expression = *projection.expressions.at(it->column_binding.column_index.GetIndex());
				if (expression.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
					it->column_binding = expression.Cast<BoundColumnRefExpression>().Binding();
					it++;
				} else {
					it = PartitionedExecutionHandleColumnRemoval(type, columns, it);
				}
			}
		}
	}
	const auto &last = chain.back().get();
	if (last.type != LogicalOperatorType::LOGICAL_GET) {
		return nullptr;
	}
	const auto &get = last.Cast<LogicalGet>();
	if ((!get.function.statistics && !get.function.statistics_extended) || !get.function.get_partition_stats) {
		return nullptr;
	}
	const auto &column_ids = get.GetColumnIds();
	for (auto it = columns.begin(); it != columns.end();) {
		it->column_index = column_ids.at(it->column_binding.column_index.GetIndex());
		if (get.TryGetStorageIndex(it->column_index, it->storage_index)) {
			it++;
		} else {
			it = PartitionedExecutionHandleColumnRemoval(type, columns, it);
		}
	}
	return get;
}

static vector<reference<const LogicalOperator>> PartitionedExecutionInputChain(const LogicalOperator &op) {
	vector<reference<const LogicalOperator>> result {op};
	optional_ptr<const LogicalOperator> current = op;
	while (current->children.size() == 1) {
		current = *current->children[0];
		if (!PartitionedExecution::CanTraceInput(current->type, current->children.size())) {
			return {};
		}
		result.emplace_back(*current);
		if (current->type == LogicalOperatorType::LOGICAL_GET) {
			break;
		}
	}
	return result;
}

static bool PartitionedExecutionCanUseStats(const unique_ptr<BaseStatistics> &stats) {
	if (!stats || stats->CanHaveNull()) {
		return false; // No stats or contains NULL
	}

	switch (stats->GetStatsType()) {
	case StatisticsType::NUMERIC_STATS:
		return NumericStats::HasMinMax(*stats);
	case StatisticsType::BIGNUM_STATS:
		return BignumStats::HasMinMax(*stats);
	case StatisticsType::STRING_STATS:
		// Let's not mess with BLOB for now
		if (stats->GetType() != LogicalType::VARCHAR) {
			return false;
		}
		if (!StringStats::HasMinMax(*stats)) {
			return false;
		}
		// Truncated multibyte UTF-8 sequences produce invalid string bytes in min/max; skip those row groups
		return Value::StringIsValid(StringStats::Min(*stats)) && Value::StringIsValid(StringStats::Max(*stats));
	default:
		return false; // Only numeric/string supported for now
	}
}

static bool PartitionedExecutionMinMaxEqual(const BaseStatistics &stats) {
	Value min;
	Value max;
	switch (stats.GetStatsType()) {
	case StatisticsType::NUMERIC_STATS:
		min = NumericStats::Min(stats);
		max = NumericStats::Max(stats);
		break;
	case StatisticsType::BIGNUM_STATS:
		min = BignumStats::Min(stats);
		max = BignumStats::Max(stats);
		break;
	case StatisticsType::STRING_STATS:
		min = Value::BLOB_RAW(StringStats::Min(stats));
		max = Value::BLOB_RAW(StringStats::Max(stats));
		break;
	default:
		throw NotImplementedException("PartitionedExecutionMinMaxEqual for %s",
		                              EnumUtil::ToString(stats.GetStatsType()));
	}
	return min == max;
}

static void PartitionedExecutionHandleGlobalStats(Optimizer &optimizer, const LogicalOperator &op,
                                                  const LogicalGet &get, vector<PartitionedExecutionColumn> &columns) {
	for (auto it = columns.begin(); it != columns.end();) {
		unique_ptr<BaseStatistics> stats;
		if (get.function.statistics_extended) {
			TableFunctionGetStatisticsInput stats_input(get.bind_data.get(), it->column_index);
			stats = get.function.statistics_extended(optimizer.context, stats_input);
		} else {
			stats = get.function.statistics(optimizer.context, get.bind_data.get(), it->column_index.GetPrimaryIndex());
		}
		if (!PartitionedExecutionCanUseStats(stats)) {
			it = PartitionedExecutionHandleColumnRemoval(op.type, columns, it);
		} else if (PartitionedExecutionMinMaxEqual(*stats)) {
			it = columns.erase(it); // This column will never matter
		} else {
			it++;
		}
	}
}

struct PartitionedExecutionStatsNode {
	PartitionedExecutionStatsNode(Value &&val_p, int64_t count_delta_p)
	    : val(std::move(val_p)), count_delta(count_delta_p) {
	}
	Value val;
	int64_t count_delta;

	friend bool operator<(const PartitionedExecutionStatsNode &lhs, const PartitionedExecutionStatsNode &rhs) {
		if (lhs.val != rhs.val) {
			return lhs.val < rhs.val; // Not equal, just return comparison
		}
		return lhs.count_delta > rhs.count_delta; // Add start of row groups first
	}
};

static void PartitionedExecutionAddStatsNodes(const BaseStatistics &stats, const idx_t count,
                                              vector<PartitionedExecutionStatsNode> &stats_nodes) {
	Value min;
	Value max;
	switch (stats.GetStatsType()) {
	case StatisticsType::NUMERIC_STATS:
		min = NumericStats::Min(stats);
		max = NumericStats::Max(stats);
		break;
	case StatisticsType::BIGNUM_STATS:
		min = BignumStats::Min(stats);
		max = BignumStats::Max(stats);
		break;
	case StatisticsType::STRING_STATS:
		min = StringStats::Min(stats);
		max = StringStats::Max(stats);
		break;
	default:
		throw NotImplementedException("PartitionedExecutionAddStatsNodes for %s",
		                              EnumUtil::ToString(stats.GetStatsType()));
	}

	stats_nodes.emplace_back(std::move(min), NumericCast<int64_t>(count));
	stats_nodes.emplace_back(std::move(max), -NumericCast<int64_t>(count));
}

struct PartitionStatsProgress {
	vector<vector<PartitionedExecutionStatsNode>> columns;
	vector<PartitionedExecutionStatsNode> nodes;
	idx_t last_start = 0;
	idx_t first_end = 1;
	bool overlap = true;

	void Collect(const LogicalOperator &op, vector<PartitionedExecutionColumn> &keys,
	             const vector<PartitionStatistics> &stats, const std::function<void()> &checkpoint) {
		while (columns.size() < keys.size() && columns.size() < PartitionedExecutionConfig::MAXIMUM_COLUMNS) {
			auto it = keys.begin() + columns.size();
			nodes.reserve(stats.size() * 2);
			auto partition = nodes.size() / 2;
			for (; partition < stats.size(); partition++) {
				if (checkpoint) {
					checkpoint();
				}
				const auto &ps = stats[partition];
				if (!ps.partition_row_group) {
					break;
				}
				const auto column_stats = ps.partition_row_group->GetColumnStatistics(it->storage_index);
				if (!PartitionedExecutionCanUseStats(column_stats)) {
					break;
				}
				PartitionedExecutionAddStatsNodes(*column_stats, ps.count, nodes);
				if (checkpoint && overlap && partition) {
					if (nodes[last_start].val < nodes[2 * partition].val) {
						last_start = 2 * partition;
					}
					if (nodes[2 * partition + 1].val < nodes[first_end].val) {
						first_end = 2 * partition + 1;
					}
					overlap = nodes[last_start].val <= nodes[first_end].val;
				}
			}
			if (partition == stats.size()) {
				// With every start before every end, Grow can only produce one range.
				if (checkpoint && overlap) {
					columns.emplace_back();
				} else {
					columns.emplace_back(std::move(nodes));
				}
			} else {
				PartitionedExecutionHandleColumnRemoval(op.type, keys, it);
			}
			nodes.clear();
			last_start = 0;
			first_end = 1;
			overlap = true;
		}
		while (keys.size() > columns.size()) {
			keys.pop_back();
		}
	}
};

// A stopped std::sort comparator cannot restore the partially permuted input.
// Merge one node per checkpoint and keep the two read positions until the run is complete.
struct PartitionSortProgress {
	idx_t next = 1;
	bool separate = false;
	vector<idx_t> ends;
	vector<idx_t> separate_ends;
	idx_t run = 0;
	idx_t left = 0;
	idx_t right = 0;
	vector<PartitionedExecutionStatsNode> merged;

	void Sort(vector<PartitionedExecutionStatsNode> &nodes, const std::function<void()> &checkpoint) {
		if (!checkpoint) {
			std::sort(nodes.begin(), nodes.end());
			return;
		}
		// Row groups often arrive in key order. Only allocate merge storage after finding a descent.
		const auto count = nodes.size();
		auto endpoint = [&](idx_t pos) -> PartitionedExecutionStatsNode & {
			return nodes[pos < count / 2 ? pos * 2 : (pos - count / 2) * 2 + 1];
		};
		if (next < count) {
			// Count runs in both layouts. Each original pair already has its start before its end.
			for (; next < count; next++) {
				checkpoint();
				if (next % 2 == 0 && nodes[next] < nodes[next - 1]) {
					ends.push_back(next);
				}
				if (endpoint(next) < endpoint(next - 1)) {
					separate_ends.push_back(next);
				}
			}
			// A separated layout needs a merge to put the endpoints back in physical order.
			if (!separate_ends.empty() && separate_ends.size() < ends.size()) {
				separate = true;
				ends.swap(separate_ends);
			}
			vector<idx_t>().swap(separate_ends);
			if (ends.empty()) {
				return;
			}
			ends.push_back(count);
			merged.reserve(count);
		}
		auto at = [&](idx_t pos) -> PartitionedExecutionStatsNode & {
			return separate ? endpoint(pos) : nodes[pos];
		};
		while (ends.size() > 1) {
			while (run < ends.size()) {
				const auto middle = ends[run];
				const auto end = run + 1 < ends.size() ? ends[run + 1] : middle;
				if (!right) {
					left = merged.size();
					right = middle;
				}
				while (merged.size() < end) {
					checkpoint();
					const bool take_left = right == end || (left < middle && at(left) < at(right));
					merged.emplace_back(std::move(at(take_left ? left++ : right++)));
				}
				// Reuse the consumed prefix for the next pass, including an unpaired final run.
				ends[run / 2] = end;
				right = 0;
				run += 2;
			}
			ends.resize(run / 2);
			nodes.swap(merged);
			separate = false;
			merged.clear();
			run = 0;
		}
	}
};

struct PartitionedExecutionRange {
	Value min;
	Value max;
	idx_t overlap;
	idx_t count;
};

struct PartitionRangeProgress {
	struct Cursor {
		idx_t pos = 0;
		int64_t overlap = 0;
		idx_t count = 0;
		double ratio = 1;

		void Advance(const vector<PartitionedExecutionStatsNode> &nodes, const std::function<void()> &checkpoint) {
			if (checkpoint) {
				checkpoint();
			}
			const auto delta = nodes[pos++].count_delta;
			overlap += delta;
			D_ASSERT(overlap >= 0);
			if (delta > 0) {
				count += NumericCast<idx_t>(delta);
			}
			ratio = count ? static_cast<double>(overlap) / static_cast<double>(count) : 1;
		}
	};

	enum class Phase { MINIMUM, OVERLAP, LOOK_AHEAD, EXTEND, DRAIN, REMAINDER };
	Phase phase = Phase::MINIMUM;
	Cursor current;
	Cursor probe;
	idx_t lowest = 0;
	double lowest_ratio = 1;
	idx_t start = 0;
	vector<PartitionedExecutionRange> ranges;

	void Grow(const vector<PartitionedExecutionStatsNode> &nodes, idx_t num_threads,
	          const std::function<void()> &checkpoint) {
		const auto min_groups = num_threads * PartitionedExecutionConfig::MIN_ROW_GROUPS_PER_THREAD_PER_PARTITION;
		const auto minimum = min_groups * DEFAULT_ROW_GROUP_SIZE;
		while (start < nodes.size()) {
			if (phase == Phase::MINIMUM) {
				while (current.pos < nodes.size() && current.count < minimum) {
					current.Advance(nodes, checkpoint);
				}
				phase = Phase::OVERLAP;
			}
			if (phase == Phase::OVERLAP) {
				while (current.pos < nodes.size() && current.ratio > PartitionedExecutionConfig::MAX_OVERLAP_RATIO) {
					current.Advance(nodes, checkpoint);
				}
				probe = current;
				lowest = current.pos;
				lowest_ratio = current.ratio;
				phase = current.ratio == 0 ? Phase::REMAINDER : Phase::LOOK_AHEAD;
			}
			if (phase == Phase::LOOK_AHEAD) {
				// Probe at most half a minimum partition beyond the first acceptable overlap.
				while (probe.pos < nodes.size() && probe.count < current.count + minimum / 2) {
					probe.Advance(nodes, checkpoint);
					if (probe.ratio < lowest_ratio) {
						lowest = probe.pos;
						lowest_ratio = probe.ratio;
					}
				}
				phase = Phase::EXTEND;
			}
			if (phase == Phase::EXTEND) {
				while (current.pos < lowest) {
					current.Advance(nodes, checkpoint);
				}
				phase = current.ratio == 0 ? Phase::REMAINDER : Phase::DRAIN;
			}
			if (phase == Phase::DRAIN) {
				while (current.pos < nodes.size() && nodes[current.pos].count_delta <= 0) {
					current.Advance(nodes, checkpoint);
				}
				phase = Phase::REMAINDER;
			}
			if (nodes.size() - current.pos < min_groups / 2) {
				while (current.pos < nodes.size()) {
					current.Advance(nodes, checkpoint);
				}
			}
			PartitionedExecutionRange range;
			if (start) {
				range.min = nodes[start].val;
			}
			if (current.pos != nodes.size()) {
				range.max = nodes[current.pos].val;
			}
			range.overlap = NumericCast<idx_t>(current.overlap);
			range.count = current.count;
			ranges.emplace_back(std::move(range));
			start = current.pos;
			current.count = 0;
			current.ratio = 1;
			phase = Phase::MINIMUM;
		}
	}
};

struct PartitionSelectionProgress {
	PartitionStatsProgress stats;
	PartitionSortProgress sort;
	PartitionRangeProgress grow;
	idx_t column = 0;
	idx_t best = 0;
	vector<PartitionedExecutionRange> ranges;
	bool sorted = false;

	void Compute(const LogicalOperator &op, vector<PartitionedExecutionColumn> &columns,
	             const vector<PartitionStatistics> &partitions, idx_t threads,
	             const std::function<void()> &checkpoint) {
		stats.Collect(op, columns, partitions, checkpoint);
		for (; column < columns.size(); column++) {
			auto &nodes = stats.columns[column];
			if (!sorted) {
				sort.Sort(nodes, checkpoint);
				sorted = true;
			}
			grow.Grow(nodes, threads, checkpoint);
			if (grow.ranges.size() > ranges.size()) {
				best = column;
				ranges = std::move(grow.ranges);
			}
			sort = PartitionSortProgress();
			grow = PartitionRangeProgress();
			sorted = false;
		}
		if (!columns.empty() && columns[best].order_type == OrderType::DESCENDING) {
			std::reverse(ranges.begin(), ranges.end());
		}
	}
};

enum class PartitionedExecutionStatsType : uint8_t { MIN, MAX };

ExpressionType PartitionedExecutionGetExpressionType(PartitionedExecutionStatsType stats_type,
                                                     const bool is_last_column) {
	// We always have to be inclusive for either the min or the max, we choose to be inclusive for the max
	// Furthermore, we have to be inclusive for any column that's not the last column
	switch (stats_type) {
	case PartitionedExecutionStatsType::MIN:
		return ExpressionType::COMPARE_GREATERTHANOREQUALTO;
	case PartitionedExecutionStatsType::MAX:
		return is_last_column ? ExpressionType::COMPARE_LESSTHAN : ExpressionType::COMPARE_LESSTHANOREQUALTO;
	default:
		throw NotImplementedException("PartitionedExecutionGetExpressionType for PartitionedExecutionStatsType");
	}
}

void PartitionedExecutionSplitPipeline(Optimizer &optimizer, unique_ptr<LogicalOperator> &root,
                                       unique_ptr<LogicalOperator> &op,
                                       const vector<PartitionedExecutionColumn> &columns, const idx_t &range_col_idx,
                                       const vector<PartitionedExecutionRange> &ranges) {
	vector<unique_ptr<LogicalOperator>> children;
	for (const auto &range : ranges) {
		LogicalOperatorDeepCopy deep_copy(optimizer.binder, nullptr);
		unique_ptr<LogicalOperator> copy;
		try {
			copy = deep_copy.DeepCopy(op);
		} catch (NotImplementedException &) {
			return; // Cannot copy this operator
		}

		// Do this again for the copied plan so we can get the new column bindings
		vector<PartitionedExecutionColumn> copy_columns;
		if (!PartitionedExecutionGetColumns(*copy, copy_columns) || copy_columns.empty()) {
			throw InternalException("PartitionedExecutionSplitPipeline failed");
		}

		// Create filter operator
		unique_ptr<LogicalOperator> filter = make_uniq<LogicalFilter>();
		auto selected =
		    std::find_if(copy_columns.begin(), copy_columns.end(), [&](const PartitionedExecutionColumn &col) {
			    return col.original_idx == columns[range_col_idx].original_idx;
		    });
		if (selected == copy_columns.end()) {
			throw InternalException("PartitionedExecutionSplitPipeline lost the range column");
		}
		const auto &column = *selected;

		// Create lower bound filter
		if (!range.min.IsNull()) {
			filter->expressions.emplace_back(BoundComparisonExpression::Create(
			    ExpressionType::COMPARE_GREATERTHANOREQUALTO,
			    make_uniq<BoundColumnRefExpression>(range.min.type(), column.column_binding),
			    make_uniq<BoundConstantExpression>(range.min)));
		}

		// Create upper bound filter
		if (!range.max.IsNull()) {
			filter->expressions.emplace_back(BoundComparisonExpression::Create(
			    ExpressionType::COMPARE_LESSTHAN,
			    make_uniq<BoundColumnRefExpression>(range.max.type(), column.column_binding),
			    make_uniq<BoundConstantExpression>(range.max)));
		}

		// Add the filter under the operator
		filter->children.emplace_back(std::move(copy->children[0]));
		copy->children[0] = std::move(filter);

		// Now push it down
		FilterPushdown filter_pushdown(optimizer);
		copy = filter_pushdown.Rewrite(std::move(copy));

		// Add cardinality estimates for these GETs
		reference<LogicalOperator> get = *copy;
		while (!get.get().children.empty()) {
			get = *get.get().children[0];
		}

		if (get.get().type == LogicalOperatorType::LOGICAL_EMPTY_RESULT) {
			continue; // Range incompatible with existing filters - skip
		}

		get.get().SetEstimatedCardinality(range.count);

		// Add it the children for the union
		children.emplace_back(std::move(copy));
	}

	if (children.size() < 2) {
		return; // Less than two ranges were compatible with existing filters, bail
	}

	// Replace operator with union
	const auto old_bindings = op->GetColumnBindings();
	op = make_uniq<LogicalSetOperation>(optimizer.binder.GenerateTableIndex(), old_bindings.size(), std::move(children),
	                                    LogicalOperatorType::LOGICAL_UNION, true,
	                                    op->type != LogicalOperatorType::LOGICAL_ORDER_BY);
	const auto new_bindings = op->GetColumnBindings();

	// Fix up column bindings
	ColumnBindingReplacer replacer;
	for (idx_t col_idx = 0; col_idx < old_bindings.size(); col_idx++) {
		replacer.replacement_bindings.emplace_back(old_bindings[col_idx], new_bindings[col_idx]);
	}
	replacer.stop_operator = op.get();
	replacer.VisitOperator(*root);
}

struct PartitionedExecutionInfo {
	vector<PartitionedExecutionColumn> columns;
	idx_t range_col_idx;
	vector<PartitionedExecutionRange> ranges;
};

struct PartitionedExecution::RangeProgress {
	vector<PartitionedExecutionColumn> columns;
	PartitionTraceProgress trace;
	vector<PartitionStatistics> partitions;
	idx_t checked = 0;
	idx_t threads = 0;
	PartitionSelectionProgress selection;
	unique_ptr<PartitionedExecutionInfo> info;
	OrderPartitionInfo result;
};

static unique_ptr<PartitionedExecutionInfo>
PartitionedExecutionGetSplitInfo(Optimizer &optimizer, const vector<reference<const LogicalOperator>> &chain,
                                 idx_t cardinality, idx_t num_threads,
                                 const std::function<ColumnBinding(idx_t, const ColumnBinding &)> &map_child_column,
                                 const std::function<void()> &checkpoint, PartitionedExecution::RangeProgress &state) {
	auto &columns = state.columns;
	if (!state.threads) {
		if (checkpoint) {
			checkpoint();
		}
		if (chain.empty() || cardinality < PartitionedExecutionConfig::MINIMUM_RESULT_CARDINALITY) {
			return nullptr;
		}

		const auto &op = chain[0].get();
		state.threads = num_threads;
		if (!PartitionedExecutionGetColumns(op, columns) || columns.empty()) {
			return nullptr;
		}
	}
	const auto &op = chain[0].get();
	if (state.partitions.empty()) {
		auto get = PartitionedExecutionTraceColumns(chain, columns, map_child_column, checkpoint, state.trace);
		if (!get || columns.empty()) {
			return nullptr;
		}

		// Check global stats first before getting partition stats
		PartitionedExecutionHandleGlobalStats(optimizer, op, *get, columns);
		if (columns.empty()) {
			return nullptr;
		}

		if (op.type == LogicalOperatorType::LOGICAL_ORDER_BY) {
			// Can't pick any arbitrary column for ORDER BY as we have to respect order, reduce columns down to 1
			while (columns.size() > 1) {
				columns.pop_back();
			}
		}

		GetPartitionStatsInput input(get->function, get->bind_data.get());
		state.partitions = get->function.get_partition_stats(optimizer.context, input);
		if (state.partitions.size() <= 1) {
			return nullptr;
		}
	}
	if (checkpoint) {
		for (; state.checked < state.partitions.size(); state.checked++) {
			checkpoint();
		}
	}
	auto &selection = state.selection;
	selection.Compute(op, columns, state.partitions, state.threads, checkpoint);
	if (selection.ranges.size() < 2) {
		return nullptr;
	}
	return make_uniq<PartitionedExecutionInfo>(
	    PartitionedExecutionInfo {std::move(columns), selection.best, std::move(selection.ranges)});
}

unique_ptr<PartitionedExecutionInfo> PartitionedExecution::GetSplitInfo(LogicalOperator &op,
                                                                        const std::function<void()> &checkpoint) {
	if (checkpoint) {
		checkpoint();
	}
	const auto cardinality = op.EstimateCardinality(optimizer.context);
	if (cardinality < PartitionedExecutionConfig::MINIMUM_RESULT_CARDINALITY ||
	    (op.type != LogicalOperatorType::LOGICAL_ORDER_BY &&
	     op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY &&
	     op.type != LogicalOperatorType::LOGICAL_WINDOW)) {
		return nullptr;
	}
	RangeProgress state;
	return PartitionedExecutionGetSplitInfo(optimizer, PartitionedExecutionInputChain(op), cardinality, num_threads, {},
	                                        checkpoint, state);
}

OrderPartitionInfo PartitionedExecution::GetOrderPartitions(LogicalOperator &op,
                                                            const std::function<void()> &checkpoint) {
	if (op.type != LogicalOperatorType::LOGICAL_ORDER_BY) {
		return {};
	}
	return GetRangePartitions(op, checkpoint);
}

static OrderPartitionInfo PartitionedExecutionRangeResult(const unique_ptr<PartitionedExecutionInfo> &info,
                                                          OrderPartitionInfo &result,
                                                          const std::function<void()> &checkpoint) {
	if (!info) {
		return {};
	}
	const auto &column = info->columns[info->range_col_idx];
	result.key_index = column.original_idx;
	for (idx_t i = result.row_counts.size(); i < info->ranges.size(); i++) {
		const auto &range = info->ranges[column.order_type == OrderType::DESCENDING ? info->ranges.size() - 1 - i : i];
		if (checkpoint) {
			checkpoint();
		}
		if (!range.min.IsNull()) {
			result.boundaries.push_back(range.min);
		}
		result.row_counts.push_back(range.count);
		result.overlaps.push_back(range.overlap);
	}
	vector<Value> distinct;
	for (auto &boundary : result.boundaries) {
		if (!distinct.empty() && ValueOperations::NotDistinctFrom(distinct.back(), boundary)) {
			continue;
		}
		if (!distinct.empty() && !ValueOperations::LessThan(distinct.back(), boundary)) {
			return {};
		}
		distinct.push_back(std::move(boundary));
	}
	if (distinct.size() != result.boundaries.size()) {
		result.row_counts.clear();
		result.overlaps.clear();
	}
	result.boundaries = std::move(distinct);
	return std::move(result);
}

OrderPartitionInfo PartitionedExecution::GetRangePartitions(LogicalOperator &op,
                                                            const std::function<void()> &checkpoint) {
	if (op.type != LogicalOperatorType::LOGICAL_ORDER_BY &&
	    op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY &&
	    op.type != LogicalOperatorType::LOGICAL_WINDOW) {
		return {};
	}
	OrderPartitionInfo result;
	return PartitionedExecutionRangeResult(GetSplitInfo(op, checkpoint), result, checkpoint);
}

OrderPartitionInfo PartitionedExecution::GetRangePartitions(
    Optimizer &optimizer, const vector<reference<const LogicalOperator>> &chain, idx_t cardinality,
    const std::function<ColumnBinding(idx_t, const ColumnBinding &)> &map_child_column,
    const std::function<void()> &checkpoint, shared_ptr<RangeProgress> &progress) {
	if (!progress) {
		progress = make_shared_ptr<RangeProgress>();
	}
	if (!progress->info) {
		progress->info = PartitionedExecutionGetSplitInfo(
		    optimizer, chain, cardinality, TaskScheduler::GetScheduler(optimizer.context).NumberOfThreads(),
		    map_child_column, checkpoint, *progress);
	}
	auto result = PartitionedExecutionRangeResult(progress->info, progress->result, checkpoint);
	progress.reset();
	return result;
}

void PartitionedExecution::Optimize(unique_ptr<LogicalOperator> &op) {
	for (auto &child : op->children) {
		Optimize(child);
	}
	auto info = GetSplitInfo(*op, {});
	if (info) {
		PartitionedExecutionSplitPipeline(optimizer, root, op, info->columns, info->range_col_idx, info->ranges);
	}
}

} // namespace duckdb
