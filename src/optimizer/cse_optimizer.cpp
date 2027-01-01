#include "duckdb/optimizer/cse_optimizer.hpp"
#include "duckdb/optimizer/projection_batch.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/operator/add.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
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

struct CSETreeWork {
	// Both counts are bounded by the number of nodes in the path index.
	uint32_t nodes = 0;
	uint32_t child_lookup_work = 0;
	idx_t comparison = 0;
	optional<bool> nonvolatile;
	bool entered = false;
	bool counted = false;
};

static void RestoreCSEPath(const CSEPathIndex &index, idx_t node, vector<idx_t> &path) {
	path.clear();
	while (true) {
		const auto &entry = index.entries.at(node);
		path.push_back(entry.slot);
		if (entry.parent == node) {
			break;
		}
		node = entry.parent;
	}
	std::reverse(path.begin(), path.end());
}

vector<idx_t> CSEPathIndex::GetPath(idx_t node) const {
	vector<idx_t> path;
	RestoreCSEPath(*this, node, path);
	return path;
}

struct CSEOccurrencePaths {
	uint32_t first;
	vector<uint32_t> repeated;
	vector<idx_t> conditional;
	idx_t lookup_work;
	idx_t comparison_work;
	idx_t nodes;
	bool needs_unconditional;

	void Append(uint32_t node, bool short_circuited) {
		if (repeated.empty()) {
			repeated.push_back(first);
		}
		if (needs_unconditional && !short_circuited) {
			// Slot selection starts with the full-batch occurrence, even if a guarded use was visited first.
			std::swap(repeated.front(), node);
			needs_unconditional = false;
			short_circuited = true;
		}
		if (short_circuited) {
			conditional.push_back(repeated.size());
		}
		repeated.push_back(node);
	}
};

//! Match LogicalOperatorVisitor order without revisiting earlier roots on each resume.
static idx_t CSEGroupCount(const LogicalOperator &op) {
	return op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY ? op.Cast<LogicalAggregate>().groups.size()
	                                                                      : 0;
}

static const Expression &CSERoot(const LogicalOperator &op, idx_t index) {
	const auto groups = CSEGroupCount(op);
	return index < groups ? *op.Cast<LogicalAggregate>().groups.at(index) : *op.expressions.at(index - groups);
}

//! Use the same child positions as ExpressionIterator.
static optional_ptr<const Expression> IndexedCSEChild(const Expression &expr, idx_t slot) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_FUNCTION:
		return *expr.Cast<BoundFunctionExpression>().GetChildren().at(slot);
	case ExpressionClass::BOUND_CONJUNCTION:
		return *expr.Cast<BoundConjunctionExpression>().GetChildren().at(slot);
	case ExpressionClass::BOUND_OPERATOR:
		return *expr.Cast<BoundOperatorExpression>().GetChildren().at(slot);
	case ExpressionClass::BOUND_CASE: {
		auto &branch = expr.Cast<BoundCaseExpression>();
		if (branch.Operand()) {
			if (!slot) {
				return *branch.Operand();
			}
			slot--;
		}
		auto &checks = branch.CaseChecks();
		if (slot == 2 * checks.size()) {
			return branch.Else();
		}
		auto &check = checks.at(slot / 2);
		return slot % 2 ? *check.then_expr : *check.when_expr;
	}
	default:
		return nullptr;
	}
}

//! Resolve representatives against the current immutable operator, never a prior callback's references.
struct CSEOperatorCounts {
	unordered_map<hash_t, vector<idx_t>> buckets;
	unordered_map<hash_t, vector<idx_t>> filter_buckets;
	map<vector<idx_t>, vector<idx_t>> slot_sources;
	CSEPathIndex index;
	vector<idx_t> lookup_path;
	vector<CSEOccurrencePaths> paths;
	idx_t root = 0;
	vector<CSETreeWork> tree;
	vector<idx_t> offsets;
	vector<idx_t> root_work;
	idx_t start = 0;
	idx_t counted_until = 0;
	idx_t paid = 0;
	optional<hash_t> pending_hash;
	idx_t collision = 0;
	optional_idx first_checked_add;
	idx_t collected = 0;
	bool collecting = false;
	vector<CommonSubExpression> expressions;

	//! The current native operation starts only after its measured work has been charged.
	void Charge(idx_t units, const std::function<void()> &checkpoint) {
		while (paid < units) {
			checkpoint();
			paid++;
		}
		paid = 0;
	}

	const Expression &Resolve(const LogicalOperator &op, idx_t entry) {
		RestoreCSEPath(index, paths.at(entry).first, lookup_path);
		const auto &path = lookup_path;
		optional_ptr<const Expression> current = CSERoot(op, path.front());
		for (idx_t level = 1; level < path.size(); level++) {
			if (auto child = IndexedCSEChild(*current, path[level])) {
				current = child;
				continue;
			}
			idx_t index = 0;
			optional_ptr<const Expression> next;
			ExpressionIterator::EnumerateChildren(*current, [&](const Expression &child) {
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

struct CSENode {
	idx_t count = 0;
	ProjectionIndex column_index;
};

// Match only the native integer kernels. Overloads can have the same name and argument types.
static bool IsCommutativeColumnAdd(const Expression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION || expr.GetReturnType() != LogicalType::INTEGER ||
	    expr.GetReturnType().HasAlias()) {
		return false;
	}
	const auto &call = expr.Cast<BoundFunctionExpression>();
	const auto &args = call.GetChildren();
	if (args.size() != 2 || call.BindInfo() || call.Function().GetName() != "+") {
		return false;
	}
	for (auto &arg : args) {
		if (arg->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
		    arg->GetReturnType() != LogicalType::INTEGER || arg->GetReturnType().HasAlias() ||
		    arg->Cast<BoundColumnRefExpression>().Depth()) {
			return false;
		}
	}
	using Callback = void (*)(DataChunk &, ExpressionState &, Vector &);
	const auto callback = call.Function().GetFunctionCallback();
	const auto target = callback.target<Callback>();
	return target && (*target == &ScalarFunction::BinaryFunction<int32_t, int32_t, int32_t, AddOperatorOverflowCheck> ||
	                  *target == &ScalarFunction::BinaryFunction<int32_t, int32_t, int32_t, AddOperator>);
}

struct CSEAnalysisState {
	CSEAnalysisState(const std::function<void()> &checkpoint, const LogicalOperator &op, CSEOperatorCounts &counts)
	    : checkpoint(checkpoint), op(op), counts(counts) {
	}

	bool IsProjectedAggregateInput(uint32_t node) const {
		if (op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			return false;
		}
		const auto &child = counts.index.entries.at(node);
		const auto &root = counts.index.entries.at(child.parent);
		if (child.parent == node || root.parent != child.parent || root.slot < CSEGroupCount(op)) {
			return false;
		}
		const auto &aggregate = CSERoot(op, root.slot).Cast<BoundAggregateExpression>();
		if (aggregate.IsDistinct() || aggregate.StateExportMode() == AggregateStateExportMode::STATE_EXPORT) {
			return false;
		}
		// Sorted aggregate binding reuses argument slots or appends the order keys to the projection.
		const auto arguments = aggregate.GetChildren().size();
		return child.slot < arguments ||
		       (arguments && aggregate.GetOrderBys() && child.slot >= arguments + idx_t(bool(aggregate.GetFilter())));
	}

	//! Return false when the physical aggregate already evaluates this entire subtree once.
	bool Record(uint32_t node, const Expression &expr, bool conditional, bool kept_filter, const CSETreeWork &work) {
		const bool commute = op.type == LogicalOperatorType::LOGICAL_PROJECTION && IsCommutativeColumnAdd(expr) &&
		                     (counts.index.entries[node].parent == node || !expr.CanThrow());
		if (!counts.pending_hash) {
			// Repeated unary functions can cancel in the native XOR hash. Equal trees have equal node counts.
			counts.Charge(work.nodes, checkpoint);
			if (commute) {
				if (!counts.first_checked_add.IsValid() && expr.CanThrow()) {
					counts.first_checked_add = node;
				}
				const auto &args = expr.Cast<BoundFunctionExpression>().GetChildren();
				const auto left = args[0]->Hash();
				const auto right = args[1]->Hash();
				counts.pending_hash = CombineHash(MinValue(left, right), MaxValue(left, right));
			} else {
				counts.pending_hash = CombineHash(expr.Hash(), Hash<idx_t>(work.nodes));
			}
		}
		auto &bucket = (kept_filter ? counts.filter_buckets : counts.buckets)[*counts.pending_hash];
		auto new_class = [&]() {
			return CSEOccurrencePaths {node,       {},         {}, lookup_work, work.nodes + work.comparison,
			                           work.nodes, conditional};
		};
		bool reuse_slot = false;
		// Only advance past a representative after the complete comparison rejects it.
		auto &collision = counts.collision;
		for (; collision < bucket.size(); collision++) {
			const auto entry = bucket[collision];
			// Pay for lookup and both operands before the indivisible native comparison.
			const auto &origin = counts.paths[entry];
			const auto required = origin.lookup_work + origin.comparison_work + work.nodes + work.comparison;
			counts.Charge(required, checkpoint);
			const auto &representative = counts.Resolve(op, entry);
			bool matches = SharedExpressionEquality {nullptr}(expr, representative);
			if (!matches && commute && IsCommutativeColumnAdd(representative)) {
				const auto &lhs = expr.Cast<BoundFunctionExpression>();
				const auto &rhs = representative.Cast<BoundFunctionExpression>();
				matches = lhs.Function() == rhs.Function() && lhs.GetChildren()[0]->Equals(*rhs.GetChildren()[1]) &&
				          lhs.GetChildren()[1]->Equals(*rhs.GetChildren()[0]);
			}
			if (matches) {
				reuse_slot =
				    kept_filter || (IsProjectedAggregateInput(node) && IsProjectedAggregateInput(origin.first));
				if (reuse_slot) {
					const auto path = counts.index.GetPath(node);
					counts.slot_sources.emplace(path, counts.index.GetPath(origin.first));
					// Copy the rewritten slot source after visiting the duplicate root.
					counts.root_work.at(path.front())++;
				} else if (origin.needs_unconditional && !conditional && counts.index.entries.at(node).parent != node) {
					// Only an output root guarantees a full input independent of enclosing expression selection.
					counts.paths[entry] = new_class();
				} else {
					counts.paths[entry].Append(node, conditional);
				}
				break;
			}
		}
		const bool first = collision == bucket.size();
		const bool later_output =
		    op.type == LogicalOperatorType::LOGICAL_PROJECTION && counts.root + 1 < counts.offsets.size();
		if (first && (kept_filter || !conditional || later_output)) {
			bucket.push_back(counts.paths.size());
			counts.paths.push_back(new_class());
		}
		counts.pending_hash = nullopt;
		collision = 0;
		return !reuse_slot;
	}

	const std::function<void()> &checkpoint;
	const LogicalOperator &op;
	CSEOperatorCounts &counts;
	idx_t next = 0;
	idx_t lookup_work = 0;
};

//! The CSEReplacementState
static bool KeepAggregateFilters(const LogicalOperator &op);

struct CSEReplacementState {
	explicit CSEReplacementState(optional_ptr<CSEAnalysisState> analysis_p = nullptr) : analysis(analysis_p) {
	}

	optional_ptr<CSENode> Replacement(const Expression &expr, bool additional_use = false) {
		auto found = expression_count.find(expr);
		if (found == expression_count.end() || (!additional_use && found->second.count <= 1) ||
		    BoundCaseOperandExpression::HasFreeReference(expr) || ExpressionBarrier::Contains(expr)) {
			return nullptr;
		}
		return found->second;
	}

	optional_ptr<const std::function<void()>> checkpoint;
	optional_ptr<CSEAnalysisState> analysis;
	//! The projection index of the new projection
	TableIndex projection_index;
	//! Map of expression -> CSENode
	unordered_map<const_reference<Expression>, CSENode, ExpressionHashFunction<Expression>, SharedExpressionEquality>
	    expression_count;
	//! Map of column bindings to column indexes in the projection expression list
	column_binding_map_t<ProjectionIndex> column_map;
	//! The set of expressions of the resulting projection
	vector<unique_ptr<Expression>> expressions;
	//! Cached expressions that are kept around so the expression_map always contains valid expressions
	vector<unique_ptr<Expression>> cached_expressions;
	//! Short circuit argument tracking
	bool short_circuited = false;
	//! Only remap column references inside an error capture or expression barrier
	bool protected_input = false;
	//! Whether the root of each aggregate filter stays intact (ungrouped aggregates evaluate their filters directly)
	bool keep_aggregate_filters = false;
	//! The kept filters counted so far; identical filters are evaluated once, so they are counted once
	unordered_set<const_reference<Expression>, ExpressionHashFunction<Expression>, SharedExpressionEquality>
	    counted_filters;
};

static bool IsKeptAggregateFilter(const CSEReplacementState &state, const Expression &parent, const Expression &child) {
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
                      bool kept_filter = false, bool full_batch = false) {
	const auto expression_class = expr.GetExpressionClass();
	if (state.checkpoint) {
		(*state.checkpoint)();
	}
	const auto index = state.analysis ? state.analysis->next++ : 0;
	optional_ptr<CSETreeWork> work;
	if (state.analysis) {
		work = state.analysis->counts.tree.at(index);
		if (index + work->nodes <= state.analysis->counts.counted_until) {
			state.analysis->next = index + work->nodes;
			return;
		}
		if (!work->entered) {
			state.analysis->checkpoint();
			work->entered = true;
		}
	}
	if (SkipCSESubtree(expression_class) || ExpressionBarrier::IsBarrier(expr)) {
		if (work) {
			state.analysis->next = index + work->nodes;
			state.analysis->counts.counted_until = state.analysis->next;
		}
		return;
	}
	bool nonvolatile = nonvolatile_ancestor;
	if (!nonvolatile && work) {
		if (!work->nonvolatile) {
			state.analysis->counts.Charge(work->nodes - 1, state.analysis->checkpoint);
			work->nonvolatile = !expr.IsVolatile();
		}
		nonvolatile = *work->nonvolatile;
	} else if (!nonvolatile) {
		nonvolatile = !expr.IsVolatile();
	}
	if (!work || !work->counted) {
		// Count a nonvolatile aggregate filter once per physical slot.
		if (kept_filter && nonvolatile) {
			const bool first = work ? state.analysis->Record(NumericCast<uint32_t>(index), expr, false, true, *work)
			                        : state.counted_filters.insert(expr).second;
			if (!first) {
				if (work) {
					state.analysis->next = index + work->nodes;
					state.analysis->counts.counted_until = state.analysis->next;
				}
				return;
			}
		} else if (expression_class != ExpressionClass::BOUND_AGGREGATE && nonvolatile && !state.protected_input &&
		           (work || expression_class != ExpressionClass::BOUND_CONJUNCTION || !expr.CanThrow())) {
			if (work) {
				if (!state.analysis->Record(NumericCast<uint32_t>(index), expr, state.short_circuited, false, *work)) {
					state.analysis->next = index + work->nodes;
					state.analysis->counts.counted_until = state.analysis->next;
					return;
				}
			} else {
				auto node = state.short_circuited ? state.expression_count.find(expr)
				                                  : state.expression_count.try_emplace(expr).first;
				if (node != state.expression_count.end()) {
					node->second.count++;
				}
			}
		}
		if (work) {
			work->counted = true;
			state.analysis->counts.counted_until = index + 1;
		}
	}

	idx_t child_index = 0;
	auto count_child = [&](const Expression &child) {
		if (state.analysis) {
			state.analysis->lookup_work += work->child_lookup_work;
		}
		const bool child_batch = full_batch && PassesProjectionBatch(expr, child_index);
		child_index++;
		CountExpressions(child, state, nonvolatile, IsKeptAggregateFilter(state, expr, child), child_batch);
		if (state.analysis) {
			state.analysis->lookup_work -= work->child_lookup_work;
		}
	};

	// A default-null function stops at the first constant NULL vector, even one produced at run time.
	if (expression_class == ExpressionClass::BOUND_FUNCTION &&
	    expr.Cast<BoundFunctionExpression>().Function().GetNullHandling() ==
	        FunctionNullHandling::DEFAULT_NULL_HANDLING) {
		const auto saved = state.short_circuited;
		ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) {
			count_child(child);
			if (child.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
			    child.Cast<BoundConstantExpression>().GetValue().IsNull()) {
				state.short_circuited = true;
			}
		});
		state.short_circuited = saved;
		return;
	}

	// A projected AND/OR executes every child on the same input selection.
	if (full_batch && expression_class == ExpressionClass::BOUND_CONJUNCTION) {
		ExpressionIterator::EnumerateChildren(expr, count_child);
		return;
	}

	if (expression_class == ExpressionClass::BOUND_CONJUNCTION || expression_class == ExpressionClass::BOUND_CASE ||
	    expr.GetExpressionType() == ExpressionType::OPERATOR_COALESCE) {
		const auto save_short_circuit = state.short_circuited;
		// Inline filters use Select, which can evaluate any conjunction child first.
		if (kept_filter && nonvolatile && expression_class == ExpressionClass::BOUND_CONJUNCTION &&
		    (!state.analysis || KeepAggregateFilters(state.analysis->op))) {
			state.short_circuited = true;
		}
		ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) {
			// CASE tests use Select, which can reorder a conjunction before evaluating its first child.
			if (expression_class == ExpressionClass::BOUND_CASE &&
			    child.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION &&
			    expr.Cast<BoundCaseExpression>().Operand().get() != &child) {
				state.short_circuited = true;
			}
			count_child(child);
			state.short_circuited = true;
		});
		state.short_circuited = save_short_circuit;
		return;
	}
	switch (expression_class) {
	case ExpressionClass::BOUND_OPERATOR: {
		const auto save_protected_input = state.protected_input;
		const auto expression_type = expr.GetExpressionType();
		if (expression_type == ExpressionType::OPERATOR_TRY || expression_type == ExpressionType::OPERATOR_HAS_ERROR) {
			state.protected_input = true;
		}
		ExpressionIterator::EnumerateChildren(expr, count_child);
		state.protected_input = save_protected_input;
		break;
	}
	default:
		ExpressionIterator::EnumerateChildren(expr, count_child);
		break;
	}
}

Expression &CSEInput(unique_ptr<Expression> &input) {
	return *input;
}

const Expression &CSEInput(const Expression &input) {
	return input;
}

// Both prediction and rewriting stop at the first expression projected on each path.
template <class INPUT, class VISITOR>
void VisitProjectionInputs(INPUT &input, CSEReplacementState &state, VISITOR &visit, bool kept_filter_root = false) {
	auto &expr = CSEInput(input);
	if (state.checkpoint) {
		(*state.checkpoint)();
	}
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		visit(input, nullptr);
		return;
	}
	if (!state.protected_input && !kept_filter_root) {
		if (auto node = state.Replacement(expr)) {
			visit(input, node);
			return;
		}
	}
	const auto save_protected_input = state.protected_input;
	const auto expression_type = expr.GetExpressionType();
	if (expression_type == ExpressionType::OPERATOR_TRY || expression_type == ExpressionType::OPERATOR_HAS_ERROR ||
	    ExpressionBarrier::IsBarrier(expr)) {
		state.protected_input = true;
	}
	ExpressionIterator::EnumerateChildren(expr, [&](INPUT &child) {
		auto &value = CSEInput(child);
		const bool kept = IsKeptAggregateFilter(state, expr, value) && !value.IsVolatile();
		VisitProjectionInputs(child, state, visit, kept);
	});
	state.protected_input = save_protected_input;
}

void PerformCSEReplacement(unique_ptr<Expression> &root, CSEReplacementState &state) {
	auto replace = [&](unique_ptr<Expression> &expr_ptr, optional_ptr<CSENode> node) {
		auto &expr = *expr_ptr;
		if (!node) {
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
		// this expression occurs more than once! push it into the projection
		// check if it has already been pushed into the projection
		auto alias = expr.GetAlias();
		auto type = expr.GetReturnType();
		if (!node->column_index.IsValid()) {
			// has not been pushed yet: push it
			node->column_index = ColumnBinding::PushExpression(state.expressions, std::move(expr_ptr));
		} else {
			state.cached_expressions.push_back(std::move(expr_ptr));
		}
		// replace the original expression with a bound column ref
		expr_ptr =
		    make_uniq<BoundColumnRefExpression>(alias, type, ColumnBinding(state.projection_index, node->column_index));
	};
	VisitProjectionInputs(root, state, replace);
}

static bool KeepAggregateFilters(const LogicalOperator &op) {
	if (op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		return false;
	}
	const auto &aggregate = op.Cast<LogicalAggregate>();
	return aggregate.groups.empty() && aggregate.grouping_sets.size() <= 1;
}

void CountOperatorExpressions(const LogicalOperator &op, CSEReplacementState &state) {
	state.keep_aggregate_filters = KeepAggregateFilters(op);
	LogicalOperatorVisitor::EnumerateExpressions(
	    op, [&](const unique_ptr<Expression> *child) { CountExpressions(**child, state); });
}

bool HasVisibleExpressionTree(const Expression &expr, idx_t remaining_depth, idx_t &candidates,
                              const std::function<void()> &checkpoint, vector<CSETreeWork> &tree, CSEPathIndex &paths,
                              idx_t parent, idx_t slot, idx_t &next) {
	const auto index = next++;
	if (index == tree.size()) {
		checkpoint();
		// The node count, including this node, must fit even for a single tree.
		if (index >= NumericLimits<uint32_t>::Maximum() || slot > NumericLimits<uint32_t>::Maximum()) {
			return false;
		}
		if (!remaining_depth || expr.GetExpressionClass() == ExpressionClass::BOUND_SUBQUERY ||
		    (expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
		     expr.Cast<BoundFunctionExpression>().Function().HasBindLambdaCallback())) {
			return false;
		}
		if (candidates < 2 && expr.GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE &&
		    !SkipCSESubtree(expr.GetExpressionClass())) {
			candidates++;
		}
		tree.emplace_back();
		paths.entries.push_back({NumericCast<uint32_t>(parent), NumericCast<uint32_t>(slot)});
	} else if (tree.at(index).nodes) {
		next = index + tree[index].nodes;
		return true;
	}
	// Zero size marks an open ancestor. Re-enter it without revisiting completed descendants.
	CSETreeWork work;
	bool visible = true;
	ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) {
		if (!visible) {
			return;
		}
		const auto child_index = next;
		visible = HasVisibleExpressionTree(child, remaining_depth - 1, candidates, checkpoint, tree, paths, index,
		                                   work.child_lookup_work, next);
		if (visible) {
			work.child_lookup_work++;
			work.comparison += tree[child_index].comparison;
		}
	});
	if (visible) {
		work.nodes = NumericCast<uint32_t>(next - index);
		if (work.child_lookup_work > 1 && IndexedCSEChild(expr, 0)) {
			work.child_lookup_work = 1;
		}
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION) {
			work.comparison += work.nodes;
		}
		tree[index] = work;
	}
	return visible;
}

// Aggregate projection evaluates the first grouping key before any other key or argument.
// A searched CASE starts with its first test on the entire input batch.
bool IsLeadingGroupOperand(const LogicalOperator &op, const Expression &expr) {
	if (!CSEGroupCount(op) || expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return false;
	}
	auto &key = CSERoot(op, 0);
	if (key.GetExpressionClass() != ExpressionClass::BOUND_CASE) {
		return false;
	}
	auto &choice = key.Cast<BoundCaseExpression>();
	if (choice.Operand() || choice.CaseChecks().empty()) {
		return false;
	}
	auto &test = *choice.CaseChecks().front().when_expr;
	auto &args = expr.Cast<BoundFunctionExpression>().GetChildren();
	return args.size() == 1 && args.front()->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
	       BoundComparisonExpression::IsComparison(test) &&
	       &BoundComparisonExpression::Left(test.Cast<BoundFunctionExpression>()) == &expr;
}

bool CollectShareableInputs(const Expression &expr, const column_binding_map_t<idx_t> &input_bindings,
                            column_binding_set_t &used, vector<ColumnBinding> &ordered) {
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
			shareable = CollectShareableInputs(child, input_bindings, used, ordered);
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
	if (!progress || !progress->counts) {
		checkpoint();
	}
	CommonSubExpressionAnalysis result;
	if (op.type != LogicalOperatorType::LOGICAL_PROJECTION &&
	    op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		return result;
	}
	InputProgress local;
	auto &prefix = progress ? *progress : local;
	if (!prefix.counts) {
		prefix.counts = make_shared_ptr<CSEOperatorCounts>();
	}
	auto &counts = *prefix.counts;
	const auto roots = CSEGroupCount(op) + op.expressions.size();
	for (; prefix.visible < roots; prefix.visible++) {
		const auto &expr = CSERoot(op, prefix.visible);
		auto next = counts.start;
		if (!HasVisibleExpressionTree(expr, maximum_depth, prefix.candidates, checkpoint, counts.tree, counts.index,
		                              counts.start, prefix.visible, next)) {
			return nullopt;
		}
		if (!SkipCSESubtree(expr.GetExpressionClass())) {
			prefix.scalar_roots.push_back(prefix.visible);
			counts.offsets.push_back(counts.start);
		}
		counts.root_work.push_back(2 * (next - counts.start));
		counts.start = next;
	}
	if (prefix.candidates < 2) {
		return result;
	}
	CSEAnalysisState analysis(checkpoint, op, counts);
	CSEReplacementState state(analysis);
	// Grouped aggregates also share identical nonvolatile filters in their input projection.
	state.keep_aggregate_filters = op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
	for (; counts.root < prefix.scalar_roots.size(); counts.root++) {
		auto root = prefix.scalar_roots[counts.root];
		analysis.next = counts.offsets[counts.root];
		CountExpressions(CSERoot(op, root), state, false, false, op.type == LogicalOperatorType::LOGICAL_PROJECTION);
	}
	// Collection only needs representative paths. Release counting storage before growing the result.
	if (!counts.tree.empty()) {
		vector<CSETreeWork>().swap(counts.tree);
		vector<idx_t>().swap(counts.offsets);
		vector<idx_t>().swap(prefix.scalar_roots);
		decltype(counts.buckets)().swap(counts.buckets);
		decltype(counts.filter_buckets)().swap(counts.filter_buckets);
	}
	// A guarded use alone never authorizes an eager projection.
	for (; counts.collected < counts.paths.size(); counts.collected++) {
		auto &paths = counts.paths[counts.collected];
		if (!counts.collecting) {
			checkpoint();
			if (paths.needs_unconditional || paths.repeated.empty()) {
				continue;
			}
			counts.collecting = true;
		}
		for (; prefix.next < input_bindings.size(); prefix.next++) {
			checkpoint();
			prefix.slots.emplace(input_bindings[prefix.next], prefix.next);
		}
		const bool checked_add =
		    counts.first_checked_add.IsValid() && counts.first_checked_add.GetIndex() == paths.first;
		// Pay for the preceding projection trees only once, for the first checked addition.
		counts.Charge(paths.lookup_work + paths.nodes + (checked_add ? paths.first : 0), checkpoint);
		counts.collecting = false;
		const auto &expr = counts.Resolve(op, counts.collected);
		column_binding_set_t used;
		vector<ColumnBinding> ordered;
		if (expr.CanThrow() && !IsLeadingGroupOperand(op, expr)) {
			if (!checked_add) {
				continue;
			}
			const auto slot = counts.index.entries[paths.first].slot;
			if (std::any_of(op.expressions.begin(), op.expressions.begin() + slot,
			                [](const unique_ptr<Expression> &root) {
				                return ExpressionBarrier::Required(*root) || ExpressionBarrier::Contains(*root);
			                })) {
				continue;
			}
		}
		if (CollectShareableInputs(expr, prefix.slots, used, ordered)) {
			counts.expressions.push_back(
			    {std::move(paths.repeated), paths.nodes, std::move(ordered), std::move(paths.conditional)});
		}
	}
	if (!counts.expressions.empty()) {
		result.paths = std::move(counts.index);
	}
	result.expressions = std::move(counts.expressions);
	result.root_work = std::move(counts.root_work);
	result.aggregate_slot_sources = std::move(counts.slot_sources);
	result.input_slots = std::move(prefix.slots);
	prefix = InputProgress();
	return result;
}

vector<bool>
CommonSubExpressionOptimizer::SharedAggregateGroups(const LogicalAggregate &source,
                                                    const std::function<void()> &checkpoint,
                                                    optional_ptr<const vector<unique_ptr<Expression>>> prepared) {
	D_ASSERT(!prepared || source.groups.size() == prepared->size());
	vector<bool> result;
	optional<CSEReplacementState> state;
	for (idx_t i = 0; i < source.groups.size(); i++) {
		auto &group = *source.groups[i];
		if (SkipCSESubtree(group.GetExpressionClass()) || (prepared && group.Equals(*(*prepared)[i]))) {
			continue;
		}
		if (!state) {
			// Aggregate inputs accompany every branch. Sibling group keys can belong to disjoint sets.
			state.emplace();
			state->checkpoint = checkpoint;
			for (auto &aggregate : source.expressions) {
				CountExpressions(*aggregate, *state);
			}
		}
		if (!state->Replacement(group, true)) {
			continue;
		}
		if (result.empty()) {
			result.resize(source.groups.size());
		}
		result[i] = true;
	}
	return result;
}

static unique_ptr<Expression> ProjectConjunction(const Expression &root, CSEReplacementState &state,
                                                 optional_ptr<vector<unique_ptr<Expression>>> inputs = nullptr) {
	auto copy = root.Copy();
	idx_t slots = 0;
	auto project = [&](unique_ptr<Expression> &expr, optional_ptr<CSENode> node) {
		if (!node) {
			return;
		}
		auto slot = make_uniq<BoundReferenceExpression>(expr->GetReturnType(), slots++);
		if (inputs) {
			inputs->push_back(std::move(expr));
		}
		expr = std::move(slot);
	};
	VisitProjectionInputs(copy, state, project);
	return slots ? std::move(copy) : nullptr;
}

vector<unique_ptr<Expression>> CommonSubExpressionOptimizer::AggregateOrderGroups(
    const LogicalAggregate &source, const vector<unique_ptr<Expression>> &prepared,
    const std::function<bool(unique_ptr<Expression> &)> &simplify, const std::function<void()> &checkpoint) {
	auto shared = SharedAggregateGroups(source, checkpoint, &prepared);
	vector<unique_ptr<Expression>> result;
	optional<CSEReplacementState> state;
	for (idx_t i = 0; i < prepared.size(); i++) {
		auto &key = *source.groups[i];
		unique_ptr<Expression> replacement;
		if (!shared.empty() && shared[i]) {
			replacement = key.Copy();
		} else if (simplify && key.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION &&
		           prepared[i]->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			if (!state) {
				state.emplace();
				state->checkpoint = checkpoint;
				state->keep_aggregate_filters = KeepAggregateFilters(source);
				LogicalOperatorVisitor::EnumerateExpressions(
				    source, [&](const unique_ptr<Expression> *expr) { CountExpressions(**expr, *state); });
			}
			// Statistics can fold the other operands while a shared input remains a slot.
			vector<unique_ptr<Expression>> inputs;
			auto projected = ProjectConjunction(key, *state, &inputs);
			if (projected && projected->GetExpressionClass() != ExpressionClass::BOUND_REF && simplify(projected) &&
			    projected->GetExpressionClass() == ExpressionClass::BOUND_REF) {
				replacement = std::move(inputs.at(projected->Cast<BoundReferenceExpression>().Index()));
			}
		}
		if (replacement) {
			if (result.empty()) {
				result.resize(prepared.size());
			}
			result[i] = std::move(replacement);
		}
	}
	for (idx_t i = 0; i < result.size(); i++) {
		if (!result[i]) {
			result[i] = prepared[i]->Copy();
		}
	}
	return result;
}

idx_t CommonSubExpressionOptimizer::CountSharedConjunctionFilters(
    const LogicalAggregate &aggregate, const vector<idx_t> &filters,
    const reference_map_t<const Expression, unique_ptr<Expression>> &sharing_inputs,
    const std::function<bool(unique_ptr<Expression>)> &survives, optional_idx grouping_set,
    const std::function<void()> &checkpoint) {
	CSEReplacementState state;
	state.checkpoint = checkpoint;
	auto input = [&](const Expression &expr) -> const Expression & {
		auto entry = sharing_inputs.find(expr);
		return entry == sharing_inputs.end() ? expr : *entry->second;
	};

	auto roots = [&](auto visit) {
		if (!grouping_set.IsValid()) {
			LogicalOperatorVisitor::EnumerateExpressions(
			    aggregate, [&](const unique_ptr<Expression> *expr) { visit(input(**expr)); });
			return;
		}
		for (auto key : aggregate.grouping_sets.at(grouping_set.GetIndex())) {
			visit(*aggregate.groups[key]);
		}
		for (auto &expr : aggregate.expressions) {
			visit(input(*expr));
		}
	};
	state.keep_aggregate_filters = grouping_set.IsValid() ? aggregate.grouping_sets.at(grouping_set.GetIndex()).empty()
	                                                      : KeepAggregateFilters(aggregate);
	roots([&](const Expression &expr) { CountExpressions(expr, state); });
	optional<CSEReplacementState> projected;
	idx_t count = 0;
	for (auto index : filters) {
		auto &filter = *input(*aggregate.expressions[index]).Cast<BoundAggregateExpression>().GetFilter();
		optional_ptr<CSEReplacementState> layer = state;
		if (state.Replacement(filter)) {
			// The inserted projection is itself visited by CSE. Count each of its shared inputs once.
			if (!projected) {
				projected.emplace();
				projected->checkpoint = checkpoint;
				idx_t next = 0;
				auto record = [&](const Expression &expr, optional_ptr<CSENode> node) {
					if (node && !node->column_index.IsValid()) {
						node->column_index = ProjectionIndex(next++);
						CountExpressions(expr, *projected);
					}
				};
				roots([&](const Expression &expr) { VisitProjectionInputs(expr, state, record); });
			}
			layer = *projected;
			if (layer->Replacement(filter)) {
				continue;
			}
		}
		// An AND needs all its operands. An OR can still have an independent true branch.
		vector<reference<const Expression>> pending {filter};
		while (!pending.empty()) {
			auto &current = pending.back().get();
			pending.pop_back();
			if (current.GetExpressionType() == ExpressionType::CONJUNCTION_OR) {
				auto copy = ProjectConjunction(current, *layer);
				if (copy && survives(std::move(copy))) {
					count++;
					break;
				}
				continue;
			}
			for (auto &child : current.Cast<BoundConjunctionExpression>().GetChildren()) {
				if (layer->Replacement(*child)) {
					count++;
					pending.clear();
					break;
				}
				if (child->GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION) {
					pending.emplace_back(*child);
				}
			}
		}
	}
	return count;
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
		if (expr.second.count > 1 && !ExpressionBarrier::Contains(expr.first.get())) {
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
