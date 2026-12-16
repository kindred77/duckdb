#include "duckdb/optimizer/cse_optimizer.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/execution/aggregate_plan.hpp"
#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/shared_expression_equality.hpp"

#include <algorithm>
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"

#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/binder.hpp"

namespace duckdb {

struct CSEOccurrencePaths {
	vector<idx_t> first;
	vector<vector<idx_t>> repeated;
	vector<idx_t> conditional;

	const vector<idx_t> &First() const {
		return repeated.empty() ? first : repeated.front();
	}

	void Append(const vector<idx_t> &path, bool short_circuited) {
		if (repeated.empty()) {
			repeated.push_back(std::move(first));
		}
		if (short_circuited) {
			conditional.push_back(repeated.size());
		}
		repeated.push_back(path);
	}
};

//! Resolve representatives against the current immutable projection, never a prior callback's references.
struct CSEProjectionCounts {
	unordered_map<hash_t, vector<idx_t>> buckets;
	vector<CSEOccurrencePaths> paths;
	idx_t root = 0;
	idx_t recorded = 0;
	optional<hash_t> pending_hash;
	idx_t collision = 0;
	idx_t collected = 0;
	vector<CommonSubExpression> expressions;

	const Expression &Resolve(const LogicalOperator &op, idx_t entry, const std::function<void()> &checkpoint) const {
		const auto &path = paths.at(entry).First();
		optional_ptr<const Expression> current = op.expressions.at(path.front()).get();
		for (idx_t level = 1; level < path.size(); level++) {
			idx_t index = 0;
			optional_ptr<const Expression> next;
			ExpressionIterator::EnumerateChildren(*current, [&](const Expression &child) {
				checkpoint();
				if (index++ == path[level]) {
					next = child;
				}
			});
			if (!next) {
				throw InternalException("Invalid CSE expression path");
			}
			current = next;
		}
		return *current;
	}
};

namespace {

struct CSEExpressionHash {
	optional_ptr<const std::function<void()>> checkpoint;

	hash_t operator()(const_reference<Expression> expr) const {
		if (checkpoint) {
			SharedExpressionEquality::ChargeExpressionTree(expr.get(), *checkpoint);
		}
		return expr.get().Hash();
	}
};

struct CSENode {
	idx_t count = 0;
	ProjectionIndex column_index;
	optional_idx analysis_index;
};

struct CSEAnalysisState {
	CSEAnalysisState(const std::function<void()> &checkpoint, CommonSubExpressionAnalysis &result)
	    : checkpoint(checkpoint), result(result), inline_filters(&checkpoint) {
	}

	void RecordOccurrence(CSENode &node, bool conditional) {
		if (!node.analysis_index.IsValid()) {
			node.analysis_index = occurrences.size();
			D_ASSERT(!conditional);
			occurrences.push_back({path, {}, {}});
			return;
		}
		occurrences[node.analysis_index.GetIndex()].Append(path, conditional);
	}

	void CountProjection(const Expression &expr, bool conditional) {
		// A stop inside a root re-enters its traversal. Only commit each occurrence once.
		if (visited++ < counts->recorded) {
			return;
		}
		if (!counts->pending_hash) {
			counts->pending_hash = CSEExpressionHash {&checkpoint}(expr);
		}
		auto &bucket = counts->buckets[*counts->pending_hash];
		// Only advance past a representative after the complete comparison rejects it.
		auto &collision = counts->collision;
		for (; collision < bucket.size(); collision++) {
			const auto entry = bucket[collision];
			const auto &representative = counts->Resolve(*projection, entry, checkpoint);
			if (SharedExpressionEquality {&checkpoint}(expr, representative)) {
				counts->paths[entry].Append(path, conditional);
				break;
			}
		}
		if (collision == bucket.size() && !conditional) {
			bucket.push_back(counts->paths.size());
			counts->paths.push_back({path, {}, {}});
		}
		counts->pending_hash = nullopt;
		collision = 0;
		counts->recorded++;
	}

	optional_ptr<const LogicalOperator> projection;
	optional_ptr<CSEProjectionCounts> counts;
	idx_t visited = 0;

	bool FirstInlineFilter(const Expression &expression) {
		const auto slot = inline_filters.Bind(expression, inline_origins.size());
		if (slot == inline_origins.size()) {
			inline_origins.push_back(path);
			return true;
		}
		result.inline_filter_sources.emplace(path, inline_origins[slot]);
		return false;
	}

	const std::function<void()> &checkpoint;
	CommonSubExpressionAnalysis &result;
	vector<idx_t> path;
	vector<CSEOccurrencePaths> occurrences;
	AggregateExpressionSlots inline_filters;
	vector<vector<idx_t>> inline_origins;
};

//! The CSEReplacementState
struct CSEReplacementState {
	explicit CSEReplacementState(optional_ptr<CSEAnalysisState> analysis_p = nullptr)
	    : analysis(analysis_p), expression_count(0, CSEExpressionHash {analysis ? &analysis->checkpoint : nullptr},
	                                             SharedExpressionEquality {analysis ? &analysis->checkpoint : nullptr}),
	      counted_filters(0, expression_count.hash_function(), expression_count.key_eq()) {
	}

	optional_ptr<CSEAnalysisState> analysis;
	//! The projection index of the new projection
	TableIndex projection_index;
	//! Map of expression -> CSENode
	unordered_map<const_reference<Expression>, CSENode, CSEExpressionHash, SharedExpressionEquality> expression_count;
	//! Map of column bindings to column indexes in the projection expression list
	column_binding_map_t<ProjectionIndex> column_map;
	//! The set of expressions of the resulting projection
	vector<unique_ptr<Expression>> expressions;
	//! Cached expressions that are kept around so the expression_map always contains valid expressions
	vector<unique_ptr<Expression>> cached_expressions;
	//! Short circuit argument tracking
	bool short_circuited = false;
	//! True while visiting the child of a TRY or HAS_ERROR, whose errors must stay inside the capture
	bool inside_try = false;
	//! Whether the root of each aggregate filter stays intact (ungrouped aggregates evaluate their filters directly)
	bool keep_aggregate_filters = false;
	//! True when visiting the root of a kept filter; its sub-expressions are still extracted
	bool at_kept_filter_root = false;
	//! The kept filters counted so far; identical filters are evaluated once, so they are counted once
	unordered_set<const_reference<Expression>, CSEExpressionHash, SharedExpressionEquality> counted_filters;
};

static bool IsInlineAggregateFilter(const CSEReplacementState &state, const Expression &parent,
                                    const Expression &child) {
	return state.keep_aggregate_filters && parent.GetExpressionClass() == ExpressionClass::BOUND_AGGREGATE &&
	       parent.Cast<BoundAggregateExpression>().GetFilter().get() == &child;
}

bool SkipCSESubtree(ExpressionClass expression_class) {
	// we only consider expressions with children for CSE elimination
	switch (expression_class) {
	case ExpressionClass::BOUND_COLUMN_REF:
	case ExpressionClass::BOUND_CONSTANT:
	case ExpressionClass::BOUND_PARAMETER:
	// a lambda has no value of its own, so there is nothing to share between two occurrences of it
	case ExpressionClass::BOUND_LAMBDA:
		return true;
	default:
		return false;
	}
}

void CountExpressions(const Expression &expr, CSEReplacementState &state, bool nonvolatile_ancestor = false,
                      bool inline_filter = false) {
	if (state.analysis) {
		state.analysis->checkpoint();
	}
	const auto expression_class = expr.GetExpressionClass();
	if (SkipCSESubtree(expression_class)) {
		return;
	}
	if (state.analysis && !nonvolatile_ancestor) {
		// The native volatility check visits descendants unless an ancestor already established the result.
		ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) {
			SharedExpressionEquality::ChargeExpressionTree(child, state.analysis->checkpoint);
		});
	}
	const bool nonvolatile = nonvolatile_ancestor || !expr.IsVolatile();
	// The planner evaluates volatile filters in separate projection slots.
	const bool kept_filter_root = inline_filter && nonvolatile;
	if (kept_filter_root) {
		const bool first_filter =
		    state.analysis ? state.analysis->FirstInlineFilter(expr) : state.counted_filters.insert(expr).second;
		if (!first_filter) {
			return;
		}
	}
	// Selection can skip conjunction children that a projection would evaluate eagerly.
	// Memo analysis already excludes fallible candidates after counting.
	if (expression_class != ExpressionClass::BOUND_AGGREGATE && nonvolatile && !state.inside_try && !kept_filter_root &&
	    (state.analysis || expression_class != ExpressionClass::BOUND_CONJUNCTION || !expr.CanThrow())) {
		if (state.analysis && state.analysis->counts) {
			state.analysis->CountProjection(expr, state.short_circuited);
		} else {
			// The first occurrence must be unconditional.
			auto node = state.short_circuited ? state.expression_count.find(expr)
			                                  : state.expression_count.try_emplace(expr).first;
			if (node != state.expression_count.end()) {
				node->second.count++;
				if (state.analysis) {
					state.analysis->RecordOccurrence(node->second, state.short_circuited);
				}
			}
		}
	}

	idx_t child_index = 0;
	auto count_child = [&](const Expression &child) {
		if (state.analysis) {
			state.analysis->path.push_back(child_index++);
		}
		CountExpressions(child, state, nonvolatile, IsInlineAggregateFilter(state, expr, child));
		if (state.analysis) {
			state.analysis->path.pop_back();
		}
	};

	// Only the first child is guaranteed to run in a short-circuiting expression.
	if (expression_class == ExpressionClass::BOUND_CONJUNCTION || expression_class == ExpressionClass::BOUND_CASE ||
	    expr.GetExpressionType() == ExpressionType::OPERATOR_COALESCE) {
		// Save the short circuit reference
		const auto save_short_circuit = state.short_circuited;
		ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) {
			count_child(child);
			state.short_circuited = true;
		});
		state.short_circuited = save_short_circuit;
		return;
	}
	switch (expression_class) {
	case ExpressionClass::BOUND_OPERATOR: {
		const auto save_inside_try = state.inside_try;
		const auto expression_type = expr.GetExpressionType();
		if (expression_type == ExpressionType::OPERATOR_TRY || expression_type == ExpressionType::OPERATOR_HAS_ERROR) {
			state.inside_try = true;
		}
		ExpressionIterator::EnumerateChildren(expr, count_child);
		state.inside_try = save_inside_try;
		break;
	}
	default:
		ExpressionIterator::EnumerateChildren(expr, count_child);
		break;
	}
}

void PerformCSEReplacement(unique_ptr<Expression> &expr_ptr, CSEReplacementState &state) {
	Expression &expr = *expr_ptr;
	const bool kept_filter_root = state.at_kept_filter_root;
	state.at_kept_filter_root = false;
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		auto &bound_column_ref = expr.Cast<BoundColumnRefExpression>();
		// bound column ref, check if this one has already been recorded in the expression list
		auto column_entry = state.column_map.find(bound_column_ref.Binding());
		if (column_entry == state.column_map.end()) {
			// not there yet: push the expression
			auto new_col_ref = make_uniq<BoundColumnRefExpression>(
			    bound_column_ref.GetAlias(), bound_column_ref.GetReturnType(), bound_column_ref.Binding());
			auto new_column_index = ColumnBinding::PushExpression(state.expressions, std::move(new_col_ref));
			state.column_map[bound_column_ref.Binding()] = new_column_index;
			expr_ptr = bound_column_ref.WithBinding(ColumnBinding(state.projection_index, new_column_index));
		} else {
			// else: just point the column reference at the existing column
			expr_ptr = bound_column_ref.WithBinding(ColumnBinding(state.projection_index, column_entry->second));
		}
		return;
	}
	// check if this child is eligible for CSE elimination
	auto found =
	    state.inside_try || kept_filter_root ? state.expression_count.end() : state.expression_count.find(expr);
	if (found != state.expression_count.end()) {
		auto &node = found->second;
		if (node.count > 1 && !BoundCaseOperandExpression::HasFreeReference(expr)) {
			// this expression occurs more than once! push it into the projection
			// check if it has already been pushed into the projection
			auto alias = expr.GetAlias();
			auto type = expr.GetReturnType();
			if (!node.column_index.IsValid()) {
				// has not been pushed yet: push it
				node.column_index = ColumnBinding::PushExpression(state.expressions, std::move(expr_ptr));
			} else {
				state.cached_expressions.push_back(std::move(expr_ptr));
			}
			// replace the original expression with a bound column ref
			expr_ptr = make_uniq<BoundColumnRefExpression>(alias, type,
			                                               ColumnBinding(state.projection_index, node.column_index));
			return;
		}
	}
	// this expression only occurs once, we can't perform CSE elimination
	// look into the children to see if we can replace them
	const auto save_inside_try = state.inside_try;
	const auto expression_type = expr.GetExpressionType();
	if (expression_type == ExpressionType::OPERATOR_TRY || expression_type == ExpressionType::OPERATOR_HAS_ERROR) {
		state.inside_try = true;
	}
	ExpressionIterator::EnumerateChildren(expr, [&](unique_ptr<Expression> &child) {
		state.at_kept_filter_root = IsInlineAggregateFilter(state, expr, *child) && !child->IsVolatile();
		PerformCSEReplacement(child, state);
	});
	state.inside_try = save_inside_try;
}

void CountOperatorExpressions(const LogicalOperator &op, CSEReplacementState &state) {
	if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		const auto &aggregate = op.Cast<LogicalAggregate>();
		state.keep_aggregate_filters = aggregate.groups.empty() && aggregate.grouping_sets.size() <= 1;
	}
	idx_t root = 0;
	LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *child) {
		if (state.analysis) {
			state.analysis->path = {root++};
		}
		CountExpressions(**child, state);
	});
}

bool HasVisibleExpressionTree(const Expression &expr, idx_t remaining_depth, idx_t &candidates,
                              const std::function<void()> &checkpoint) {
	checkpoint();
	if (!remaining_depth || expr.GetExpressionClass() == ExpressionClass::BOUND_SUBQUERY ||
	    (expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
	     expr.Cast<BoundFunctionExpression>().Function().HasBindLambdaCallback())) {
		return false;
	}
	// An upper bound suffices. Keep validating descendants even when counting would skip them.
	if (candidates < 2 && expr.GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE &&
	    !SkipCSESubtree(expr.GetExpressionClass())) {
		candidates++;
	}
	bool visible = true;
	ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) {
		if (visible) {
			visible = HasVisibleExpressionTree(child, remaining_depth - 1, candidates, checkpoint);
		}
	});
	return visible;
}

bool CollectShareableInputs(const Expression &expr, const column_binding_map_t<idx_t> &input_bindings,
                            column_binding_set_t &used, vector<ColumnBinding> &ordered, idx_t &node_count,
                            const std::function<void()> &checkpoint) {
	checkpoint();
	node_count++;
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_COLUMN_REF: {
		const auto &column = expr.Cast<BoundColumnRefExpression>();
		if (column.Depth() || !input_bindings.count(column.Binding())) {
			return false;
		}
		if (used.insert(column.Binding()).second) {
			ordered.push_back(column.Binding());
		}
		return true;
	}
	case ExpressionClass::BOUND_AGGREGATE:
	case ExpressionClass::BOUND_WINDOW:
	case ExpressionClass::BOUND_PARAMETER:
	case ExpressionClass::BOUND_REF:
	case ExpressionClass::BOUND_LAMBDA:
	case ExpressionClass::BOUND_LAMBDA_REF:
	case ExpressionClass::BOUND_CASE_OPERAND:
	case ExpressionClass::BOUND_UNNEST:
		return false;
	default:
		break;
	}
	if (ExpressionBarrier::IsBarrier(expr) || expr.GetExpressionType() == ExpressionType::OPERATOR_TRY ||
	    expr.GetExpressionType() == ExpressionType::OPERATOR_HAS_ERROR) {
		return false;
	}
	bool shareable = true;
	ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) {
		if (shareable) {
			shareable = CollectShareableInputs(child, input_bindings, used, ordered, node_count, checkpoint);
		}
	});
	return shareable;
}

} // namespace

bool CommonSubExpressionOptimizer::MayHaveCommonSubExpressions(const LogicalOperator &op) {
	// Keep pre-binding work bounded. Wider or deeper trees use the budgeted analysis.
	idx_t remaining = STANDARD_VECTOR_SIZE;
	auto only_leaves = [&](const vector<unique_ptr<Expression>> &items) {
		if (items.size() > remaining) {
			return false;
		}
		remaining -= items.size();
		return std::all_of(items.begin(), items.end(), [](const unique_ptr<Expression> &item) {
			return SkipCSESubtree(item->GetExpressionClass());
		});
	};
	const bool aggregate = op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
	if (!aggregate && op.type != LogicalOperatorType::LOGICAL_PROJECTION) {
		return false;
	}
	if (op.expressions.size() > remaining) {
		return true;
	}
	remaining -= op.expressions.size();
	if (aggregate && !only_leaves(op.Cast<LogicalAggregate>().groups)) {
		return true;
	}
	bool found_scalar = false;
	for (const auto &expr : op.expressions) {
		const auto type = expr->GetExpressionClass();
		if (SkipCSESubtree(type)) {
			continue;
		}
		if (type == ExpressionClass::BOUND_AGGREGATE) {
			const auto &agg = expr->Cast<BoundAggregateExpression>();
			if (agg.GetFilter() || agg.GetOrderBys() || !only_leaves(agg.GetChildren())) {
				return true;
			}
			continue;
		}
		if (found_scalar || type != ExpressionClass::BOUND_FUNCTION ||
		    !only_leaves(expr->Cast<BoundFunctionExpression>().GetChildren())) {
			return true;
		}
		found_scalar = true;
	}
	return false;
}

optional<CommonSubExpressionAnalysis> CommonSubExpressionOptimizer::Analyze(const LogicalOperator &op,
                                                                            const vector<ColumnBinding> &input_bindings,
                                                                            idx_t maximum_depth,
                                                                            const std::function<void()> &checkpoint,
                                                                            optional_ptr<InputProgress> progress) {
	checkpoint();
	CommonSubExpressionAnalysis result;
	if (op.type != LogicalOperatorType::LOGICAL_PROJECTION &&
	    op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		return result;
	}
	auto &inputs = progress ? progress->slots : result.input_slots;
	idx_t first = 0;
	auto &next = progress ? progress->next : first;
	auto index_inputs = [&]() {
		for (; next < input_bindings.size(); next++) {
			checkpoint();
			inputs.emplace(input_bindings[next], next);
		}
	};
	// A repeated expression already requested this index. Finish it before repeating tree analysis.
	if (next) {
		index_inputs();
	}
	const bool projection = progress && op.type == LogicalOperatorType::LOGICAL_PROJECTION;
	idx_t candidates = 0;
	if (projection) {
		// Commit a root only after all descendants have passed visibility checks.
		for (; progress->visible < op.expressions.size(); progress->visible++) {
			const auto &expr = *op.expressions[progress->visible];
			candidates = progress->candidates;
			if (!HasVisibleExpressionTree(expr, maximum_depth, candidates, checkpoint)) {
				return nullopt;
			}
			if (!SkipCSESubtree(expr.GetExpressionClass())) {
				progress->scalar_roots.push_back(progress->visible);
			}
			progress->candidates = candidates;
		}
		candidates = progress->candidates;
	} else {
		bool visible = true;
		LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *expr) {
			if (visible) {
				visible = HasVisibleExpressionTree(**expr, maximum_depth, candidates, checkpoint);
			}
		});
		if (!visible) {
			return nullopt;
		}
	}
	if (candidates < 2) {
		return result;
	}
	CSEAnalysisState analysis(checkpoint, result);
	CSEReplacementState state(analysis);
	auto collect = [&](const Expression &expr, CSEOccurrencePaths &paths, vector<CommonSubExpression> &expressions) {
		if (inputs.empty()) {
			index_inputs();
		}
		column_binding_set_t used;
		vector<ColumnBinding> ordered;
		idx_t node_count = 0;
		if (CollectShareableInputs(expr, inputs, used, ordered, node_count, checkpoint) && !expr.CanThrow()) {
			expressions.push_back(
			    {std::move(paths.repeated), node_count, std::move(ordered), std::move(paths.conditional)});
		}
	};
	if (projection) {
		if (!progress->counts) {
			progress->counts = make_shared_ptr<CSEProjectionCounts>();
		}
		auto &counts = *progress->counts;
		analysis.projection = op;
		analysis.counts = counts;
		for (; counts.root < progress->scalar_roots.size(); counts.root++) {
			auto root = progress->scalar_roots[counts.root];
			analysis.path = {root};
			analysis.visited = 0;
			CountExpressions(*op.expressions[root], state);
			counts.recorded = 0;
		}
		// First unconditional occurrences are already in visitor order.
		for (; counts.collected < counts.paths.size(); counts.collected++) {
			checkpoint();
			auto &paths = counts.paths[counts.collected];
			if (!paths.repeated.empty()) {
				collect(counts.Resolve(op, counts.collected, checkpoint), paths, counts.expressions);
			}
		}
		result.expressions = std::move(counts.expressions);
		result.input_slots = std::move(progress->slots);
		*progress = InputProgress();
		return result;
	}
	CountOperatorExpressions(op, state);
	for (const auto &entry : state.expression_count) {
		checkpoint();
		if (entry.second.count > 1) {
			collect(entry.first.get(), analysis.occurrences[entry.second.analysis_index.GetIndex()],
			        result.expressions);
		}
	}
	std::sort(result.expressions.begin(), result.expressions.end(),
	          [&](const CommonSubExpression &lhs, const CommonSubExpression &rhs) {
		          checkpoint();
		          return lhs.occurrences.front() < rhs.occurrences.front();
	          });
	if (progress) {
		result.input_slots = std::move(progress->slots);
		progress->next = 0;
	}
	return result;
}

void CommonSubExpressionOptimizer::VisitOperator(LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_PROJECTION:
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		ExtractCommonSubExpressions(op);
		break;
	default:
		break;
	}
	LogicalOperatorVisitor::VisitOperator(op);
}

void CommonSubExpressionOptimizer::ExtractCommonSubExpressions(LogicalOperator &op) {
	D_ASSERT(op.children.size() == 1);

	// first we count for each expression with children how many types it occurs
	CSEReplacementState state;
	CountOperatorExpressions(op, state);
	// check if there are any expressions to extract
	bool perform_replacement = false;
	for (auto &expr : state.expression_count) {
		if (expr.second.count > 1) {
			perform_replacement = true;
			break;
		}
	}
	if (!perform_replacement) {
		// no CSEs to extract
		return;
	}
	state.projection_index = binder.GenerateTableIndex();
	// we found common subexpressions to extract
	// now we iterate over all the expressions and perform the actual CSE elimination

	LogicalOperatorVisitor::EnumerateExpressions(
	    op, [&](unique_ptr<Expression> *child) { PerformCSEReplacement(*child, state); });
	D_ASSERT(state.expressions.size() > 0);
	// create a projection node as the child of this node
	auto projection = make_uniq<LogicalProjection>(state.projection_index, std::move(state.expressions));
	if (op.children[0]->has_estimated_cardinality) {
		projection->SetEstimatedCardinality(op.children[0]->estimated_cardinality);
	}
	projection->children.push_back(std::move(op.children[0]));
	op.children[0] = std::move(projection);
}

} // namespace duckdb
