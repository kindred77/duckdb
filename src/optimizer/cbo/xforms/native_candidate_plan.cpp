#include "duckdb/optimizer/partitioned_execution.hpp"
#include "duckdb/optimizer/empty_result_pullup.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/optimizer/group_by_top_key.hpp"
#include "duckdb/optimizer/common_subplan_optimizer.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/function/table/table_scan.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/optimizer/row_number_rewriter.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/optimizer/cbo/xforms/native_candidate_plan.hpp"
#include "duckdb/optimizer/cbo/search/memo_expression_handle.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/common/value_operations/value_operations.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/logical_operator_repeatability.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include <limits>

namespace duckdb {

namespace {
struct RowNumberGenerationExhausted {};
struct TopKeyGenerationExhausted {};

bool CheckSharedOutputs(const vector<ColumnBinding> &actual, const vector<ColumnBinding> &expected, idx_t &position,
                        const std::function<bool()> &checkpoint) {
	if (actual.size() != expected.size()) {
		return false;
	}
	while (position < actual.size()) {
		if (!checkpoint() || actual[position] != expected[position]) {
			return false;
		}
		position++;
	}
	return true;
}

bool CanShareInput(const NativeOperatorSnapshot &snapshot, SearchBudget &budget) {
	auto checkpoint = [&]() {
		return budget.TryConsumeWork(SearchWork::GENERATE);
	};
	if (!snapshot.IsLocalRewriteSafe(checkpoint)) {
		return false;
	}
	try {
		const auto &scalar = snapshot.GetScalarProperties([&]() {
			if (!checkpoint()) {
				throw NativeCandidateBudgetExhausted();
			}
		});
		return scalar.supported_bindings && scalar.can_push_order && !scalar.has_expression_barrier &&
		       ClassifyLogicalOperatorLocalRepeatability(snapshot.GetOperator()) ==
		           LogicalOperatorRepeatability::REPEATABLE;
	} catch (const NativeCandidateBudgetExhausted &) {
		return false;
	}
}

} // namespace

struct NativeCandidatePlan::SharedScanProgress {
	struct Edge {
		GroupExpressionId parent;
		idx_t child;
		idx_t depth;
		bool has_producer;
	};
	vector<Edge> pending;
	idx_t height = 0;
	GroupExpressionId nested;
	bool independent = false;
	vector<GroupId> path;
	vector<GroupExpressionId> sources;
	bool joined = false;
	bool filtered = false;
	MemoExpressionHandle::InputProgress input;
	idx_t output = 0;

	idx_t order_position = 0;
	idx_t input_position = 0;
	column_binding_set_t ordering;

	bool CheckRanking(const NativeOperatorSnapshot &snapshot, SearchBudget &budget) {
		const auto &window = snapshot.GetOperator().Cast<LogicalWindow>();
		if (window.partition_limit.IsValid() || window.expressions.size() != 1) {
			return false;
		}
		const auto &expr = window.expressions.front()->Cast<BoundWindowExpression>();
		if (expr.OrderBy().empty() || !expr.Partitions().empty() || !expr.ArgOrders().empty()) {
			return false;
		}
		switch (expr.GetExpressionType()) {
		case ExpressionType::WINDOW_RANK:
		case ExpressionType::WINDOW_RANK_DENSE:
			return true;
		case ExpressionType::WINDOW_ROW_NUMBER:
			break;
		default:
			return false;
		}
		// Peers may exchange row numbers only if every input value is identical.
		const auto &inputs = snapshot.GetChildOutputBindings().front();
		for (; order_position < expr.OrderBy().size(); order_position++) {
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			const auto &key = *expr.OrderBy()[order_position].expression;
			if (key.GetExpressionType() == ExpressionType::BOUND_COLUMN_REF && key.GetReturnType().IsIntegral()) {
				ordering.insert(key.Cast<BoundColumnRefExpression>().Binding());
			}
		}
		for (; input_position < inputs.size(); input_position++) {
			if (!budget.TryConsumeWork(SearchWork::GENERATE) || !ordering.count(inputs[input_position])) {
				return false;
			}
		}
		order_position = input_position = 0;
		ordering.clear();
		return true;
	}

	bool Advance(const Memo &memo, GroupExpressionId source, idx_t branch, SearchBudget &budget,
	             unordered_set<TableIndex> &scan_tables, idx_t &nodes) {
		auto checkpoint = [&]() {
			return budget.TryConsumeWork(SearchWork::GENERATE);
		};
		if (pending.empty()) {
			pending.push_back({source, branch, 1, false});
		}
		while (!pending.empty()) {
			budget.CheckInterrupt();
			const auto edge = pending.back();
			bool has_producer = edge.has_producer;
			if (edge.depth >= memo.GetMaximumDepth() || nodes >= memo.GetMaximumNodes()) {
				return false;
			}
			const auto group = memo.GetChildGroups(edge.parent).at(edge.child);
			auto id = memo.TryGetOriginalRepresentativeExpressionId(group);
			if (!id.IsValid() || !memo.IsCurrentLogicalExpression(id, memo.GetLogicalExpressionIdentity(id))) {
				return false;
			}
			auto handle = MemoExpressionHandle::Attach(memo, group, id, budget, input,
			                                           MemoExpressionHandle::CollationMismatch::REJECT);
			if (!handle) {
				return false;
			}
			const auto &types = memo.GetOperatorSnapshot(edge.parent).GetChildOutputTypes().at(edge.child);
			const auto &bindings = memo.GetOriginalOutputBindings(group);
			const auto &actual = handle->GetOutputBindings();
			const auto &op_types = handle->GetOperator().types;
			if (actual.size() != bindings.size() || types.size() != bindings.size() ||
			    op_types.size() != types.size()) {
				return false;
			}
			while (output < types.size()) {
				if (!checkpoint() || actual[output] != bindings[output] ||
				    !op_types[output].EqualsIncludingCollation(types[output])) {
					return false;
				}
				output++;
			}
			if (!CanShareInput(memo.GetOperatorSnapshot(id), budget)) {
				return false;
			}
			auto &op = handle->GetOperator();
			if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				if (op.Cast<LogicalAggregate>().preserve_input_order) {
					return false;
				}

				for (auto &expr : op.expressions) {
					auto &agg = expr->Cast<BoundAggregateExpression>();
					if (agg.Function().GetOrderDependent() == AggregateOrderDependent::ORDER_DEPENDENT) {
						return false;
					}
				}
			}
			auto &children = memo.GetChildGroups(id);
			if (op.type == LogicalOperatorType::LOGICAL_GET) {
				auto &get = op.Cast<LogicalGet>();
				if (memo.HasMergedScan(id) || !children.empty() ||
				    !TableScanFunction::SupportsBindDataCopy(get.function) || !get.bind_data || get.bind_info ||
				    get.at_clause || get.dynamic_filters || get.extra_info.sample_options ||
				    get.table_filters.HasFilters() || get.has_pushed_projection ||
				    !get.scan_partition_indices.empty() || !get.parameters.empty() || !get.named_parameters.empty() ||
				    get.source_ordinality != OrdinalityType::WITHOUT_ORDINALITY) {
					return false;
				}
				auto &bind = get.bind_data->Cast<TableScanBindData>();
				if (bind.is_index_scan || bind.is_create_index || bind.order_options || bind.partitions_to_scan ||
				    bind.index_template || !bind.table.IsDuckTable()) {
					return false;
				}
				if (!scan_tables.insert(get.table_index).second) {
					return false;
				}
				sources.push_back(id);
				independent |= !has_producer;
			} else if (op.type == LogicalOperatorType::LOGICAL_DUMMY_SCAN ||
			           op.type == LogicalOperatorType::LOGICAL_EMPTY_RESULT) {
				if (!children.empty()) {
					return false;
				}
				independent = true;
			} else if (memo.IsOriginalSharingPath(group)) {
				if (MemoPattern::MatchesSetOperation(op.type, children.size())) {
					const auto &setop = op.Cast<LogicalSetOperation>();
					if (!setop.setop_all || setop.correlated_column_count) {
						return false;
					}
				}
				if (edge.depth == 1) {
					nested = id;
					nodes++;
					pending.pop_back();
					return true;
				}
				independent = true;
			} else if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
			           op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT) {
				if (children.size() != 2) {
					return false;
				}
				if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
				    op.Cast<LogicalComparisonJoin>().join_type == JoinType::INNER &&
				    MemoPattern::MatchesSharedJoin(op, children.size())) {
					joined = true;
					has_producer = true;
				} else {
					independent = true;
				}
			} else if (children.size() != 1) {
				return false;
			} else if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				has_producer = true;
			} else if (op.type == LogicalOperatorType::LOGICAL_WINDOW) {
				if (!CheckRanking(memo.GetOperatorSnapshot(id), budget)) {
					return false;
				}
				has_producer = true;
			} else if (op.type != LogicalOperatorType::LOGICAL_PROJECTION &&
			           op.type != LogicalOperatorType::LOGICAL_FILTER) {
				return false;
			}

			filtered |= op.type == LogicalOperatorType::LOGICAL_FILTER;
			if (!independent) {
				path.push_back(group);
			}
			height = MaxValue(height, edge.depth);
			nodes++;
			pending.pop_back();
			for (idx_t i = children.size(); i > 0; i--) {
				pending.push_back({id, i - 1, edge.depth + 1, has_producer});
			}
			output = 0;
		}
		return true;
	}
};

unique_ptr<LogicalOperator>
NativeCandidatePlan::SharedProjection::Layer::Rebind(const Memo &memo, TableIndex table,
                                                     const vector<LogicalType> &types, const vector<idx_t> &mapping,
                                                     const std::function<void()> &checkpoint) const {
	const auto &snapshot = memo.GetOperatorSnapshot(source);
	if (original_input) {
		return snapshot.CopyOperatorWithoutChildren();
	}
	const auto &bindings = snapshot.GetChildOutputBindings()[0];
	const auto &input_types = snapshot.GetChildOutputTypes()[0];
	column_binding_map_t<ColumnBinding> replacements;
	for (idx_t i = 0; i < bindings.size(); i++) {
		checkpoint();
		auto slot = slots.empty() ? i : slots.at(i);
		if (!mapping.empty()) {
			slot = mapping.at(slot);
		}
		if (!types.at(slot).EqualsIncludingCollation(input_types.at(i))) {
			throw InvalidInputException("Shared aggregate changed a consumer input type");
		}
		replacements.emplace(bindings[i], ColumnBinding(table, ProjectionIndex(slot)));
	}
	auto layer = snapshot.CopyOperatorWithoutChildren();
	NativeRuleFragment::RebindLocalOperator(*layer, nullptr, replacements, false, checkpoint);
	if (layer->type == LogicalOperatorType::LOGICAL_FILTER) {
		layer->types = types;
	}
	return layer;
}

struct NativeCandidatePlan::SharedProjectionProgress {
	bool independent = false;
	vector<GroupId> layers;
	optional<SharedProjection> result;
	column_binding_map_t<idx_t> slots;
	vector<idx_t> outputs;
	idx_t composed = 0;
	idx_t expression_index = 0;
	bool computed = false;
	bool started = false;
	idx_t output = 0;

	optional<SharedProjection> Resolve(const Memo &memo, GroupId branch, bool preserve_output,
	                                   const std::function<bool()> &checkpoint,
	                                   optional_ptr<const vector<LogicalType>> expected = nullptr) {
		if (!result) {
			auto group = layers.empty()
			                 ? branch
			                 : memo.GetChildGroups(memo.GetOriginalRepresentativeExpressionId(layers.back()))[0];
			while (true) {
				if (!started) {
					if (!checkpoint() || layers.size() >= memo.GetMaximumDepth()) {
						return nullopt;
					}
					started = true;
				}
				auto id = memo.GetOriginalRepresentativeExpressionId(group);
				const auto &snapshot = memo.GetOperatorSnapshot(id);
				if (!CheckSharedOutputs(snapshot.GetOutputBindings(),
				                        memo.GetOriginalOutputBindings(memo.GetExpressionGroup(id)), output,
				                        checkpoint)) {
					return nullopt;
				}
				const auto type = snapshot.GetOperator().type;
				if (type == LogicalOperatorType::LOGICAL_WINDOW) {
					independent = true;
					return nullopt;
				}
				if (type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
					break;
				}
				const auto &children = memo.GetChildGroups(id);
				if (children.size() != 1) {
					return nullopt;
				}
				if (type == LogicalOperatorType::LOGICAL_FILTER) {
					if (snapshot.GetOperator().HasProjectionMap()) {
						independent = true;
						return nullopt;
					}
				} else if (type != LogicalOperatorType::LOGICAL_PROJECTION) {
					return nullopt;
				}
				layers.push_back(group);
				group = children[0];
				started = false;
				output = 0;
			}
			if (layers.empty()) {
				independent = true;
				return nullopt;
			}
			// Compose from the aggregate outward. Check even unused expressions before dropping a layer.
			result = SharedProjection {group, layers.size(), {}, {}};
		}
		while (composed < layers.size()) {
			const auto layer = layers.size() - composed - 1;
			auto group = layers[layer];
			const auto &snapshot = memo.GetOperatorSnapshot(memo.GetOriginalRepresentativeExpressionId(group));
			const auto &bindings = snapshot.GetChildOutputBindings()[0];
			const auto &types = snapshot.GetChildOutputTypes()[0];

			for (idx_t i = slots.size(); i < bindings.size(); i++) {
				if (!checkpoint() || !slots.emplace(bindings[i], i).second) {
					return nullopt;
				}
			}

			const auto &expressions = snapshot.GetOperator().expressions;
			// Each parent reads its child's original slots, even after the child has been merged.
			auto declared = expected;
			if (layer) {
				auto parent = memo.GetOriginalRepresentativeExpressionId(layers[layer - 1]);
				declared = memo.GetOperatorSnapshot(parent).GetChildOutputTypes()[0];
			}
			const auto id = memo.GetOriginalRepresentativeExpressionId(group);
			const bool filter = snapshot.GetOperator().type == LogicalOperatorType::LOGICAL_FILTER;
			const auto width = filter ? types.size() : expressions.size();
			if (declared && declared->size() != width) {
				return nullopt;
			}
			if (filter) {
				while (outputs.size() < width) {
					const auto i = outputs.size();
					if (!checkpoint() || (declared && !types[i].EqualsIncludingCollation((*declared)[i]))) {
						return nullopt;
					}
					outputs.push_back(result->slots.empty() ? i : result->slots.at(i));
				}
			}
			for (; expression_index < expressions.size(); expression_index++) {
				if (!checkpoint()) {
					return nullopt;
				}
				const auto &expression = *expressions[expression_index];
				if (!filter && declared &&
				    !expression.GetReturnType().EqualsIncludingCollation((*declared)[expression_index])) {
					return nullopt;
				}
				bool valid = true;
				optional_idx input;
				ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
				    expression, [&](const BoundColumnRefExpression &ref) {
					    auto entry = slots.find(ref.Binding());
					    if (ref.Depth() || entry == slots.end() ||
					        !ref.GetReturnType().EqualsIncludingCollation(types[entry->second])) {
						    valid = false;
					    } else {
						    input = entry->second;
					    }
				    });
				if (!valid) {
					return nullopt;
				}
				if (filter) {
					continue;
				}
				if (!input.IsValid()) {
					independent = true;
					return nullopt;
				}
				if (expression.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
					computed = true;
				} else if (!computed && !result->retained_projection) {
					const auto i = input.GetIndex();
					outputs.push_back(result->slots.empty() ? i : result->slots.at(i));
				}
			}
			// Keep computed outputs and the original projection bindings read by a join.
			if (result->retained_projection) {
				result->layers.push_back({id, {}, true});
			} else if (computed || (preserve_output && !layer && !filter)) {
				result->layers.push_back({id, std::move(result->slots)});
				result->slots.clear();
				result->retained_projection = true;
			} else {
				if (filter) {
					result->layers.push_back({id, outputs});
				}
				result->slots = std::move(outputs);
			}
			expression_index = 0;
			computed = false;
			outputs.clear();
			slots.clear();
			composed++;
		}
		return std::move(result);
	}
};

optional<NativeCandidatePlan::SharedProjection>
NativeCandidatePlan::ResolveSharedProjection(const Memo &memo, GroupId branch, bool preserve_output,
                                             const std::function<bool()> &checkpoint) {
	SharedProjectionProgress progress;
	return progress.Resolve(memo, branch, preserve_output, checkpoint);
}

struct NativeCandidatePlan::SharedAggregateGeneration {
	SharedAggregateGeneration(const Memo &memo, SharedAggregateLayout layout)
	    : revision(memo.GetRevision()), aggregate_output(layout == SharedAggregateLayout::AGGREGATE_OUTPUT) {
	}
	idx_t revision;
	bool aggregate_output;
	GroupExpressionId original;
	struct LayoutRank {
		GroupId input;
		vector<GroupId> pending;
		idx_t first = DConstants::INVALID_INDEX;
		idx_t consumers = 0;
		idx_t operators = 0;
		optional<double> rows;
		bool complete = false;
	};
	struct ChangedInputs {
		struct Frame {
			GroupExpressionId before;
			GroupExpressionId after;
			idx_t slot;
		};
		vector<Frame> stack;
		idx_t remaining_roots = 0;
		idx_t last_remaining = DConstants::INVALID_INDEX;
		idx_t consumers = 0;
		idx_t first = DConstants::INVALID_INDEX;
		GroupId branch;

		bool Advance(const Memo &memo, GroupExpressionId before, GroupExpressionId after, SearchBudget &budget,
		             bool first_only) {
			if (stack.empty() && !consumers) {
				stack.push_back({before, after, 0});
			}
			while (!stack.empty()) {
				auto &frame = stack.back();
				const auto &original = memo.GetChildGroups(frame.before);
				const auto &replacement = memo.GetChildGroups(frame.after);
				if (original.size() != replacement.size()) {
					return false;
				}
				if (frame.slot == original.size()) {
					stack.pop_back();
					continue;
				}
				// The member lookup already pays for the direct-input duplicate check.
				if ((!first_only || stack.size() > 1) && !budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				const auto pos = frame.slot++;
				if (original[pos] == replacement[pos]) {
					const auto root = stack.front().slot - 1;
					if (last_remaining != root) {
						last_remaining = root;
						remaining_roots++;
					}
					continue;
				}
				if (memo.IsOriginalSharingPath(original[pos])) {
					const auto id = memo.GetOriginalRepresentativeExpressionId(original[pos]);
					stack.push_back({id, memo.GetOriginalRepresentativeExpressionId(replacement[pos]), 0});
					continue;
				}
				consumers++;
				if (consumers == 1) {
					first = stack.front().slot - 1;
					branch = original[pos];
					if (first_only) {
						return true;
					}
				}
			}
			return consumers != 0;
		}
	};
	struct LayoutChoice {
		idx_t parent_position = 0;
		ChangedInputs changes;
		bool direct = false;
		LayoutRank current;
		LayoutRank other;
		unique_ptr<SharedAggregateGeneration> probe;
	};
	unique_ptr<LayoutChoice> choice;
	bool anchored = false;
	idx_t member_position = 0;
	GroupId previous_producer;
	GroupExpressionId previous_body;
	ChangedInputs previous;
	bool checked = false;
	GroupPropertyVersion version {};
	SharedProjectionProgress projection;
	vector<SharedProjection> projections;
	SharedScanProgress scan;
	bool scanned = false;
	struct SharingInput {
		GroupExpressionId parent;
		GroupExpressionId nested;
		idx_t slot;
		idx_t depth;
		idx_t root;
		//! Half-open range of leaves in original child order.
		idx_t begin;
		idx_t end;
	};
	vector<SharingInput> edges;
	struct Ancestor {
		idx_t edge;
		GroupExpressionId original;
	};
	vector<Ancestor> ancestors;
	vector<idx_t> leaves;
	idx_t slot = 0;
	bool traversed = false;
	idx_t nested_position = 0;
	idx_t first_member = 0;
	vector<idx_t> eligible;
	vector<vector<GroupId>> paths;
	vector<vector<GroupExpressionId>> scans;
	idx_t source_position = 0;
	idx_t estimate_position = 0;
	double estimated_work = 0;
	optional<double> saved_work;
	unique_ptr<NativeStatisticsProvider> local_statistics;
	unique_ptr<LogicalOperator> plan;
	GroupId producer_group;
	idx_t nodes = 1;
	unordered_set<TableIndex> scan_tables;
	bool merged = false;
	MemoExpressionHandle::InputProgress root_input;
	vector<unique_ptr<Expression>> expressions;
	vector<unique_ptr<Expression>> groups;
	vector<unique_ptr<LogicalOperator>> subtrees;
	unique_ptr<SiblingOutputMatcher> matcher;
	vector<idx_t> members;
	vector<vector<idx_t>> consumer_slots;
	vector<Identifier> names;
	idx_t consumer = 0;
	idx_t position = 0;
	idx_t added = 2; // CTE and common ancestor
	vector<idx_t> heights;
	idx_t height = 0;
	idx_t depth_branch = 0;
	GroupId prior_consumer;
	Memo::AlternativeDepthProgress depth_progress;
	optional<NativeCandidatePlan> candidate;

	bool RankLayout(LayoutRank &rank, const Memo &memo, SearchBudget &budget, Binder &binder,
	                optional_ptr<NativeRuleContext> context) {
		if (rank.complete) {
			return true;
		}
		if (rank.pending.empty()) {
			rank.pending.push_back(rank.input);
			rank.rows = 0;
		}
		while (!rank.pending.empty()) {
			const auto id = memo.GetOriginalRepresentativeExpressionId(rank.pending.back());
			if (memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_GET) {
				optional<double> rows;
				if (!EstimateWork(memo, id, budget, binder, context, rows)) {
					return false;
				}
				if (!rows) {
					rank.rows = nullopt;
				} else if (rank.rows) {
					*rank.rows += *rows;
				}
				rank.pending.pop_back();
				continue;
			}
			const auto &children = memo.GetChildGroups(id);
			if (children.empty() || children.size() > 2 || rank.operators >= memo.GetMaximumNodes() ||
			    !budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			rank.operators++;
			rank.pending.pop_back();
			for (auto child : children) {
				rank.pending.push_back(child);
			}
		}
		rank.complete = true;
		return true;
	}

	bool SelectLayout(const Memo &memo, GroupExpressionId parent, GroupExpressionId source, SearchBudget &budget,
	                  Binder &binder, optional_ptr<NativeRuleContext> context) {
		if (!choice) {
			choice = make_uniq<LayoutChoice>();
		}
		auto &progress = *choice;
		auto &current = progress.current;
		while (!current.input.IsValid()) {
			auto id = memo.NextLogicalGroupExpression(memo.GetExpressionGroup(parent), progress.parent_position, budget,
			                                          SearchWork::GENERATE);
			if (!id) {
				return false;
			}
			auto prior = memo.GetExpressionOrigin(*id);
			if (prior && prior->source == parent &&
			    memo.GetOperatorSnapshot(*id).GetOperator().type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE &&
			    memo.GetChildGroups(*id)[1] == memo.GetExpressionGroup(source)) {
				current.input = memo.GetChildGroups(*id)[0];
			}
		}
		// Only the original root can publish two layouts.
		if (memo.GetExpressionOrigin(parent)) {
			return true;
		}
		if (!current.consumers) {
			auto &changes = progress.changes;
			if (!changes.Advance(memo, parent, source, budget, false) || changes.remaining_roots < 2) {
				return false;
			}
			current.first = changes.first;
			current.consumers = changes.consumers;
			progress.direct = changes.branch == current.input;
		}
		// The other rule may not have run yet. Match the original inputs without allocating binder indexes.
		auto &other = progress.other;
		if (!other.input.IsValid()) {
			auto &probe = progress.probe;
			if (!probe) {
				auto layout =
				    progress.direct ? SharedAggregateLayout::AGGREGATE_OUTPUT : SharedAggregateLayout::BRANCH_OUTPUT;
				probe = make_uniq<SharedAggregateGeneration>(memo, layout);
				probe->original = parent;
			}
			if (!probe->FindGroup(memo, parent, budget, binder, context)) {
				return !budget.IsExhausted();
			}
			other.input = probe->producer_group;
			other.first = probe->RootInput(probe->members.front());
			other.consumers = probe->members.size();
			probe.reset();
		}
		if (!RankLayout(current, memo, budget, binder, context) || !RankLayout(other, memo, budget, binder, context)) {
			return false;
		}
		auto saved = [&](const LayoutRank &rank) {
			return (rank.consumers - 1) * (current.rows && other.rows ? *rank.rows : double(rank.operators + 1));
		};
		if (saved(current) != saved(other)) {
			return saved(current) > saved(other);
		}
		return current.first != other.first ? current.first < other.first : progress.direct;
	}

	bool ResolveSource(const Memo &memo, GroupExpressionId source, SearchBudget &budget, Binder &binder,
	                   optional_ptr<NativeRuleContext> context) {
		auto origin = memo.GetExpressionOrigin(source);
		if (!origin) {
			original = source;
			return true;
		}
		if (!aggregate_output || !origin->intermediate) {
			return false;
		}
		if (!anchored) {
			if (!SelectLayout(memo, origin->source, source, budget, binder, context)) {
				return false;
			}
			choice.reset();
			anchored = true;
			original = origin->source;
		}
		while (auto prior = memo.GetExpressionOrigin(original)) {
			if (!prior->intermediate || !budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			original = prior->source;
		}
		return memo.GetChildGroups(original).size() == memo.GetChildGroups(source).size();
	}

	bool Prepare(const Memo &memo, GroupExpressionId source, SearchBudget &budget, Binder &binder,
	             optional_ptr<NativeRuleContext> context = nullptr) {
		if (revision != memo.GetRevision()) {
			throw InvalidInputException("Native shared aggregate candidate has a stale Memo");
		}
		if (candidate) {
			return true;
		}
		auto &branches = memo.GetChildGroups(source);
		if (!checked) {
			auto &op = memo.GetOperatorSnapshot(source).GetOperator();
			auto target = memo.GetExpressionGroup(source);
			if (!MemoPattern::MatchesSharedRoot(memo, source) || branches.size() >= memo.GetMaximumNodes() ||
			    memo.ResolveGroup(target) != target || memo.GetRepresentativeExpressionId(target) != source ||
			    !binder.context.HasActiveTransaction()) {
				return false;
			}

			if (!MemoPattern::MatchesSetOperation(op.type, branches.size()) &&
			    !CanShareInput(memo.GetOperatorSnapshot(source), budget)) {
				return false;
			}
			if (!ResolveSource(memo, source, budget, binder, context)) {
				return false;
			}
			version = memo.GetLogicalPropertiesVersion(target);
			while (true) {
				if (!previous_producer.IsValid()) {
					auto member =
					    memo.NextLogicalGroupExpression(target, member_position, budget, SearchWork::GENERATE);
					if (!member) {
						break;
					}
					auto origin = memo.GetExpressionOrigin(*member);
					if (!origin || origin->source != source ||
					    memo.GetOperatorSnapshot(*member).GetOperator().type !=
					        LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
						continue;
					}
					const auto &inputs = memo.GetChildGroups(*member);
					previous_producer = inputs[0];
					previous_body = memo.GetOriginalRepresentativeExpressionId(inputs[1]);
				}
				if (!previous.Advance(memo, source, previous_body, budget, true) ||
				    (previous.branch == previous_producer) != aggregate_output) {
					return false;
				}
				previous_producer = GroupId();
				previous = ChangedInputs();
			}

			if (budget.IsExhausted()) {
				return false;
			}
			checked = true;
		}
		if (!FindGroup(memo, source, budget, binder, context) || !PrepareConsumers(memo, budget) ||
		    !FitsLimits(memo, source, budget)) {
			return false;
		}
		Capture(memo, source, binder, budget);
		return true;
	}

	bool FindGroup(const Memo &memo, GroupExpressionId source, SearchBudget &budget, Binder &binder,
	               optional_ptr<NativeRuleContext> context) {
		while (!traversed) {
			const auto parent = ancestors.empty() ? source : edges[ancestors.back().edge].nested;
			const auto &branches = memo.GetChildGroups(parent);
			if (slot == branches.size()) {
				if (ancestors.empty()) {
					traversed = true;
					break;
				}
				auto &edge = edges[ancestors.back().edge];
				edge.end = leaves.size();
				slot = edge.slot + 1;
				ancestors.pop_back();
				continue;
			}
			const auto branch = branches[slot];
			const auto root = ancestors.empty() ? slot : edges[ancestors.back().edge].root;
			SharingInput edge {parent,        GroupExpressionId(), slot, ancestors.size(), root,
			                   leaves.size(), leaves.size() + 1};
			const auto prior_parent = ancestors.empty() ? original : ancestors.back().original;
			GroupExpressionId prior_ancestor;
			if (prior_parent != parent) {
				const auto &prior = memo.GetChildGroups(prior_parent);
				if (prior.size() != branches.size()) {
					return false;
				}
				if (branch != prior[slot]) {
					if (memo.IsOriginalSharingPath(prior[slot])) {
						prior_ancestor = memo.GetOriginalRepresentativeExpressionId(prior[slot]);
					} else {
						// Only the consumer itself is opaque. Its ancestors still have other inputs.
						if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
							return false;
						}
						leaves.push_back(edges.size());
						edges.push_back(edge);
						heights.push_back(0);
						slot++;
						continue;
					}
				}
			}
			if (!scanned) {
				if (!scan.Advance(memo, parent, slot, budget, scan_tables, nodes) ||
				    edge.depth + scan.height >= memo.GetMaximumDepth()) {
					return false;
				}
				scanned = true;
			}
			merged |= memo.ResolveGroup(branch) != branch;
			if (scan.nested.IsValid()) {
				if (edge.depth + 1 >= memo.GetMaximumDepth()) {
					return false;
				}
				edge.nested = scan.nested;
				ancestors.push_back({edges.size(), prior_ancestor.IsValid() ? prior_ancestor : scan.nested});
				edges.push_back(edge);
				slot = 0;
				scan = SharedScanProgress();
				scanned = false;
				continue;
			}
			const auto &parent_op = memo.GetOperatorSnapshot(parent).GetOperator();
			const bool preserve_output = !MemoPattern::MatchesSetOperation(parent_op.type, branches.size());
			if (preserve_output && (!aggregate_output || !MemoPattern::MatchesSharedJoin(parent_op, branches.size()) ||
			                        !memo.IsOriginalProjectedAggregate(branch))) {
				scan.independent = true;
			}
			// A filtered join can compete as a whole branch. Its two inputs are not aggregate layers.
			if (scan.joined && (aggregate_output || !scan.filtered)) {
				scan.independent = true;
			}
			if (aggregate_output && !scan.independent) {
				const auto &expected = memo.GetOperatorSnapshot(parent).GetChildOutputTypes()[slot];
				auto resolved = projection.Resolve(
				    memo, branch, preserve_output, [&]() { return budget.TryConsumeWork(SearchWork::GENERATE); },
				    expected);
				if (resolved) {
					projections.push_back(std::move(*resolved));
				} else if (projection.independent) {
					// A safe branch without a supported consumer layout stays on its original Memo edge.
					scan.independent = true;
				} else {
					return false;
				}
				projection = SharedProjectionProgress();
			}
			if (!scan.independent) {
				scans.push_back(std::move(scan.sources));
				eligible.push_back(leaves.size());
				paths.push_back(std::move(scan.path));
			}
			leaves.push_back(edges.size());
			edges.push_back(edge);
			heights.push_back(scan.height);
			scan = SharedScanProgress();
			scanned = false;
			slot++;
		}
		return eligible.size() >= 2 && Match(memo, source, budget, binder, context);
	}

	idx_t RootInput(idx_t index) const {
		return edges[leaves[eligible[index]]].root;
	}

	bool BuildBranch(const Memo &memo, idx_t index, SearchBudget &budget) {
		auto checkpoint = [&]() {
			return budget.TryConsumeWork(SearchWork::GENERATE);
		};
		auto &path = paths[index];
		const auto skip = aggregate_output ? projections[index].depth : idx_t(0);
		while (path.size() > skip) {
			const auto &snapshot = memo.GetOperatorSnapshot(memo.GetOriginalRepresentativeExpressionId(path.back()));
			const auto &op = snapshot.GetOperator();
			while (expressions.size() < op.expressions.size()) {
				if (!checkpoint()) {
					return false;
				}
				expressions.push_back(op.expressions[expressions.size()]->Copy());
			}
			if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				const auto &keys = op.Cast<LogicalAggregate>().groups;
				while (groups.size() < keys.size()) {
					if (!checkpoint()) {
						return false;
					}
					groups.push_back(keys[groups.size()]->Copy());
				}
			}
			if (!checkpoint()) {
				return false;
			}
			auto node = snapshot.CopyOperatorWithExpressions(std::move(expressions), std::move(groups));
			expressions.clear();
			groups.clear();
			// Reverse preorder leaves the original left child on top of the stack.
			const auto arity = snapshot.GetChildOutputBindings().size();
			if (subtrees.size() < arity) {
				return false;
			}
			for (idx_t child = 0; child < arity; child++) {
				node->children.push_back(std::move(subtrees.back()));
				subtrees.pop_back();
			}
			subtrees.push_back(std::move(node));
			path.pop_back();
		}
		if (subtrees.size() != 1) {
			return false;
		}
		plan->children.push_back(std::move(subtrees.back()));
		subtrees.pop_back();
		return true;
	}

	bool EstimateWork(const Memo &memo, GroupExpressionId scan_id, SearchBudget &budget, Binder &binder,
	                  optional_ptr<NativeRuleContext> context, optional<double> &work) {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			return false;
		}
		if (!context && !local_statistics) {
			local_statistics = make_uniq<NativeStatisticsProvider>(binder.context, memo, budget);
		}
		auto &statistics = context ? context->GetStatistics() : *local_statistics;
		// Only the frozen, childless table scan is invariant under later group merges.
		// Reading intermediate group estimates would require tracking their statistics dependencies.
		const auto estimate = statistics.GetExpressionEstimate(scan_id);
		if (!estimate.has_unknown_rows) {
			work = MaxValue<idx_t>(1, estimate.estimated_rows);
		}
		return true;
	}

	bool EstimateBranch(const Memo &memo, idx_t first, SearchBudget &budget, Binder &binder,
	                    optional_ptr<NativeRuleContext> context, optional<double> &work) {
		const auto &inputs = scans[first];
		while (estimate_position < inputs.size()) {
			optional<double> rows;
			if (!EstimateWork(memo, inputs[estimate_position], budget, binder, context, rows)) {
				return false;
			}
			if (!rows) {
				break;
			}
			estimated_work += *rows;
			estimate_position++;
		}
		if (estimate_position == inputs.size()) {
			work = estimated_work;
		}
		estimate_position = 0;
		estimated_work = 0;
		return true;
	}

	bool Match(const Memo &memo, GroupExpressionId source, SearchBudget &budget, Binder &binder,
	           optional_ptr<NativeRuleContext> context) {
		if (!plan) {
			if (merged && !MemoExpressionHandle::Attach(memo, memo.GetExpressionGroup(source), source, budget,
			                                            root_input, MemoExpressionHandle::CollationMismatch::REJECT)) {
				return false;
			}
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			plan = memo.GetOperatorSnapshot(source).CopyOperatorWithoutChildren();
		}
		auto &body = *plan;
		while (body.children.size() < eligible.size()) {
			if (!BuildBranch(memo, body.children.size(), budget)) {
				return false;
			}
		}
		auto input_width = [&](idx_t index) {
			const auto &edge = edges[leaves[eligible[index]]];
			return memo.GetOperatorSnapshot(edge.parent).GetChildOutputTypes()[edge.slot].size();
		};
		if (consumer_slots.empty()) {
			if (!matcher) {
				matcher = make_uniq<SiblingOutputMatcher>(binder.context, plan);
			}
			auto result =
			    matcher->ResumeGroup([&]() { return budget.TryConsumeWork(SearchWork::GENERATE); },
			                         [&](idx_t first) -> const vector<ColumnBinding> & {
				                         auto &edge = edges[leaves[eligible[first]]];
				                         producer_group = aggregate_output
				                                              ? projections[first].producer
				                                              : memo.GetChildGroups(edge.parent)[edge.slot];
				                         return memo.GetOriginalOutputBindings(producer_group);
			                         },
			                         [&](idx_t first, optional<double> &work) {
				                         return EstimateBranch(memo, first, budget, binder, context, work);
			                         },
			                         [&](idx_t index) {
				                         // Later groups can use plain projections.
				                         const bool qualifies = original != source || !aggregate_output ||
				                                                !projections[index].layers.empty() ||
				                                                body.children[index]->types.size() < input_width(index);
				                         return SiblingOutputMatcher::Member {RootInput(index), qualifies};
			                         });
			if (!result) {
				return false;
			}
			matcher.reset();
			members = std::move(result->members);
			consumer_slots = std::move(result->mappings);
			saved_work = result->saved_work;
			if (members.empty()) {
				return false;
			}
			budget.CheckInterrupt();
			if (!aggregate_output && body.children[members[0]]->types.size() != input_width(members[0])) {
				return false;
			}
		}
		if (scans[members.front()].size() > 1) {
			// Additional join search can exceed the execution savings on small repeated inputs.
			static constexpr idx_t MIN_SAVED_JOIN_INPUT_ROWS = 8000000;
			if (!saved_work) {
				optional<double> work;
				if (!EstimateBranch(memo, members.front(), budget, binder, context, work) || !work) {
					return false;
				}
				saved_work = *work * (members.size() - 1);
			}
			if (*saved_work < MIN_SAVED_JOIN_INPUT_ROWS) {
				return false;
			}
		}
		return true;
	}

	const vector<idx_t> &ConsumerSlots(idx_t index) const {
		return aggregate_output ? projections[members[index]].slots : consumer_slots[index];
	}

	bool PrepareConsumers(const Memo &memo, SearchBudget &budget) {
		const auto &body = *plan;
		const auto &types = body.children[members[0]]->types;
		while (names.size() < types.size()) {
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			auto i = names.size();
			names.emplace_back("col" + to_string(i));
		}
		while (consumer < consumer_slots.size()) {
			const auto &producer = scans[members[0]];
			const auto &inputs = scans[members[consumer]];
			if (producer.size() != inputs.size()) {
				return false;
			}
			auto table = [&](GroupExpressionId id) {
				return memo.GetOperatorSnapshot(id).GetOperator().Cast<LogicalGet>().GetTable();
			};
			for (; source_position < inputs.size(); source_position++) {
				if ((source_position && !budget.TryConsumeWork(SearchWork::GENERATE)) ||
				    table(producer[source_position]) != table(inputs[source_position])) {
					return false;
				}
			}
			const auto &slots = ConsumerSlots(consumer);
			while (position < slots.size()) {
				if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				if (aggregate_output && !consumer_slots[consumer].empty()) {
					projections[members[consumer]].slots[position] = consumer_slots[consumer].at(slots[position]);
				}
				position++;
			}
			const auto index = members[consumer];
			auto &branch = heights[eligible[index]];
			if (!consumer) {
				height = 1 + branch - (aggregate_output ? projections[index].depth : 0);
			}
			branch = 1 + idx_t(!slots.empty()) + (aggregate_output ? projections[index].layers.size() : 0);
			added += branch;
			position = 0;
			source_position = 0;
			consumer++;
		}
		return true;
	}

	bool FitsLimits(const Memo &memo, GroupExpressionId source, SearchBudget &budget) {
		while (edges.size() != leaves.size() && nested_position < edges.size()) {
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			auto &edge = edges[nested_position++];
			while (first_member < members.size() && eligible[members[first_member]] < edge.begin) {
				first_member++;
			}
			if (edge.nested.IsValid() && first_member < members.size() && eligible[members[first_member]] < edge.end) {
				added++;
			}
		}
		if (!memo.HasLogicalAlternativeCapacity(added)) {
			return false;
		}
		while (depth_branch < heights.size()) {
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			auto &branch = heights[depth_branch];
			if (!branch) {
				const auto &edge = edges[leaves[depth_branch]];
				prior_consumer = memo.GetChildGroups(edge.parent)[edge.slot];
			}
			if (prior_consumer.IsValid()) {
				auto id = memo.GetOriginalRepresentativeExpressionId(prior_consumer);
				const auto &children = memo.GetChildGroups(id);
				if (++branch > memo.GetMaximumDepth() || children.size() > 1) {
					return false;
				}
				prior_consumer = children.empty() ? GroupId() : children[0];
				if (prior_consumer.IsValid()) {
					continue;
				}
			}
			height = MaxValue(height, 2 + branch + edges[leaves[depth_branch]].depth);
			depth_branch++;
		}
		// An acyclic path cannot be longer than the number of groups.
		if (memo.GetGroupCount() + added - 1 <= memo.GetMaximumDepth()) {
			return true;
		}
		return memo.FitsAlternativeDepth(
		    memo.GetExpressionGroup(source), height, depth_progress,
		    [&]() { return budget.TryConsumeWork(SearchWork::GENERATE); }, [&]() { budget.CheckInterrupt(); });
	}

	void Capture(const Memo &memo, GroupExpressionId source, Binder &binder, SearchBudget &budget) {
		auto &body = *plan;
		// Allocate binder indexes only once the full consumer layout is ready.
		auto producer = std::move(body.children[members[0]]);
		body.children.clear();
		const auto &types = producer->types;
		auto index = binder.GenerateTableIndex();
		idx_t next = 0;
		idx_t ordinal = 0;
		vector<GroupId> independent;
		vector<reference<LogicalOperator>> parents {body};
		for (idx_t i = 0; i < edges.size(); i++) {
			budget.CheckInterrupt();
			auto &edge = edges[i];
			while (parents.size() > edge.depth + 1) {
				parents.pop_back();
			}
			auto &children = parents.back().get().children;
			const auto group = memo.GetChildGroups(edge.parent)[edge.slot];
			if (next == members.size() || eligible[members[next]] >= edge.end) {
				const auto &snapshot = memo.GetOperatorSnapshot(edge.parent);
				children.push_back(make_uniq<LogicalEmptyResult>(snapshot.GetChildOutputTypes()[edge.slot],
				                                                 snapshot.GetChildOutputBindings()[edge.slot]));
				independent.push_back(group);
				while (i + 1 < edges.size() && edges[i + 1].depth > edge.depth) {
					i++;
				}
				ordinal++;
				continue;
			}
			if (edge.nested.IsValid()) {
				children.push_back(memo.GetOperatorSnapshot(edge.nested).CopyOperatorWithoutChildren());
				parents.emplace_back(*children.back());
				continue;
			}
			children.emplace_back();
			auto &child = children.back();
			const auto table = binder.GenerateTableIndex();
			child = make_uniq<LogicalCTERef>(table, index, types, names);
			const auto &slots = ConsumerSlots(next);
			if (!slots.empty()) {
				child = CommonSubplanOptimizer::ProjectCTERef(binder, std::move(child), slots);
			}
			if (aggregate_output) {
				auto &input = slots.empty() ? child : child->children[0];
				for (auto &layer : projections[members[next]].layers) {
					auto node =
					    layer.Rebind(memo, table, types, consumer_slots[next], [&]() { budget.CheckInterrupt(); });
					node->children.push_back(std::move(input));
					input = std::move(node);
				}
			}
			// Convert matcher positions to source positions for publication and validation.
			members[next++] = ordinal++;
		}
		auto shared = make_uniq<LogicalMaterializedCTE>("shared", index, names.size(), std::move(producer),
		                                                std::move(plan), CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
		shared->ResolveOperatorTypes();
		auto root = NativeOperatorSnapshot::CaptureOperator(std::move(shared));
		NativeCandidatePlan result;
		struct Frame {
			CapturedNativeOperator node;
			vector<NativeCandidateInput> inputs;
		};
		vector<Frame> stack;
		stack.push_back({NativeOperatorSnapshot::CaptureOperator(std::move(root.children[1])), {}});
		idx_t existing = 0;
		CandidateExpressionId consumers;
		while (!stack.empty()) {
			budget.CheckInterrupt();
			auto &frame = stack.back();
			if (frame.inputs.size() < frame.node.children.size()) {
				auto child = std::move(frame.node.children[frame.inputs.size()]);
				if (child->type == LogicalOperatorType::LOGICAL_EMPTY_RESULT) {
					frame.inputs.push_back(NativeCandidateInput::ExistingGroup(independent.at(existing++)));
				} else {
					stack.push_back({NativeOperatorSnapshot::CaptureOperator(std::move(child)), {}});
				}
				continue;
			}
			consumers = result.AddExpression(std::move(frame.node.snapshot), std::move(frame.inputs));
			stack.pop_back();
			if (!stack.empty()) {
				stack.back().inputs.push_back(NativeCandidateInput::NewExpression(consumers));
			}
		}
		result.AddExpression(std::move(root.snapshot), {NativeCandidateInput::ExistingGroup(producer_group),
		                                                NativeCandidateInput::NewExpression(consumers)});
		result.shared_aggregate = make_uniq<SharedAggregateCertificate>(
		    SharedAggregateCertificate {memo, source, memo.GetLogicalExpressionIdentity(source), version, revision,
		                                height, std::move(members), std::move(consumer_slots)});

		candidate = std::move(result);
	}

	void Generate(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		if (Prepare(context.memo, binding.expression, context.budget, context.optimizer.binder, context)) {
			vector<idx_t> mapping;
			emit.TryEmitPreparedPlan(*candidate, mapping);
		}
	}
};

void NativeCandidatePlan::GenerateEmptyJoin(const MemoBinding &binding, NativeRuleContext &context,
                                            NativeCandidateEmitter &emit) {
	const auto &memo = context.memo;
	const auto &source = memo.GetOperatorSnapshot(binding.expression);
	const auto &op = source.GetOperator();
	if (binding.children.size() != 2 || source.RequiresSeparateEvaluation() ||
	    (op.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN && op.type != LogicalOperatorType::LOGICAL_ANY_JOIN &&
	     op.type != LogicalOperatorType::LOGICAL_CROSS_PRODUCT)) {
		return;
	}
	const auto left = binding.children[0].expression;
	const auto right = binding.children[1].expression;
	const auto &lhs = memo.GetOperatorSnapshot(left);
	const auto &rhs = memo.GetOperatorSnapshot(right);
	const idx_t side = lhs.GetOperator().type == LogicalOperatorType::LOGICAL_EMPTY_RESULT ? 0 : 1;
	const auto &scan = side == 0 ? rhs : lhs;
	if ((side == 1 && rhs.GetOperator().type != LogicalOperatorType::LOGICAL_EMPTY_RESULT) ||
	    scan.GetOperator().type != LogicalOperatorType::LOGICAL_GET ||
	    (op.type != LogicalOperatorType::LOGICAL_CROSS_PRODUCT &&
	     !EmptyResultPullup::JoinProducesEmpty(op.Cast<LogicalJoin>().join_type, side))) {
		return;
	}
	const auto &get = scan.GetOperator().Cast<LogicalGet>();
	if (!TableScanFunction::SupportsBindDataCopy(get.function) || !get.bind_data || get.bind_info ||
	    get.dynamic_filters || get.at_clause || get.extra_info.sample_options || get.table_filters.HasFilters() ||
	    !memo.GetChildGroups(side == 0 ? right : left).empty()) {
		return;
	}
	const auto &data = get.bind_data->Cast<TableScanBindData>();
	if (!data.table.IsDuckTable() || data.is_index_scan || data.is_create_index || data.index_template ||
	    !CanShareInput(source, context.budget) || !CanShareInput(scan, context.budget)) {
		if (context.budget.IsExhausted()) {
			emit.Suspend(GenerateEmptyJoin);
		}
		return;
	}
	auto result = make_uniq<LogicalEmptyResult>(op.types, source.GetOutputBindings());
	result->ResolveOperatorTypes();
	NativeCandidatePlan candidate;
	candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(result)).snapshot, {});
	candidate.empty_join = make_uniq<EmptyJoinCertificate>(
	    EmptyJoinCertificate {memo,
	                          binding.expression,
	                          memo.GetLogicalExpressionIdentity(binding.expression),
	                          {left, right},
	                          {memo.GetLogicalExpressionIdentity(left), memo.GetLogicalExpressionIdentity(right)}});
	auto mapping = memo.GetGroupSlotMapping(memo.GetExpressionGroup(binding.expression), binding.group,
	                                        [&]() { context.budget.CheckInterrupt(); });
	if (!emit.EmitPlanCandidate(std::move(candidate), std::move(mapping))) {
		emit.Suspend(GenerateEmptyJoin);
	}
}

void NativeCandidatePlan::GenerateSharedAggregate(const MemoBinding &binding, NativeRuleContext &context,
                                                  NativeCandidateEmitter &emit, SharedAggregateLayout layout) {
	// The matching stack borrows the plan owner across stage boundaries.
	auto saved = make_shared_ptr<SharedAggregateGeneration>(context.memo, layout);
	saved->Generate(binding, context, emit);
	if (context.budget.IsExhausted()) {
		emit.Suspend([saved](const MemoBinding &next, NativeRuleContext &ctx, NativeCandidateEmitter &out) {
			saved->Generate(next, ctx, out);
		});
	}
}

optional<NativeCandidatePlan> NativeCandidatePlan::CreateSharedAggregate(const Memo &memo, GroupExpressionId source,
                                                                         SearchBudget &budget, Binder &binder,
                                                                         SharedAggregateLayout layout) {
	SharedAggregateGeneration generation(memo, layout);
	if (!generation.Prepare(memo, source, budget, binder)) {
		return nullopt;
	}
	return std::move(generation.candidate);
}

struct NativeCandidatePlan::TopKeyGeneration {
	explicit TopKeyGeneration(const Memo &memo) : version(memo.GetVersion()), revision(memo.GetRevision()) {
	}

	idx_t version;
	idx_t revision;
	// The application owns its current binding until the generator completes or is discarded.
	optional_ptr<const MemoBinding> current;
	idx_t nodes = 0;
	GroupId input;
	NativeRuleFragment::CopyProgress copy;
	unique_ptr<NativeRuleFragment> fragment;
	TableIndex projection_index;
	GroupByTopKey::RootProgress rewrite;
	bool rewritten = false;
	vector<idx_t> mapping;
	optional<NativeCandidatePlan> candidate;
	idx_t inspected = 0;
	CandidateExpressionId pruner;

	bool Prepare(const Memo &memo, const MemoBinding &binding, SearchBudget &budget, Binder &binder) {
		auto step = [&]() {
			if (version != memo.GetVersion() || revision != memo.GetRevision()) {
				throw InvalidInputException("Native TopKey rewrite has a stale source Memo");
			}
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				throw TopKeyGenerationExhausted();
			}
		};
		try {
			if (!current) {
				step();
				current = binding;
			}
			while (!input.IsValid()) {
				step();
				auto &node = *current;
				if (++nodes >= 1000 || node.memo_version != version || !node.expression.IsValid()) {
					return false;
				}
				auto &snapshot = memo.GetOperatorSnapshot(node.expression);
				auto &children = memo.GetChildGroups(node.expression);
				if (snapshot.RequiresSeparateEvaluation() || node.children.size() != 1 || children.size() != 1 ||
				    node.children[0].group != children[0] ||
				    memo.ResolveGroup(node.group) != memo.ResolveGroup(memo.GetExpressionGroup(node.expression))) {
					return false;
				}
				auto type = snapshot.GetOperator().type;
				if (nodes == 1) {
					if ((type != LogicalOperatorType::LOGICAL_TOP_N && type != LogicalOperatorType::LOGICAL_LIMIT) ||
					    memo.GetAuxiliarySource(node.expression).IsValid()) {
						return false;
					}
				} else if (type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
					if (node.children[0].expression.IsValid() || !node.children[0].children.empty()) {
						return false;
					}
					input = children[0];
					auto representative = memo.GetRepresentativeExpressionId(input);
					if (memo.GetOperatorSnapshot(representative).GetOperator().type ==
					    LogicalOperatorType::LOGICAL_TOP_KEY_FILTER) {
						return false;
					}
					break;
				} else if (type != LogicalOperatorType::LOGICAL_PROJECTION) {
					return false;
				}
				current = node.children[0];
			}
			if (!candidate) {
				if (!fragment) {
					fragment =
					    NativeRuleFragment::ResumeBindingCopy(memo, binding, budget, binder, copy, false, 100000, 1000);
					if (!fragment) {
						return false;
					}
					projection_index = binder.GenerateTableIndex();
				}
				if (!rewritten) {
					if (!GroupByTopKey::ResumeRootRewrite(fragment->GetPlan(), projection_index, rewrite, step)) {
						return false;
					}
					mapping = fragment->GetOutputMapping();
					rewrite = GroupByTopKey::RootProgress();
					rewritten = true;
				}
				candidate = fragment->ResumeCandidateCapture();
				if (!candidate) {
					return false;
				}
				fragment.reset();
			}
			for (; inspected < candidate->expressions.size(); inspected++) {
				step();
				auto &op = candidate->expressions[inspected].snapshot->GetOperator();
				if (op.type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER) {
					if (pruner.IsValid()) {
						throw InternalException("Native TopKey root rewrite created more than one pruner");
					}
					pruner = CandidateExpressionId(inspected);
				}
			}
			if (!pruner.IsValid()) {
				throw InternalException("Native TopKey root rewrite did not create a pruner");
			}
			if (!candidate->auxiliary) {
				candidate->auxiliary = make_uniq<AuxiliaryCertificate>(AuxiliaryCertificate {
				    memo, binding.expression, memo.GetLogicalExpressionIdentity(binding.expression), binding.group,
				    memo.GetLogicalMembersVersion(binding.group).group_identity, input,
				    memo.GetLogicalMembersVersion(input).group_identity, pruner, mapping, GroupExpressionId(), 0});
			}
			return true;
		} catch (const TopKeyGenerationExhausted &) {
			return false;
		}
	}

	void Generate(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		if (Prepare(context.memo, binding, context.budget, context.optimizer.binder)) {
			emit.TryEmitPreparedPlan(*candidate, mapping);
		}
	}
};

void NativeCandidatePlan::GenerateTopKey(const MemoBinding &binding, NativeRuleContext &context,
                                         NativeCandidateEmitter &emit) {
	TopKeyGeneration generation(context.memo);
	generation.Generate(binding, context, emit);
	if (context.budget.IsExhausted()) {
		auto saved = make_shared_ptr<TopKeyGeneration>(std::move(generation));
		emit.Suspend([saved](const MemoBinding &next, NativeRuleContext &ctx, NativeCandidateEmitter &out) {
			saved->Generate(next, ctx, out);
		});
	}
}

optional<NativeCandidatePlan> NativeCandidatePlan::CreateTopKeyRewrite(const Memo &memo, const MemoBinding &binding,
                                                                       SearchBudget &budget, Binder &binder,
                                                                       vector<idx_t> &output_mapping) {
	TopKeyGeneration generation(memo);
	if (!generation.Prepare(memo, binding, budget, binder)) {
		return nullopt;
	}
	output_mapping = std::move(generation.mapping);
	return std::move(generation.candidate);
}

struct NativeCandidatePlan::RowNumberGeneration {
	explicit RowNumberGeneration(const Memo &memo, TableIndex index)
	    : version(memo.GetVersion()), revision(memo.GetRevision()), projection_index(index) {
	}
	idx_t version;
	idx_t revision;
	TableIndex projection_index;
	bool checked = false;
	Memo::SlotMappingProgress progress;
	optional<MemoSlotMapping> slots;
	idx_t input_position = 0;
	BindingReplacementGraph replacements;
	vector<unique_ptr<Expression>> outputs;
	unique_ptr<LogicalOperator> rewritten;
	optional<NativeCandidatePlan> candidate;
	optional<MemoSlotMapping> output_slots;
	vector<idx_t> mapping;

	bool Prepare(const Memo &memo, GroupExpressionId window, GroupExpressionId get,
	             const std::function<void()> &checkpoint) {
		auto validate = [&]() {
			if (version != memo.GetVersion() || revision != memo.GetRevision()) {
				throw InvalidInputException("Native row-number candidate has a stale Memo");
			}
		};
		auto step = [&]() {
			if (checkpoint) {
				checkpoint();
			}
			validate();
		};
		validate();
		if (!slots) {
			if (!checked) {
				step();
				const auto &window_snapshot = memo.GetOperatorSnapshot(window);
				const auto &get_snapshot = memo.GetOperatorSnapshot(get);
				const auto &children = memo.GetChildGroups(window);
				if (window_snapshot.GetOperator().type != LogicalOperatorType::LOGICAL_WINDOW || children.size() != 1 ||
				    get_snapshot.GetOperator().type != LogicalOperatorType::LOGICAL_GET ||
				    !memo.GetChildGroups(get).empty() ||
				    memo.ResolveGroup(children[0]) != memo.ResolveGroup(memo.GetExpressionGroup(get))) {
					return false;
				}
				if (!RowNumberRewriter::CanRewrite(window_snapshot.GetOperator().Cast<LogicalWindow>(),
				                                   get_snapshot.GetOperator().Cast<LogicalGet>())) {
					return false;
				}

				checked = true;
			}
			slots = memo.GetSlotMapping(memo.GetChildGroups(window)[0], memo.GetExpressionGroup(get), step, progress);
		}
		const auto &window_snapshot = memo.GetOperatorSnapshot(window);
		const auto &get_snapshot = memo.GetOperatorSnapshot(get);
		if (!candidate && !rewritten) {
			const auto &input = window_snapshot.GetChildOutputBindings()[0];
			const auto &input_types = window_snapshot.GetChildOutputTypes()[0];
			const auto &scan_output = get_snapshot.GetOutputBindings();

			if (input.size() != slots->GetColumnCount() || input.size() != scan_output.size()) {
				throw InternalException("Native row-number input layout mismatch");
			}
			for (; input_position < input.size(); input_position++) {
				const auto i = input_position;
				step();
				const auto target = slots->GetTarget(i);
				if (input_types[i] != get_snapshot.GetOperator().types[target]) {
					throw InternalException("Native row-number input type mismatch");
				}
				if (input[i] != scan_output[target]) {
					replacements.Add(input[i], scan_output[target]);
				}
			}

			const auto &bindings = window_snapshot.GetOutputBindings();
			while (outputs.size() < bindings.size()) {
				step();
				auto i = outputs.size();
				outputs.push_back(
				    make_uniq<BoundColumnRefExpression>(window_snapshot.GetOperator().types[i], bindings[i]));
			}
			auto owned = window_snapshot.CopyOperatorWithoutChildren();
			owned->children.push_back(get_snapshot.CopyOperatorWithoutChildren());
			auto projection = make_uniq<LogicalProjection>(projection_index, std::move(outputs));
			projection->children.push_back(std::move(owned));
			ColumnBindingReplacer replacer(replacements);
			replacer.VisitOperator(*projection);
			RowNumberRewriter generator;
			rewritten = generator.Optimize(std::move(projection));
		}
		if (!candidate) {
			step();
			if (rewritten->type != LogicalOperatorType::LOGICAL_PROJECTION || rewritten->children.size() != 1 ||
			    rewritten->children[0]->type != LogicalOperatorType::LOGICAL_GET) {
				return false;
			}
			rewritten->ResolveOperatorTypes();
			auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(rewritten));
			auto scan = NativeOperatorSnapshot::CaptureOperator(std::move(captured.children[0]));
			NativeCandidatePlan result;
			auto source = result.AddScanExpression(std::move(scan.snapshot), get);
			result.AddExpression(std::move(captured.snapshot), {NativeCandidateInput::NewExpression(source)});

			candidate = std::move(result);
		}
		step();
		candidate->row_number = make_uniq<RowNumberCertificate>(RowNumberCertificate {
		    memo, window, memo.GetLogicalExpressionIdentity(window), get, memo.GetLogicalExpressionIdentity(get)});
		return true;
	}

	void Generate(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto checkpoint = [&]() {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				throw RowNumberGenerationExhausted();
			}
		};
		try {
			if ((!candidate || !candidate->row_number) &&
			    !Prepare(context.memo, binding.expression, binding.children[0].expression, checkpoint)) {
				return;
			}
			if (!output_slots) {
				output_slots = context.memo.GetSlotMapping(context.memo.GetExpressionGroup(binding.expression),
				                                           binding.group, checkpoint, progress);
			}
			while (mapping.size() < output_slots->GetColumnCount()) {
				checkpoint();
				mapping.push_back(output_slots->GetTarget(mapping.size()));
			}
			emit.TryEmitPreparedPlan(*candidate, mapping);
		} catch (const RowNumberGenerationExhausted &) {
		}
	}
};

void NativeCandidatePlan::GenerateRowNumber(const MemoBinding &binding, NativeRuleContext &context,
                                            NativeCandidateEmitter &emit) {
	RowNumberGeneration generation(context.memo, context.optimizer.binder.GenerateTableIndex());
	generation.Generate(binding, context, emit);
	if (context.budget.IsExhausted()) {
		auto saved = make_shared_ptr<RowNumberGeneration>(std::move(generation));
		emit.Suspend([saved](const MemoBinding &next, NativeRuleContext &ctx, NativeCandidateEmitter &out) {
			saved->Generate(next, ctx, out);
		});
	}
}

optional<NativeCandidatePlan> NativeCandidatePlan::CreateRowNumberScan(const Memo &memo, GroupExpressionId window,
                                                                       GroupExpressionId get,
                                                                       TableIndex projection_index,
                                                                       const std::function<void()> &checkpoint) {
	RowNumberGeneration generation(memo, projection_index);
	if (!generation.Prepare(memo, window, get, checkpoint)) {
		return nullopt;
	}
	return std::move(generation.candidate);
}

NativeCandidatePlan NativeCandidatePlan::CreatePartitionedOrder(const Memo &memo, GroupExpressionId source,
                                                                vector<Value> boundaries, TableIndex union_index,
                                                                const std::function<void()> &checkpoint,
                                                                vector<idx_t> row_counts, vector<idx_t> overlaps,
                                                                idx_t key_index,
                                                                optional_ptr<NativeStatisticsProvider> statistics) {
	return PartitionCover(memo, source)
	    .Build(memo, boundaries, union_index, checkpoint, row_counts, overlaps, key_index, statistics,
	           LogicalOperatorType::LOGICAL_ORDER_BY);
}

NativeCandidatePlan NativeCandidatePlan::CreatePartitionedAggregate(const Memo &memo, GroupExpressionId source,
                                                                    vector<Value> boundaries, TableIndex union_index,
                                                                    idx_t key_index,
                                                                    const std::function<void()> &checkpoint,
                                                                    vector<idx_t> row_counts, vector<idx_t> overlaps) {
	return PartitionCover(memo, source)
	    .Build(memo, boundaries, union_index, checkpoint, row_counts, overlaps, key_index, nullptr,
	           LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
}

NativeCandidatePlan NativeCandidatePlan::CreatePartitionedWindow(const Memo &memo, GroupExpressionId source,
                                                                 vector<Value> boundaries, TableIndex union_index,
                                                                 idx_t key_index,
                                                                 const std::function<void()> &checkpoint,
                                                                 vector<idx_t> row_counts, vector<idx_t> overlaps) {
	return PartitionCover(memo, source)
	    .Build(memo, boundaries, union_index, checkpoint, row_counts, overlaps, key_index, nullptr,
	           LogicalOperatorType::LOGICAL_WINDOW);
}

NativeCandidatePlan::PartitionCover::PartitionCover(const Memo &memo, GroupExpressionId source_p)
    : version(memo.GetVersion()), revision(memo.GetRevision()), source(source_p), current(source_p) {
}

NativeCandidatePlan NativeCandidatePlan::PartitionCover::Build(
    const Memo &memo, const vector<Value> &boundaries, TableIndex union_index, const std::function<void()> &checkpoint,
    const vector<idx_t> &row_counts, const vector<idx_t> &overlaps, idx_t key_index,
    optional_ptr<NativeStatisticsProvider> statistics, LogicalOperatorType expected_type) {
	auto validate = [&]() {
		if (version != memo.GetVersion() || revision != memo.GetRevision()) {
			throw InvalidInputException("Native partition cover has a stale Memo");
		}
	};
	validate();
	auto step = [&]() {
		if (checkpoint) {
			checkpoint();
		}
		validate();
	};
	if (!entered) {
		step();
		entered = true;
	}
	const auto &snapshot = memo.GetOperatorSnapshot(source);
	const auto &op = snapshot.GetOperator();
	const auto &children = memo.GetChildGroups(source);
	const bool ordered = expected_type == LogicalOperatorType::LOGICAL_ORDER_BY;
	if ((!ordered && expected_type != LogicalOperatorType::LOGICAL_WINDOW &&
	     expected_type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) ||
	    op.type != expected_type || children.size() != 1 || boundaries.empty() || boundaries.size() > 10000) {
		throw InvalidInputException("Native partition cover requires a supported operator and bounded cut points");
	}
	if (!selected_key) {
		if (ordered) {
			const auto &order = op.Cast<LogicalOrder>();
			if (key_index >= order.orders.size() ||
			    (key_index && (!statistics || !statistics->HasConstantOrderPrefix(memo, source, key_index)))) {
				throw InvalidInputException("Native partition cover requires a certified constant ORDER prefix");
			}
			selected_key = *order.orders[key_index].expression;
			direction = order.orders[key_index].type;
			null_order = order.orders[key_index].null_order;
		} else if (expected_type == LogicalOperatorType::LOGICAL_WINDOW) {
			if (!PartitionedExecution::CanPartitionWindow(op.Cast<LogicalWindow>())) {
				throw InvalidInputException("Native Window range key requires equivalent nonempty partitions");
			}
			const auto &partitions = op.expressions[0]->Cast<BoundWindowExpression>().Partitions();
			if (key_index >= partitions.size()) {
				throw InvalidInputException("Native Window range key is outside its partition columns");
			}
			selected_key = *partitions[key_index];
		} else {
			const auto &aggregate = op.Cast<LogicalAggregate>();
			if (key_index >= aggregate.groups.size() || aggregate.preserve_input_order) {
				throw InvalidInputException("Native aggregate cover requires a group-disjoint range key");
			}
			for (; grouping_set < aggregate.grouping_sets.size(); grouping_set++) {
				const auto &set = aggregate.grouping_sets[grouping_set];
				step();
				if (!set.count(ProjectionIndex(key_index))) {
					throw InvalidInputException("Native aggregate range key must occur in every grouping set");
				}
			}
			selected_key = *aggregate.groups[key_index];
		}
	}
	if (selected_key->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
	    (direction != OrderType::ASCENDING && direction != OrderType::DESCENDING) ||
	    (null_order != OrderByNullType::NULLS_FIRST && null_order != OrderByNullType::NULLS_LAST)) {
		throw InvalidInputException("Native partition cover requires a resolved leading column order");
	}
	const auto &key = *selected_key;
	if (key.Cast<BoundColumnRefExpression>().Depth()) {
		throw InvalidInputException("Native partition cover requires a local leading column");
	}
	const auto &type = key.GetReturnType();
	if (type.id() == LogicalTypeId::VARCHAR && !StringType::GetCollation(type).empty()) {
		throw InvalidInputException("Native partition cover requires the key comparison order");
	}
	for (; boundary < boundaries.size(); boundary++) {
		const auto i = boundary;
		step();
		if (boundaries[i].IsNull() || !boundaries[i].type().EqualsIncludingCollation(type) ||
		    (i && !ValueOperations::LessThan(boundaries[i - 1], boundaries[i]))) {
			throw InvalidInputException("Native partition cut points must be typed non-NULL increasing values");
		}
	}
	while (current.IsValid()) {
		if (!input_started) {
			step();
			input_started = true;
		}
		if (depth >= 1000) {
			throw InvalidInputException("Native partition cover input depth exceeded");
		}
		const auto &input = memo.GetOperatorSnapshot(current);
		const auto &node = input.GetOperator();
		const auto &inputs = memo.GetChildGroups(current);
		if (!input.IsLocalRewriteSafe([&]() {
			    step();
			    return true;
		    })) {
			throw InvalidInputException("Native partition cover cannot repeat parameters or effects");
		}
		if (node.type == LogicalOperatorType::LOGICAL_GET) {
			if (!inputs.empty() || node.Cast<LogicalGet>().function.stability == FunctionStability::VOLATILE ||
			    ClassifyLogicalOperatorLocalRepeatability(node) != LogicalOperatorRepeatability::REPEATABLE) {
				throw InvalidInputException("Native partition cover requires a repeatable leaf scan");
			}
			current = GroupExpressionId();
			break;
		}
		if (inputs.size() != 1 || (current != source && node.type != LogicalOperatorType::LOGICAL_FILTER &&
		                           node.type != LogicalOperatorType::LOGICAL_PROJECTION)) {
			throw InvalidInputException("Native partition cover requires a pure unary scan input");
		}
		current = memo.GetRepresentativeExpressionId(inputs[0]);
		input_started = false;
		depth++;
	}
	const auto &input_types = snapshot.GetChildOutputTypes()[0];
	const auto &input_bindings = snapshot.GetChildOutputBindings()[0];
	auto carrier = [](const vector<LogicalType> &types, const vector<ColumnBinding> &bindings) {
		return make_uniq<LogicalEmptyResult>(types, bindings);
	};
	if (result.partitioned_cover_root.IsValid()) {
		step();
		return std::move(result);
	}
	const auto count = boundaries.size() + 1;
	if ((!row_counts.empty() && row_counts.size() != count) || (!overlaps.empty() && overlaps.size() != count)) {
		throw InvalidInputException("Native partition weights have an incompatible range count");
	}
	if (cumulative.empty()) {
		cumulative.reserve(count + 1);
		cumulative.resize(row_counts.empty() ? count + 1 : 1, 0);
	}
	if (!row_counts.empty()) {
		while (cumulative.size() <= count) {
			const auto i = cumulative.size() - 1;
			step();
			if (row_counts[i] > std::numeric_limits<idx_t>::max() - cumulative[i]) {
				throw InvalidInputException("Native partition row weights overflow");
			}
			cumulative.push_back(cumulative[i] + row_counts[i]);
		}
	}
	for (idx_t branch = union_inputs.size(); branch < count; branch++) {
		step();
		const auto range = direction == OrderType::ASCENDING ? branch : count - branch - 1;
		vector<unique_ptr<Expression>> comparisons;
		if (range) {
			comparisons.push_back(
			    BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHANOREQUALTO, key.Copy(),
			                                      make_uniq<BoundConstantExpression>(boundaries[range - 1])));
		}
		if (range < boundaries.size()) {
			comparisons.push_back(BoundComparisonExpression::Create(
			    ExpressionType::COMPARE_LESSTHAN, key.Copy(), make_uniq<BoundConstantExpression>(boundaries[range])));
		}
		auto predicate = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(comparisons));
		const bool includes_null = null_order == OrderByNullType::NULLS_FIRST ? branch == 0 : branch == count - 1;
		if (includes_null) {
			auto is_null =
			    make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_IS_NULL, LogicalType::BOOLEAN, key.Copy());
			predicate = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_OR, std::move(predicate),
			                                                  std::move(is_null));
		}
		auto filter = make_uniq<LogicalFilter>(std::move(predicate));
		filter->children.push_back(carrier(input_types, input_bindings));
		filter->ResolveOperatorTypes();
		auto captured_filter = NativeOperatorSnapshot::CaptureOperator(std::move(filter));
		auto filter_id = result.AddExpression(std::move(captured_filter.snapshot),
		                                      {NativeCandidateInput::ExistingGroup(children[0])});
		result.SetPartitionEstimate(filter_id,
		                            {children[0], cumulative[range], cumulative[range + 1], cumulative.back(),
		                             overlaps.empty() ? 0 : overlaps[range]},
		                            memo);
		auto ordered = snapshot.CopyOperatorWithoutChildren();
		ordered->children.push_back(carrier(input_types, input_bindings));
		ordered->ResolveOperatorTypes();
		auto captured_order = NativeOperatorSnapshot::CaptureOperator(std::move(ordered));
		auto order_id =
		    result.AddExpression(std::move(captured_order.snapshot), {NativeCandidateInput::NewExpression(filter_id)});
		union_children.push_back(carrier(op.types, snapshot.GetOutputBindings()));
		union_inputs.push_back(NativeCandidateInput::NewExpression(order_id));
	}
	auto combined = make_uniq<LogicalSetOperation>(union_index, op.types.size(), std::move(union_children),
	                                               LogicalOperatorType::LOGICAL_UNION, true, !ordered);
	combined->ResolveOperatorTypes();
	auto captured_union = NativeOperatorSnapshot::CaptureOperator(std::move(combined));
	result.partitioned_cover_root = result.AddExpression(std::move(captured_union.snapshot), std::move(union_inputs));
	result.partitioned_cover_source = source;
	result.partitioned_cover_memo = memo;
	step();
	return std::move(result);
}

void NativeCandidatePlan::SetPartitionEstimate(CandidateExpressionId expression, NativePartitionEstimate estimate,
                                               const Memo &memo) {
	CheckUnsealed();
	if (expression.index >= expressions.size() || estimate.lower_rows > estimate.upper_rows ||
	    estimate.upper_rows > estimate.total_rows) {
		throw InvalidInputException("Native partition estimate has invalid bounds");
	}
	if (partition_statistics_memo && partition_statistics_memo != optional_ptr<const Memo>(memo)) {
		throw InvalidInputException("Native partition estimates require a single Memo");
	}
	partition_statistics_memo = memo;
	expressions[expression.index].partition_estimate = estimate;
}

void NativeCandidatePlan::InheritRootPartitionEstimate(const Memo &memo, GroupExpressionId source) {
	auto estimate = memo.GetPartitionEstimate(source);
	if (estimate) {
		SetPartitionEstimate(CandidateExpressionId(expressions.size() - 1), *estimate, memo);
	}
}

NativeCandidateInput NativeCandidateInput::ExistingGroup(GroupId group) {
	return {group, CandidateExpressionId()};
}

NativeCandidateInput NativeCandidateInput::NewExpression(CandidateExpressionId expression) {
	return {GroupId(), expression};
}

CandidateExpressionId NativeCandidatePlan::AddExpression(unique_ptr<NativeOperatorSnapshot> snapshot,
                                                         vector<NativeCandidateInput> children) {
	CheckUnsealed();
	if (!snapshot || snapshot->GetChildOutputBindings().size() != children.size()) {
		throw InternalException("Native candidate expression has no snapshot or incompatible arity");
	}
	if (expressions.size() >= 100000) {
		throw InvalidInputException("Native candidate expression limit exceeded");
	}
	for (auto &child : children) {
		if (child.group.IsValid() == child.expression.IsValid()) {
			throw InternalException("Native candidate input requires exactly one group or expression");
		}
		if (child.expression.IsValid() && child.expression.index >= expressions.size()) {
			throw InvalidInputException("Native candidate input must reference an earlier expression");
		}
	}
	auto id = CandidateExpressionId(expressions.size());
	expressions.push_back({std::move(snapshot), std::move(children), GroupExpressionId(), nullopt});
	return id;
}

CandidateExpressionId NativeCandidatePlan::AddScanExpression(unique_ptr<NativeOperatorSnapshot> snapshot,
                                                             GroupExpressionId source) {
	if (!source.IsValid() || !snapshot || snapshot->GetOperator().type != LogicalOperatorType::LOGICAL_GET ||
	    !snapshot->GetChildOutputBindings().empty()) {
		throw InvalidInputException("Native scan candidate requires a source expression and a leaf scan");
	}
	auto id = AddExpression(std::move(snapshot), {});
	expressions[id.index].scan_source = source;
	return id;
}

CandidateExpressionId NativeCandidatePlan::AddEmptyScanExpression(unique_ptr<NativeOperatorSnapshot> snapshot,
                                                                  GroupExpressionId source) {
	if (!source.IsValid() || !snapshot || snapshot->GetOperator().type != LogicalOperatorType::LOGICAL_EMPTY_RESULT ||
	    !snapshot->GetChildOutputBindings().empty()) {
		throw InvalidInputException("Native empty scan candidate requires a source and a leaf empty result");
	}
	auto id = AddExpression(std::move(snapshot), {});
	expressions[id.index].scan_source = source;
	return id;
}

const NativeOperatorSnapshot &NativeCandidatePlan::GetRootSnapshot() const {
	CheckUnsealed();
	return RootSnapshot();
}

const vector<ColumnBinding> &NativeCandidatePlan::GetRootOutputBindings() const {
	return RootSnapshot().GetOutputBindings();
}

void NativeCandidatePlan::CheckUnsealed() const {
	if (partition_aggregate) {
		throw InvalidInputException("Cannot modify a sealed partition aggregate");
	}
	if (scan_pair) {
		throw InvalidInputException("Cannot modify a sealed aggregate scan pair");
	}
	if (empty_join) {
		throw InvalidInputException("Cannot modify or expose operator expressions in a sealed empty join");
	}
	if (volatile_projection) {
		throw InvalidInputException("Cannot modify or expose operator expressions in a sealed volatile projection");
	}
	if (auxiliary || row_number || shared_aggregate) {
		throw InvalidInputException("Cannot modify or expose operator expressions in a sealed %s candidate",
		                            auxiliary ? (auxiliary->scan.IsValid() ? "late fetch" : "TopKey")
		                                      : (row_number ? "row-number" : "shared aggregate"));
	}
}

const NativeOperatorSnapshot &NativeCandidatePlan::RootSnapshot() const {
	if (expressions.empty()) {
		throw InvalidInputException("Native candidate plan has no root expression");
	}
	return *expressions.back().snapshot;
}

idx_t NativeCandidatePlan::GetExpressionCount() const {
	return expressions.size();
}

} // namespace duckdb
