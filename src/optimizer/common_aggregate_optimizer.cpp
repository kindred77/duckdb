#include "duckdb/optimizer/common_aggregate_optimizer.hpp"

#include "duckdb/parser/expression_map.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"

namespace duckdb {

struct CommonAggregateOptimizer::Extraction {
	expression_map_t<ProjectionIndex> positions;
	idx_t next = 0;
	idx_t retained = 0;
};

struct CommonAggregateOptimizer::UnaryProgress::State {
	idx_t visited = 0;
	Extraction extraction;
	bool extracted = false;
	column_binding_map_t<ColumnBinding> bindings;
	idx_t output = 0;
	vector<reference<unique_ptr<Expression>>> pending;
};

CommonAggregateOptimizer::CommonAggregateOptimizer(std::function<void()> checkpoint_p)
    : checkpoint(std::move(checkpoint_p)) {
}

bool CommonAggregateOptimizer::WasChanged() const {
	return changed;
}

void CommonAggregateOptimizer::Checkpoint() const {
	if (checkpoint) {
		checkpoint();
	}
}

void CommonAggregateOptimizer::StandardVisitOperator(LogicalOperator &op) {
	VisitOperatorChildren(op);
	if (!aggregate_map.empty()) {
		VisitOperatorExpressions(op);
	}
}

void CommonAggregateOptimizer::VisitOperator(LogicalOperator &op) {
	Checkpoint();
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_UNION:
	case LogicalOperatorType::LOGICAL_EXCEPT:
	case LogicalOperatorType::LOGICAL_INTERSECT:
	case LogicalOperatorType::LOGICAL_PROJECTION: {
		CommonAggregateOptimizer common_aggregate(checkpoint);
		common_aggregate.StandardVisitOperator(op);
		changed = changed || common_aggregate.WasChanged();
		return;
	}
	default:
		break;
	}

	StandardVisitOperator(op);
	if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		Extraction state;
		ExtractCommonAggregates(op.Cast<LogicalAggregate>(), state, aggregate_map);
	}
}

static unique_ptr<Expression> RemapAggregateColumn(BoundColumnRefExpression &expr,
                                                   const column_binding_map_t<ColumnBinding> &bindings) {
	auto entry = bindings.find(expr.Binding());
	if (entry != bindings.end()) {
		return expr.WithBinding(entry->second);
	}
	return nullptr;
}

unique_ptr<Expression> CommonAggregateOptimizer::VisitReplace(BoundColumnRefExpression &expr,
                                                              unique_ptr<Expression> *expr_ptr) {
	Checkpoint();
	return RemapAggregateColumn(expr, aggregate_map);
}

void CommonAggregateOptimizer::ExtractCommonAggregates(LogicalAggregate &aggr, Extraction &state,
                                                       column_binding_map_t<ColumnBinding> &bindings) {
	auto &expressions = aggr.expressions;
	for (auto &i = state.next; i < expressions.size(); i++) {
		Checkpoint();
		ProjectionIndex target(state.retained);
		bool keep = true;
		// Volatile calls must keep independent states, even when their arguments are identical.
		if (!expressions[i]->IsVolatile()) {
			auto entry = state.positions.emplace(*expressions[i], target);
			target = entry.first->second;
			keep = entry.second;
		}
		if (target != ProjectionIndex(i)) {
			bindings[ColumnBinding(aggr.aggregate_index, ProjectionIndex(i))] =
			    ColumnBinding(aggr.aggregate_index, target);
		}
		if (keep) {
			// Keep the first occurrence in order. Only discarded duplicates move into the trailing slots.
			if (i != state.retained) {
				expressions[i].swap(expressions[state.retained]);
			}
			state.retained++;
		} else {
			auto &source = expressions[i]->Cast<BoundAggregateExpression>();
			auto &shared = expressions[target.GetIndex()]->Cast<BoundAggregateExpression>();
			// Any need for a row count wins. Omitting it requires proof from every shared call.
			const auto requirement = source.DeferredCaseNeedsRowCount();
			if (requirement.value_or(false) || (!requirement && !shared.DeferredCaseNeedsRowCount().value_or(false))) {
				shared.SetDeferredCaseNeedsRowCount(requirement);
			}
		}
	}
	changed |= state.retained != expressions.size();
	expressions.resize(state.retained);
}

void CommonAggregateOptimizer::VisitUnary(LogicalOperator &op, UnaryProgress &progress) {
	if (!progress.state) {
		progress.state = make_shared_ptr<UnaryProgress::State>();
	}
	auto &state = *progress.state;
	optional_ptr<LogicalOperator> projection;
	optional_ptr<LogicalOperator> node = op;
	idx_t depth = 0;
	while (true) {
		if (depth++ == state.visited) {
			Checkpoint();
			state.visited++;
		}
		if (node->type != LogicalOperatorType::LOGICAL_PROJECTION) {
			break;
		}
		projection = node;
		node = *node->children.at(0);
	}
	if (!projection || node->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY ||
	    node->children.size() != 1 || !node->children[0]->children.empty()) {
		throw InternalException(
		    "Common aggregate rewrite requires projections over a single aggregate and frozen input");
	}
	if (depth == state.visited) {
		Checkpoint();
		state.visited++;
	}
	if (!state.extracted) {
		ExtractCommonAggregates(node->Cast<LogicalAggregate>(), state.extraction, state.bindings);
		state.extraction.positions.clear();
		state.extracted = true;
	}
	changed = !state.bindings.empty();
	if (!changed) {
		return;
	}
	// Only the nearest projection sees aggregate bindings. Its parents reference projection slots.
	for (; state.output < projection->expressions.size(); state.output++) {
		if (state.pending.empty()) {
			state.pending.emplace_back(projection->expressions[state.output]);
		}
		while (!state.pending.empty()) {
			auto &expr = state.pending.back().get();
			if (expr->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
				// Leave the current reference on the stack until its replacement is committed.
				Checkpoint();
				auto replacement = RemapAggregateColumn(expr->Cast<BoundColumnRefExpression>(), state.bindings);
				if (replacement) {
					expr = std::move(replacement);
				}
				state.pending.pop_back();
				continue;
			}
			state.pending.pop_back();
			auto begin = state.pending.size();
			ExpressionIterator::EnumerateChildren(
			    *expr, [&](unique_ptr<Expression> &child) { state.pending.emplace_back(child); });
			std::reverse(state.pending.begin() + NumericCast<decltype(state.pending)::difference_type>(begin),
			             state.pending.end());
		}
	}
}

} // namespace duckdb
