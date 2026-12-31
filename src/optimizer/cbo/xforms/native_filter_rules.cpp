#include "../search/join_parameters.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_helper.hpp"
#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/optimizer/expression_heuristics.hpp"
#include "duckdb/optimizer/window_join_pushdown.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/optimizer/in_clause_rewriter.hpp"
#include "duckdb/optimizer/duplicate_eliminated_domain_optimizer.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/optimizer/mark_join_simplifier.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/base/native_filter_properties.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/planner/expression/shared_expression_equality.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/optimizer/filter_pullup.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/column_lifetime_analyzer.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/logging/planning_callback_profiler.hpp"

namespace duckdb {
namespace {
bool SameFilterRegionScan(const LogicalGet &left, const LogicalGet &right) {
	return NativeScanFiltersEqual(left.table_filters, right.table_filters) &&
	       left.extra_info.file_filters == right.extra_info.file_filters &&
	       left.extra_info.total_files == right.extra_info.total_files &&
	       left.extra_info.filtered_files == right.extra_info.filtered_files;
}

bool MayChangeFilterRegion(const LogicalOperator &op, bool leaf, SearchBudget &budget, idx_t &position) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_PROJECTION:
	case LogicalOperatorType::LOGICAL_ORDER_BY:
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		return false;
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
		// PushdownAggregate asks AggregateFilterExtractor for a predicate covering every aggregate.
		const auto &aggregate = op.Cast<LogicalAggregate>();
		if (!aggregate.groups.empty() || aggregate.grouping_sets.size() > 1) {
			return false;
		}
		for (; position < aggregate.expressions.size(); position++) {
			auto &expr = aggregate.expressions[position];
			if (!budget.TryConsumeWork(SearchWork::GENERATE) || !expr->Cast<BoundAggregateExpression>().GetFilter()) {
				return false;
			}
		}
		return !aggregate.expressions.empty();
	}
	case LogicalOperatorType::LOGICAL_GET: {
		const auto &get = op.Cast<LogicalGet>();
		// Existing scan filters alone stay in place. A complex callback can still change the scan.
		return !leaf || get.function.pushdown_complex_filter;
	}
	default:
		return true;
	}
}

struct FilterRegionCheck {
	FilterRegionCheck(const MemoBinding &binding, bool require_filter_rewrite)
	    : pending {{binding, 0}}, may_rewrite(!require_filter_rewrite) {
	}

	vector<pair<reference<const MemoBinding>, idx_t>> pending;
	bool may_rewrite;
	bool projection_root = false;
	idx_t nodes = 0;
	idx_t position = 0;
	bool paid = false;

	bool operator()(NativeRuleContext &context) {
		while (!pending.empty()) {
			if (!paid) {
				if (!context.budget.TryConsumeWork(SearchWork::GENERATE) || ++nodes > 64) {
					return false;
				}
				paid = true;
			}
			auto entry = pending.back();
			if (entry.second >= 48) {
				return false;
			}
			const auto &node = entry.first.get();
			if (!node.expression.IsValid()) {
				if (context.filter_properties && !context.filter_properties->IsRewriteSafe(node.group)) {
					return false;
				}
				may_rewrite = true;
			} else {
				auto &snapshot = context.memo.GetOperatorSnapshot(node.expression);
				if (!snapshot.IsLocalRewriteSafe(
				        [&]() { return context.budget.TryConsumeWork(SearchWork::GENERATE); })) {
					return false;
				}
				const auto &op = snapshot.GetOperator();
				if (entry.second == 0) {
					projection_root = op.type == LogicalOperatorType::LOGICAL_PROJECTION;
				}
				may_rewrite = may_rewrite || MayChangeFilterRegion(op, node.children.empty(), context.budget, position);
				if (context.budget.IsExhausted()) {
					return false;
				}
				// An ungrouped aggregate blocks pullup. Without an extractable filter the input
				// is optimized independently of the projection above it.
				if (projection_root && entry.second == 1 && !may_rewrite &&
				    op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY &&
				    op.Cast<LogicalAggregate>().groups.empty()) {
					return false;
				}
			}
			paid = false;
			position = 0;
			pending.pop_back();
			for (auto &child : node.children) {
				pending.emplace_back(child, entry.second + 1);
			}
		}
		return may_rewrite;
	}
};

bool IsRegionLegal(const MemoBinding &binding, NativeRuleContext &context, bool require_filter_rewrite = false) {
	return CheckNativeBinding(context, FilterRegionCheck(binding, require_filter_rewrite));
}

template <bool demand_left, bool runtime>
static NativeRuleDefinition CreateDomainRule() {
	NativeRuleDefinition rule;
	rule.name = runtime ? (demand_left ? "runtime_domain_left" : "runtime_domain_right")
	                    : (demand_left ? "fixed_domain_left" : "fixed_domain_right");
	rule.option = OptimizerType::DUPLICATE_ELIMINATED_DOMAIN;
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	auto values = MemoPattern::CreateOperatorPattern(
	    LogicalOperatorType::LOGICAL_EXPRESSION_GET,
	    {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_DUMMY_SCAN)});
	auto demand = runtime ? MemoPattern::CreatePartitionInputPattern()
	                      : MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION, {values});
	auto aggregate = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
	                                                    {MemoPattern::CreatePartitionInputPattern()});
	auto grouped = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION, {aggregate});
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_COMPARISON_JOIN,
	                                                  {demand_left ? demand : grouped, demand_left ? grouped : demand});
	rule.root_predicate = [](const LogicalOperator &op) {
		return MatchesAggregateDomain(op, demand_left);
	};
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		auto group = binding.children[demand_left ? 1 : 0].children[0].expression;
		auto &memo = context.memo;
		if (memo.GetPartitionedSource(group).IsValid() || memo.GetAuxiliarySource(group).IsValid()) {
			return false;
		}
		if (!runtime && !memo.GetOperatorSnapshot(binding.children[demand_left ? 0 : 1].children[0].expression)
		                     .GetOperator()
		                     .Cast<LogicalExpressionGet>()
		                     .IsFoldable()) {
			return false;
		}
		return IsRegionLegal(binding, context);
	};
	rule.generate = CreateFrozenFragmentGenerator(
	    [](Optimizer &optimizer, unique_ptr<LogicalOperator> &plan) {
		    constexpr idx_t side = demand_left ? 1 : 0;
		    DuplicateEliminatedDomainOptimizer domains(optimizer);
		    domains.Optimize(plan);
		    optimizer.context.InterruptCheck();
		    if (runtime && plan->type != LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
			    return false;
		    }
		    auto &consumer = runtime ? *plan->children[1] : *plan;
		    if (consumer.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
		        consumer.children[side]->type != LogicalOperatorType::LOGICAL_PROJECTION ||
		        consumer.children[side]->children[0]->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			    return false;
		    }
		    auto &restriction = *consumer.children[side]->children[0]->children[0];
		    if (restriction.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
		        restriction.children[1]->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			    return false;
		    }
		    auto &semi = restriction.Cast<LogicalComparisonJoin>();
		    auto &domain = semi.children[1]->Cast<LogicalAggregate>();
		    if (semi.join_type != JoinType::SEMI ||
		        domain.children[0]->type !=
		            (runtime ? LogicalOperatorType::LOGICAL_CTE_REF : LogicalOperatorType::LOGICAL_EXPRESSION_GET)) {
			    return false;
		    }
		    if (!runtime) {
			    // Duplicate literal keys cannot multiply the probe rows of a semi join.
			    if (semi.conditions.size() != 1 || !semi.conditions[0].IsComparison() || domain.groups.size() != 1 ||
			        !domain.expressions.empty()) {
				    return false;
			    }
			    semi.conditions[0].RightReference() = std::move(domain.groups[0]);
			    auto keys = std::move(domain.children[0]);
			    semi.children[1] = std::move(keys);
		    }
		    return DefaultImplementationRules().CanImplement(restriction);
	    },
	    64, 64);
	return rule;
}

static NativeRuleDefinition CreateWindowJoinRule(bool left) {
	NativeRuleDefinition rule;
	rule.name = left ? "push_join_below_left_window" : "push_join_below_right_window";
	rule.option = OptimizerType::WINDOW_JOIN_PUSHDOWN;
	rule.dependency = NativeRuleDependency::BINDING_FILTER_PROPERTIES;
	auto window =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_WINDOW, {MemoPattern::CreateGroupPattern()});
	auto scan = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_GET);
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_COMPARISON_JOIN,
	                                                  {left ? window : scan, left ? scan : window});
	rule.root_predicate = [](const LogicalOperator &op) {
		auto &join = op.Cast<LogicalComparisonJoin>();
		return join.conditions.size() == 1 && join.left_projection_map.empty() && join.right_projection_map.empty() &&
		       (join.join_type == JoinType::INNER || join.join_type == JoinType::LEFT ||
		        join.join_type == JoinType::SEMI || join.join_type == JoinType::ANTI);
	};
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		return IsRegionLegal(binding, context);
	};
	rule.generate = CreateFrozenFragmentGenerator(
	    [](Optimizer &optimizer, unique_ptr<LogicalOperator> &plan) {
		    for (auto &child : plan->children) {
			    if (child->type != LogicalOperatorType::LOGICAL_WINDOW) {
				    continue;
			    }
			    if (child->Cast<LogicalWindow>().partition_limit.IsValid()) {
				    return false;
			    }
			    for (auto &expr : child->expressions) {
				    if (expr->CanThrow() || ExpressionBarrier::Contains(*expr)) {
					    return false;
				    }
			    }
		    }
		    if (!WindowJoinPushdown::CanOptimize(*plan)) {
			    return false;
		    }
		    // Moving a left window behind the join changes the position of its result columns.
		    auto output = LogicalProjection::CreateIdentity(optimizer.binder.GenerateTableIndex(), std::move(plan));
		    WindowJoinPushdown pushdown;
		    output->children[0] = pushdown.Optimize(std::move(output->children[0]));
		    output->ResolveOperatorTypes();
		    plan = std::move(output);
		    return true;
	    },
	    64, 64);
	return rule;
}

static NativeRuleDefinition CreateInListRule(LogicalOperatorType type) {
	NativeRuleDefinition rule;
	rule.name = type == LogicalOperatorType::LOGICAL_FILTER ? "filter_in_list" : "project_in_list";
	rule.option = OptimizerType::IN_CLAUSE;
	rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	rule.pattern = MemoPattern::CreateOperatorPattern(type, {MemoPattern::CreateGroupPattern()});
	rule.root_predicate = [](const LogicalOperator &op) {
		// Do not multiply split-filter alternatives by all placements of a new MARK join.
		if (op.type == LogicalOperatorType::LOGICAL_FILTER && op.expressions.size() != 1) {
			return false;
		}
		for (auto &expr : op.expressions) {
			if (InClauseRewriter::HasRewritableInClause(*expr)) {
				return true;
			}
		}
		return false;
	};
	rule.legal = [type](const MemoBinding &binding, NativeRuleContext &context) {
		// Pushdown can recreate a single predicate above each alternative join or filtered scan.
		if (type == LogicalOperatorType::LOGICAL_FILTER) {
			auto input = context.memo.GetRepresentativeExpressionId(binding.children.front().group);
			auto &op = context.memo.GetOperatorSnapshot(input).GetOperator();
			if (op.type != LogicalOperatorType::LOGICAL_GET || op.Cast<LogicalGet>().table_filters.HasFilters()) {
				return false;
			}
		}
		return IsRegionLegal(binding, context);
	};
	rule.generate = CreateFrozenFragmentGenerator(
	    [](Optimizer &optimizer, unique_ptr<LogicalOperator> &plan) {
		    auto &input = *plan->children.front();
		    InClauseRewriter rewrite(optimizer.context, optimizer, InClauseRewriter::BuildInput::VALUES);
		    plan = rewrite.Rewrite(std::move(plan));
		    plan->ResolveOperatorTypes();
		    optional_ptr<LogicalOperator> child = *plan->children.front();
		    idx_t depth = 1;
		    while (child != &input) {
			    optimizer.context.InterruptCheck();
			    if (++depth >= 64 || child->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
			        child->Cast<LogicalComparisonJoin>().join_type != JoinType::MARK ||
			        !DefaultImplementationRules().CanImplement(*child)) {
				    return false;
			    }
			    child = *child->children.front();
		    }
		    return depth > 1;
	    },
	    64, 64);
	return rule;
}

static NativeRuleDefinition CreateFilteringMarkRule() {
	NativeRuleDefinition rule;
	rule.name = "filter_mark_join";
	rule.option = OptimizerType::MARK_JOIN_SIMPLIFIER;
	rule.dependency = NativeRuleDependency::BINDING_FILTER_PROPERTIES;
	// Keep group inputs opaque. Missing nullability evidence must not authorize ANTI conversion.
	auto input = MemoPattern::CreateGroupPattern();
	auto join = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_COMPARISON_JOIN, {input, input});
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {join});
	rule.root_predicate = [](const LogicalOperator &op) {
		return !op.expressions.empty();
	};
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		const auto &child = binding.children[0];
		const auto &op = context.memo.GetOperatorSnapshot(child.expression).GetOperator().Cast<LogicalComparisonJoin>();
		// After Delim elimination, EXISTS retains only the correlation keys. Quantified MARK has another comparison.
		if (op.join_type != JoinType::MARK || !op.duplicate_eliminated_columns.empty() ||
		    (!op.mark_types.empty() && op.mark_types.size() != op.conditions.size())) {
			return false;
		}
		return IsRegionLegal(binding, context);
	};
	rule.generate = CreateFrozenFragmentGenerator(
	    [](Optimizer &optimizer, unique_ptr<LogicalOperator> &plan) {
		    MarkJoinSimplifier simplifier(optimizer);
		    simplifier.Optimize(plan);
		    optimizer.context.InterruptCheck();
		    auto &output = plan->type == LogicalOperatorType::LOGICAL_FILTER ? *plan->children.front() : *plan;
		    if (output.type != LogicalOperatorType::LOGICAL_PROJECTION) {
			    return false;
		    }
		    auto &converted = *output.children.front();
		    return DefaultImplementationRules().CanImplement(converted);
	    },
	    64, 64);
	return rule;
}

struct ColumnLifetimeWorkStopped {};

struct ColumnLifetimeProjection {
	vector<vector<ProjectionIndex>> maps;
	bool project_none = false;
};

struct ColumnLifetimeVisit {
	ColumnLifetimeProjection original;
	vector<column_binding_set_t> unused;
	idx_t input = 0;
	idx_t position = 0;
	vector<reference<const Expression>> pending;
	bool references_started = false;
	idx_t child = 0;
	bool changed = false;
};

struct ColumnLifetimeBuild {
	vector<NativeCandidateInput> inputs;
	vector<vector<ColumnBinding>> bindings;
	vector<vector<LogicalType>> types;
	idx_t child = 0;
	idx_t verified = 0;
	idx_t remaps = 0;
	Memo::SlotMappingProgress walk;
	optional<MemoOutputLayout> opaque_layout;
};

struct ColumnLifetimeLayout {
	explicit ColumnLifetimeLayout(const MemoBinding &binding) : binding(binding) {
	}

	const MemoBinding &binding;
	optional_ptr<const LogicalOperator> op;
	vector<ColumnLifetimeLayout> children;
	optional_ptr<const vector<ColumnBinding>> original_outputs;
	optional<vector<ColumnBinding>> projected_outputs;
	//! Empty positions denote identity in the requested group's layout.
	vector<idx_t> positions;
	optional<MemoSlotMapping> owner_slots;
	bool matches_group_layout = false;
	column_binding_map_t<ColumnBinding> replacements;
	ColumnLifetimeProjection projection;
	idx_t read_children = 0;
	unique_ptr<ColumnLifetimeVisit> visit;
	optional<bool> changed;
	idx_t references = 0;
	bool references_counted = false;
	unique_ptr<ColumnLifetimeBuild> build;
	NativeCandidateInput built;
	optional_ptr<const vector<LogicalType>> built_types;

	const vector<ColumnBinding> &Outputs() const {
		return projected_outputs ? *projected_outputs : *original_outputs;
	}

	idx_t Position(idx_t slot) const {
		return positions.empty() ? slot : positions[slot];
	}

	void RefreshOutputs() {
		// A changed descendant needs a new candidate path even if this node keeps the same output columns.
		matches_group_layout = false;
		switch (op->type) {
		case LogicalOperatorType::LOGICAL_FILTER:
			projected_outputs = projection.project_none
			                        ? vector<ColumnBinding>()
			                        : LogicalOperator::MapBindings(children[0].Outputs(), projection.maps[0]);
			break;
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
			projected_outputs = op->Cast<LogicalComparisonJoin>().GetColumnBindings(
			    children[0].Outputs(), children[1].Outputs(), projection.maps[0], projection.maps[1]);
			break;
		case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
			projected_outputs = children[0].Outputs();
			projected_outputs->insert(projected_outputs->end(), children[1].Outputs().begin(),
			                          children[1].Outputs().end());
			break;
		default:
			break;
		}
	}
};

class ColumnLifetimeBindingAnalysis {
public:
	ColumnLifetimeBindingAnalysis(const MemoBinding &binding, NativeRuleContext &context)
	    : memo(context.memo), budget(context.budget), client(context.optimizer.context), version(memo.GetVersion()),
	      revision(memo.GetRevision()), root(binding) {
	}

	//! A verification rewrite installs its own continuation after the layout analysis finishes.
	bool Generate(NativeRuleContext &context, NativeCandidateEmitter &emit) {
		try {
			CheckCurrent();
			if (!read) {
				ReadLayout(root, 0);
				read = true;
			}
			if (!Visit(root)) {
				return true;
			}
			// Synthetic projections change slot numbers even when no more columns can be removed.
			if (Settings::Get<DebugVerificationProjectionSetting>(client)) {
				auto verify = CreateFrozenFragmentGenerator(VerifyProjection, 64, 64);
				verify(root.binding, context, emit);
				return true;
			}
			if (!root.built_types) {
				Build(root);
				candidate.InheritRootPartitionEstimate(memo, root.binding.expression);
				output_mapping.resize(root.positions.size());
			}
			while (mapped < root.positions.size()) {
				Step();
				output_mapping[root.positions[mapped]] = mapped;
				mapped++;
			}
			CheckCurrent();
			return emit.TryEmitPreparedPlan(candidate, output_mapping);
		} catch (const ColumnLifetimeWorkStopped &) {
			return !budget.IsExhausted();
		}
	}

private:
	const Memo &memo;
	SearchBudget &budget;
	ClientContext &client;
	const idx_t version;
	const idx_t revision;
	ColumnLifetimeLayout root;
	idx_t nodes = 0;
	bool read = false;
	column_binding_set_t required;
	NativeCandidatePlan candidate;
	vector<idx_t> output_mapping;
	idx_t mapped = 0;

	static bool VerifyProjection(Optimizer &optimizer, unique_ptr<LogicalOperator> &plan) {
		ColumnLifetimeAnalyzer analyzer(optimizer, *plan, true, true);
		analyzer.VisitOperator(*plan);
		optimizer.context.InterruptCheck();
		plan->ResolveOperatorTypes();
		return true;
	}

	void CheckCurrent() {
		budget.CheckInterrupt();
		if (version != memo.GetVersion() || revision != memo.GetRevision()) {
			throw InternalException("Memo changed during column lifetime candidate construction");
		}
	}

	void Step() {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			throw ColumnLifetimeWorkStopped();
		}
	}

	void Build(ColumnLifetimeLayout &layout) {
		if (!layout.build) {
			Step();
			// A subtree skipped by the lifetime visitor can still need rebinding beneath a changed parent.
			if (!layout.replacements.empty() && !layout.references_counted) {
				LogicalOperatorVisitor::EnumerateExpressions(*layout.op, [&](const unique_ptr<Expression> *expression) {
					ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
					    **expression, [&](const BoundColumnRefExpression &) { layout.references++; });
				});
			}
			layout.build = make_uniq<ColumnLifetimeBuild>();
			layout.build->bindings.resize(layout.children.size());
			layout.build->types.resize(layout.children.size());
		}
		auto &state = *layout.build;
		auto &source = memo.GetOperatorSnapshot(layout.binding.expression);
		for (auto &i = state.child; i < layout.children.size(); i++) {
			auto &child = layout.children[i];
			auto &expected = source.GetChildOutputTypes()[i];
			auto &bindings = state.bindings[i];
			auto &types = state.types[i];
			const bool reuse = child.children.empty() || child.matches_group_layout;
			if (!child.op && !state.opaque_layout) {
				state.opaque_layout = memo.GetOutputLayout(
				    child.binding.group, [&]() { Step(); }, state.walk);
			}
			const auto count = child.op ? child.op->types.size() : state.opaque_layout->GetColumnCount();
			const auto &outputs = child.Outputs();
			if (count != expected.size() || (reuse && outputs.size() != count)) {
				throw InternalException("Native column lifetime input layout arity changed");
			}
			auto type_at = [&](idx_t slot) -> const LogicalType & {
				return child.op ? child.op->types.at(slot) : state.opaque_layout->GetType(slot);
			};
			for (auto &slot = state.verified; slot < expected.size(); slot++) {
				Step();
				auto owner_slot = child.owner_slots ? child.owner_slots->GetTarget(slot) : slot;
				if (!expected[slot].EqualsIncludingCollation(type_at(owner_slot))) {
					throw InternalException("Native column lifetime child output type changed");
				}
				if (reuse) {
					bindings.push_back(outputs[slot]);
					types.push_back(type_at(slot));
				}
			}
			if (reuse) {
				auto group = child.op ? memo.GetExpressionGroup(child.binding.expression) : child.binding.group;
				state.inputs.push_back(NativeCandidateInput::ExistingGroup(group));
			} else {
				if (!child.built_types) {
					Build(child);
				}
				if (child.built_types->size() != outputs.size()) {
					throw InternalException("Native column lifetime input layout arity changed");
				}
				while (bindings.size() < outputs.size()) {
					Step();
					types.push_back(child.built_types->at(bindings.size()));
					bindings.push_back(outputs[bindings.size()]);
				}
				state.inputs.push_back(child.built);
			}
			state.verified = 0;
			state.opaque_layout = nullopt;
		}
		// The child already projects every requested slot. Keep its verified input layout across pauses.
		if (layout.op->type == LogicalOperatorType::LOGICAL_FILTER && layout.op->expressions.empty() &&
		    layout.projection.maps[0].empty() && (!layout.projection.project_none || state.types.front().empty())) {
			layout.built = state.inputs.front();
			layout.built_types = state.types.front();
			return;
		}
		// Charge the references counted during analysis before mutating the private copy.
		while (!layout.replacements.empty() && state.remaps < layout.references) {
			Step();
			state.remaps++;
		}
		auto node = source.CopyOperatorWithoutChildren();
		CheckCurrent();
		if (!layout.replacements.empty()) {
			LogicalOperatorVisitor::EnumerateExpressions(*node, [&](unique_ptr<Expression> *expression) {
				ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
				    *expression, [&](BoundColumnRefExpression &column, unique_ptr<Expression> &slot) {
					    budget.CheckInterrupt();
					    auto found = layout.replacements.find(column.Binding());
					    if (!column.Depth() && found != layout.replacements.end() &&
					        found->second != column.Binding()) {
						    slot = column.WithBinding(found->second);
					    }
				    });
			});
		}
		if (node->type == LogicalOperatorType::LOGICAL_FILTER) {
			node->Cast<LogicalFilter>().project_none = layout.projection.project_none;
		}
		for (idx_t i = 0; i < layout.projection.maps.size(); i++) {
			*LogicalOperatorVisitor::GetProjectionMap(*node, i) = layout.projection.maps[i];
		}
		auto snapshot = NativeOperatorSnapshot::CaptureColumnLifetimeOperator(
		    std::move(node), layout.Outputs(), std::move(state.bindings), std::move(state.types));
		layout.built_types = snapshot->GetOperator().types;
		layout.built =
		    NativeCandidateInput::NewExpression(candidate.AddExpression(std::move(snapshot), std::move(state.inputs)));
		layout.build.reset();
	}

	// Only one node can be remapping its inputs after all its children have been read.
	struct ReadProgress {
		bool started = false;
		bool map_inputs = false;
		bool unchanged = true;
		idx_t child = 0;
		idx_t slot = 0;
		idx_t entry = 0;
		vector<ProjectionIndex> map;
		column_binding_map_t<vector<idx_t>> positions;
		column_binding_map_t<idx_t> used;
		vector<idx_t> owner_positions;
		bool owner_identity = true;
		bool composed_identity = true;
		idx_t indexed = 0;
		Memo::SlotMappingProgress walk;
	} reading;

	void ReadLayout(ColumnLifetimeLayout &layout, idx_t depth) {
		const auto &binding = layout.binding;
		if (!layout.original_outputs) {
			Step();
			if (binding.memo_version != version) {
				throw InternalException("Stale native column lifetime binding");
			}
			if (depth >= 64 || ++nodes > 64) {
				throw InvalidInputException("Native rule fragment node limit or depth limit exceeded");
			}
			if (!binding.expression.IsValid()) {
				layout.original_outputs = memo.GetOriginalOutputBindings(binding.group);
				layout.matches_group_layout = true;
				return;
			}
			if (memo.GetPartitionedSource(binding.expression).IsValid()) {
				throw ColumnLifetimeWorkStopped();
			}
			auto &snapshot = memo.GetOperatorSnapshot(binding.expression);
			layout.op = snapshot.GetOperator();
			layout.original_outputs = snapshot.GetOutputBindings();
			layout.children.reserve(binding.children.size());
			for (auto &child : binding.children) {
				layout.children.emplace_back(child);
			}
		}
		while (layout.read_children < layout.children.size()) {
			ReadLayout(layout.children[layout.read_children], depth + 1);
			layout.read_children++;
		}
		auto &snapshot = memo.GetOperatorSnapshot(binding.expression);
		auto &state = reading;
		auto type = layout.op->type;
		if (!state.started) {
			if (type == LogicalOperatorType::LOGICAL_FILTER) {
				auto &filter = layout.op->Cast<LogicalFilter>();
				layout.projection.project_none = filter.project_none;
				layout.projection.maps = {filter.projection_map};
			} else if (type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
				auto &join = layout.op->Cast<LogicalComparisonJoin>();
				layout.projection.maps = {join.left_projection_map, join.right_projection_map};
			}
			for (auto &child : layout.children) {
				state.map_inputs |= !child.matches_group_layout;
			}
			state.started = true;
		}
		if (state.map_inputs) {
			for (auto &i = state.child; i < layout.children.size(); i++) {
				auto &child = layout.children[i];
				auto &original = snapshot.GetChildOutputBindings()[i];
				for (auto &slot = state.slot; slot < original.size(); slot++) {
					Step();
					auto target = child.Outputs()[child.Position(slot)];
					state.unchanged = state.unchanged && original[slot] == target;
					auto inserted = layout.replacements.emplace(original[slot], target);
					if (!inserted.second && inserted.first->second != target) {
						throw InternalException("Ambiguous native column lifetime binding");
					}
				}
				if (!child.positions.empty() && !layout.projection.maps.empty() && !layout.projection.project_none) {
					auto &map = layout.projection.maps[i];
					auto count = map.empty() ? child.positions.size() : map.size();
					for (auto &entry = state.entry; entry < count; entry++) {
						Step();
						state.map.emplace_back(child.positions.at(map.empty() ? entry : map[entry].GetIndex()));
					}
					map.swap(state.map);
					state.map.clear();
					state.entry = 0;
				}
				state.slot = 0;
			}
			if (state.unchanged) {
				layout.replacements.clear();
			}
			if (!layout.projected_outputs) {
				layout.RefreshOutputs();
			}
		}
		const auto &original_outputs = snapshot.GetOutputBindings();
		auto &owner_positions = state.owner_positions;
		const bool forwards = type == LogicalOperatorType::LOGICAL_FILTER ||
		                      type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
		                      type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
		if ((forwards && !state.unchanged) ||
		    (layout.projected_outputs && *layout.projected_outputs != original_outputs)) {
			auto &positions = state.positions;
			for (auto &i = state.indexed; i < layout.Outputs().size(); i++) {
				Step();
				positions[layout.Outputs()[i]].push_back(i);
			}
			auto &used = state.used;
			while (owner_positions.size() < original_outputs.size()) {
				auto original = original_outputs[owner_positions.size()];
				Step();
				auto found = layout.replacements.find(original);
				if (forwards && found != layout.replacements.end()) {
					original = found->second;
				}
				auto &occurrences = positions[original];
				const auto offset = used[original]++;
				if (offset >= occurrences.size()) {
					throw InternalException("Native column lifetime lost an output binding");
				}
				state.owner_identity = state.owner_identity && occurrences[offset] == owner_positions.size();
				owner_positions.push_back(occurrences[offset]);
			}
		}
		auto owner = memo.GetExpressionGroup(binding.expression);
		if (binding.group == owner) {
			layout.matches_group_layout = !layout.projected_outputs;
		} else if (!layout.owner_slots) {
			layout.owner_slots = memo.GetSlotMapping(
			    binding.group, owner, [&] { Step(); }, state.walk);
		}
		if (!layout.owner_slots || layout.owner_slots->IsIdentity()) {
			if (!state.owner_identity) {
				layout.positions = std::move(owner_positions);
			}
		} else {
			// Compose the requested slots with the rewritten outputs one budgeted position at a time.
			while (layout.positions.size() < layout.owner_slots->GetColumnCount()) {
				Step();
				const auto slot = layout.owner_slots->GetTarget(layout.positions.size());
				const auto position = state.owner_identity ? slot : owner_positions.at(slot);
				state.composed_identity = state.composed_identity && position == layout.positions.size();
				layout.positions.push_back(position);
			}
			if (state.composed_identity) {
				layout.positions.clear();
			}
		}
		reading = ReadProgress();
	}

	void CollectReferences(ColumnLifetimeLayout &layout, ColumnLifetimeVisit &state) {
		if (!state.references_started) {
			LogicalOperatorVisitor::EnumerateExpressions(*layout.op, [&](const unique_ptr<Expression> *expression) {
				state.pending.emplace_back(**expression);
			});
			state.references_started = true;
		}
		while (!state.pending.empty()) {
			Step();
			const auto &value = state.pending.back().get();
			state.pending.pop_back();
			if (value.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
				layout.references++;
				auto &column = value.Cast<BoundColumnRefExpression>();
				auto found = layout.replacements.find(column.Binding());
				if (layout.op->type != LogicalOperatorType::LOGICAL_GET) {
					required.insert(!column.Depth() && found != layout.replacements.end() ? found->second
					                                                                      : column.Binding());
				}
			} else if (value.GetExpressionClass() == ExpressionClass::BOUND_REF) {
				throw InternalException("BoundReferenceExpression should not be used here yet!");
			}
			ExpressionIterator::EnumerateChildren(value,
			                                      [&](const Expression &child) { state.pending.emplace_back(child); });
		}
	}

	bool Visit(ColumnLifetimeLayout &layout) {
		if (!layout.op) {
			return false;
		}
		if (layout.changed) {
			return *layout.changed;
		}
		auto type = layout.op->type;
		auto &projection = layout.projection;
		if (!layout.visit) {
			Step();
			if (type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
			    !ColumnLifetimeAnalyzer::CanProjectJoin(layout.op->Cast<LogicalComparisonJoin>(), client)) {
				layout.changed = false;
				return false;
			}
			layout.visit = make_uniq<ColumnLifetimeVisit>();
			layout.visit->original = projection;
			layout.visit->unused.resize(projection.maps.size());
		}
		auto &state = *layout.visit;
		auto checkpoint = [&]() {
			Step();
		};
		if (!state.references_started && !projection.project_none) {
			for (auto &i = state.input; i < state.unused.size(); i++) {
				ColumnLifetimeAnalyzer::ExtractUnusedColumnBindings(layout.children[i].Outputs(), required,
				                                                    state.unused[i], checkpoint, state.position);
				state.position = 0;
			}
			if (type == LogicalOperatorType::LOGICAL_FILTER && !layout.children[0].Outputs().empty() &&
			    state.unused[0].size() == layout.children[0].Outputs().size()) {
				projection.project_none = true;
			}
		}
		CollectReferences(layout, state);
		layout.references_counted = true;
		if (type == LogicalOperatorType::LOGICAL_GET) {
			layout.changed = false;
			layout.visit.reset();
			return false;
		}
		for (auto &i = state.child; i < layout.children.size(); i++) {
			state.changed |= Visit(layout.children[i]);
			if (projection.maps.empty()) {
				continue;
			}
			if (projection.project_none) {
				projection.maps[i].clear();
			} else {
				ColumnLifetimeAnalyzer::GenerateProjectionMap(layout.children[i].Outputs(), state.unused[i],
				                                              projection.maps[i], checkpoint, state.position);
				state.position = 0;
			}
		}
		layout.changed = state.changed || projection.maps != state.original.maps ||
		                 projection.project_none != state.original.project_none;
		if (*layout.changed) {
			layout.RefreshOutputs();
		}
		layout.visit.reset();
		return *layout.changed;
	}
};

struct InputConstraints {
	struct Column {
		idx_t slot;
		vector<unique_ptr<Expression>> filters;
	};
	column_binding_map_t<Column> columns;
	idx_t position = 0;
};

optional<bool> HasSparseJoinKey(const MemoBinding &binding, NativeRuleContext &context, const LogicalOperator &op,
                                unordered_map<uintptr_t, InputConstraints> &inputs) {
	if (op.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
	    context.memo.GetExpressionOrigin(binding.expression) ||
	    context.OptimizerDisabled(OptimizerType::STATISTICS_PROPAGATION)) {
		return false;
	}
	auto &join = op.Cast<LogicalComparisonJoin>();
	if (join.join_type != JoinType::INNER || join.HasProjectionMap() || join.conditions.size() != 1 ||
	    !join.expressions.empty()) {
		return false;
	}
	auto &key = join.conditions.front();
	if (!key.IsComparison() || key.GetComparisonType() != ExpressionType::COMPARE_EQUAL ||
	    key.GetLHS().GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
	    key.GetRHS().GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
	    !key.GetLHS().GetReturnType().IsIntegral() || key.GetLHS().GetReturnType() != key.GetRHS().GetReturnType()) {
		return false;
	}
	idx_t slots[2];
	for (idx_t side = 0; side < 2; side++) {
		auto &child = binding.children[side];
		auto &scan = *op.children[side];
		if (!child.expression.IsValid() || context.memo.GetExpressionOrigin(child.expression) ||
		    scan.type != LogicalGet::TYPE || scan.Cast<LogicalGet>().table_filters.HasFilters() ||
		    scan.Cast<LogicalGet>().function.stability == FunctionStability::VOLATILE) {
			return false;
		}
		auto &column = (side ? key.GetRHS() : key.GetLHS()).Cast<BoundColumnRefExpression>();
		const auto &bindings = context.memo.GetOriginalOutputBindings(child.group);
		const auto direct = column.Binding().column_index.GetIndex();
		if (direct < bindings.size() && bindings[direct] == column.Binding()) {
			slots[side] = direct;
			continue;
		}
		// A projected scan can emit its key in a different output slot.
		if (bindings.size() >= scan.Cast<LogicalGet>().GetColumnIds().size()) {
			return false;
		}
		auto &slot = inputs[reinterpret_cast<uintptr_t>(&scan)].position;
		while (slot < bindings.size() && bindings[slot] != column.Binding()) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return nullopt;
			}
			slot++;
		}
		if (slot == bindings.size()) {
			return false;
		}
		slots[side] = slot;
	}
	shared_ptr<const BaseStatistics> keys[2];
	idx_t rows[2];
	for (idx_t side = 0; side < 2; side++) {
		auto view = context.GetStatistics().GetGroupColumns(binding.children[side].group);
		keys[side] = view.GetColumn(slots[side]).statistics;
		rows[side] = view.estimated_rows;
		if (!keys[side] || keys[side]->CanHaveNull() || !NumericStats::HasMinMax(*keys[side])) {
			return false;
		}
	}
	// Only a narrower dense domain can bound the sparse input on this path.
	const idx_t dense = rows[0] > rows[1] ? 0 : 1;
	const auto &lookup = *keys[dense];
	const auto &sample = *keys[1 - dense];
	auto range = RelationStatisticsHelper::NumericStatsDistinctCount(lookup);
	if (!range.IsValid() || range.GetIndex() != rows[dense] || rows[dense] == rows[1 - dense]) {
		return false;
	}
	auto lower = NumericStats::Min(sample);
	auto upper = NumericStats::Max(sample);
	auto minimum = NumericStats::Min(lookup);
	auto maximum = NumericStats::Max(lookup);
	return lower <= minimum && upper >= maximum && (lower < minimum || upper > maximum);
}

struct RelationFilterGeneration {
	struct OriginalNode {
		optional_ptr<const LogicalOperator> source;
		LogicalOperatorType type;
		vector<uintptr_t> children;
		vector<reference<const Expression>> expressions;
		vector<unique_ptr<Expression>> remapped_expressions;
		optional<JoinType> join_type;
		bool decomposed = false;
		bool frozen_expressions = false;
		bool seen = false;
		bool can_match_filter = false;

		bool MatchesFilter(const LogicalOperator &op) const {
			const auto count = frozen_expressions ? source->expressions.size() : expressions.size();
			if (!can_match_filter || op.expressions.size() != count) {
				return false;
			}
			for (idx_t i = 0; i < op.expressions.size(); i++) {
				const auto &before = frozen_expressions ? *source->expressions[i] : expressions[i].get();
				if (!SharedExpressionEquality {nullptr}(before, *op.expressions[i])) {
					return false;
				}
			}
			return true;
		}
	};
	// Like fragment boundaries, these identities are local to this rewrite.
	unordered_map<uintptr_t, OriginalNode> original_nodes;
	struct RewriteNode {
		reference<unique_ptr<LogicalOperator>> slot;
		uintptr_t expected;
	};

	NativeRuleFragment::CopyProgress copy;
	unique_ptr<NativeRuleFragment> fragment;
	optional<NativeCandidatePlan> candidate;
	vector<idx_t> mapping;
	vector<reference<unique_ptr<LogicalOperator>>> pending;
	vector<RewriteNode> rewritten;
	idx_t original_cross_products = 0;
	idx_t missing_leaves = 0;
	idx_t remaining_cross_products = 0;
	idx_t remaining_nodes = 0;
	bool nested_estimate = false;
	bool removed_implied = false;
	bool changed = false;
	bool changed_scan = false;
	bool paid = false;
	bool checked_implied = false;
	idx_t predicate_index = 0;
	vector<unique_ptr<Expression>> retained;
	// With pullup disabled, a filter/projection chain can only request facts for columns
	// referenced by its filters after projection substitution. Other operators can infer new keys.
	struct FilterDemand {
		column_binding_set_t keys;
		column_binding_set_t projected;
		vector<reference<const Expression>> pending;
		optional_ptr<const LogicalOperator> cursor;
		idx_t predicate = 0;
		bool all = false;

		bool Prepare(const LogicalOperator &root, SearchBudget &budget) {
			if (!cursor) {
				cursor = root;
			}
			while (!all && !cursor->children.empty()) {
				if (cursor->type == LogicalOperatorType::LOGICAL_FILTER) {
					if (pending.empty() && predicate < cursor->expressions.size()) {
						pending.emplace_back(*cursor->expressions[predicate++]);
					}
				} else if (cursor->type == LogicalOperatorType::LOGICAL_PROJECTION) {
					if (pending.empty() && !keys.empty()) {
						auto key = keys.begin();
						pending.emplace_back(cursor->Cast<LogicalProjection>().GetExpression(*key));
						keys.erase(key);
					}
					if (pending.empty()) {
						keys.swap(projected);
					}
				} else {
					all = true;
					break;
				}
				if (pending.empty()) {
					cursor = *cursor->children[0];
					predicate = 0;
					continue;
				}
				if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				auto &expression = pending.back().get();
				pending.pop_back();
				if (expression.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
					auto &target = cursor->type == LogicalOperatorType::LOGICAL_FILTER ? keys : projected;
					target.insert(expression.Cast<BoundColumnRefExpression>().Binding());
				}
				ExpressionIterator::EnumerateChildren(expression,
				                                      [&](const Expression &child) { pending.emplace_back(child); });
			}
			return true;
		}
	};
	FilterDemand demand;
	unordered_map<uintptr_t, InputConstraints> inputs;
	enum class Phase : uint8_t { COPY, ROOT, INPUTS, COMPARE, CAPTURE, EMIT };
	Phase phase = Phase::COPY;

	bool Charge(SearchBudget &budget) {
		if (!paid) {
			paid = budget.TryConsumeWork(SearchWork::GENERATE);
		}
		return paid;
	}

	bool PrepareInput(LogicalOperator &op, NativeRuleContext &context, vector<unique_ptr<Expression>> &constraints,
	                  bool pull_up) {
		auto group = fragment->GetInputGroup(op);
		if (!group || op.type != LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR) {
			return true;
		}
		if (!pull_up && !demand.Prepare(*fragment->GetPlan(), context.budget)) {
			return false;
		}
		auto &input = inputs[reinterpret_cast<uintptr_t>(&op)];
		auto &bindings = context.memo.GetOriginalOutputBindings(*group);
		while (input.position < bindings.size()) {
			auto index = input.position;
			if (!pull_up && !demand.all && !demand.keys.count(bindings[index])) {
				if (demand.keys.empty()) {
					return true;
				}
				if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				input.position++;
				continue;
			}
			BoundColumnRefExpression column(op.types[index], bindings[index]);
			auto &entry = input.columns[column.Binding()];
			entry.slot = index;
			if (!context.filter_properties->CollectGuaranteedFilters(*group, column, entry.filters)) {
				return false;
			}
			// A projection/filter chain has one input. Retire its key only after a successful lookup.
			if (!pull_up && !demand.all) {
				demand.keys.erase(column.Binding());
			}
			input.position++;
		}
		if (pull_up) {
			for (auto &binding : bindings) {
				for (auto &filter : input.columns.at(binding).filters) {
					constraints.push_back(filter->Copy());
				}
			}
			FilterCombiner::DeduplicateFilters(constraints);
		}
		return true;
	}

	void Run(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		PlanningCallbackProfiler<5> profile(context.optimizer.context, "relation_filter", "CBO callback");

		if (phase == Phase::COPY) {
			auto observe_copy = [&](const MemoBinding &input, const LogicalOperator &copy, bool unchanged_inputs) {
				auto &original = original_nodes[reinterpret_cast<uintptr_t>(&copy)];
				original.source = context.memo.GetOperatorSnapshot(input.expression).GetOperator();
				original.can_match_filter =
				    copy.type == LogicalOperatorType::LOGICAL_FILTER && !copy.HasProjectionMap();
				// Capture restores the root estimate and reuses unchanged leaves, but rebuilds internal nodes.
				if (!nested_estimate && input.expression != binding.expression && !input.children.empty()) {
					nested_estimate = bool(context.memo.GetPartitionEstimate(input.expression));
				}
				// These operators copy their entire scalar list verbatim unless the fragment rebinds inputs.
				original.frozen_expressions =
				    unchanged_inputs && (copy.type == LogicalOperatorType::LOGICAL_PROJECTION ||
				                         copy.type == LogicalOperatorType::LOGICAL_FILTER);
			};

			fragment =
			    NativeRuleFragment::ResumeBindingCopy(context.memo, binding, context.budget, context.optimizer.binder,
			                                          copy, false, 64, 64, true, observe_copy);
			if (!fragment) {
				return;
			}
			phase = Phase::ROOT;
		}
		profile.Mark(0);
		if (phase == Phase::ROOT) {
			auto &original_root = context.memo.GetOperatorSnapshot(binding.expression).GetOperator();
			if (original_root.type == LogicalOperatorType::LOGICAL_FILTER) {
				auto &copied_root = *fragment->GetPlan();
				D_ASSERT(copied_root.type == LogicalOperatorType::LOGICAL_FILTER);
				D_ASSERT(original_root.expressions.size() == copied_root.expressions.size());
				auto input = context.memo.GetChildGroups(binding.expression)[0];

				for (auto &i = predicate_index; i < original_root.expressions.size(); i++) {
					if (!Charge(context.budget)) {
						return;
					}
					auto &predicate = original_root.expressions[i];
					if (!predicate->CanThrow() && !predicate->IsVolatile() &&
					    !ExpressionBarrier::Contains(*predicate) &&
					    context.filter_properties->IsFilterImplied(input, *predicate)) {
						removed_implied = true;
					} else if (context.budget.IsExhausted()) {
						return;
					} else {
						retained.push_back(std::move(copied_root.expressions[i]));
					}
					paid = false;
				}
				copied_root.expressions = std::move(retained);
			}

			predicate_index = 0;
			rewritten.push_back({fragment->GetPlan(), reinterpret_cast<uintptr_t>(fragment->GetPlan().get())});
			pending.emplace_back(fragment->GetPlan());
			phase = Phase::INPUTS;
		}
		if (phase == Phase::INPUTS) {
			const bool pull_up = !context.OptimizerDisabled(OptimizerType::FILTER_PULLUP);
			while (!pending.empty()) {
				if (!Charge(context.budget)) {
					return;
				}
				auto &input = pending.back().get();
				auto &op = *input;
				vector<unique_ptr<Expression>> constraints;
				if (op.children.empty() && !PrepareInput(op, context, constraints, pull_up)) {
					return;
				}
				paid = false;
				pending.pop_back();
				original_cross_products += op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
				auto &original = original_nodes[reinterpret_cast<uintptr_t>(&op)];
				original.type = op.type;
				for (auto &child : op.children) {
					original.children.push_back(reinterpret_cast<uintptr_t>(child.get()));
					pending.emplace_back(child);
				}
				if (!removed_implied && !original.frozen_expressions) {
					vector<reference<const Expression>> frozen;
					if (original.source) {
						LogicalOperatorVisitor::EnumerateExpressions(
						    *original.source,
						    [&](const unique_ptr<Expression> *value) { frozen.emplace_back(**value); });
					}
					LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *value) {
						const auto index = original.expressions.size();
						if (index < frozen.size() && frozen[index].get().Equals(**value)) {
							original.expressions.emplace_back(frozen[index].get());
						} else {
							original.remapped_expressions.push_back((*value)->Copy());
							original.expressions.emplace_back(*original.remapped_expressions.back());
						}
					});
				}
				if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
					original.join_type = op.Cast<LogicalComparisonJoin>().join_type;
				}
				if (!op.children.empty()) {
					continue;
				}
				missing_leaves++;
				if (op.type == LogicalOperatorType::LOGICAL_GET) {
					if (!original.source) {
						throw InternalException("Missing frozen source for a filter rewrite scan");
					}
					D_ASSERT(SameFilterRegionScan(op.Cast<LogicalGet>(), original.source->Cast<LogicalGet>()));
				}

				if (!constraints.empty()) {
					auto filter = make_uniq<LogicalFilter>();
					filter->expressions = std::move(constraints);
					filter->children.push_back(std::move(input));
					filter->ResolveOperatorTypes();
					input = std::move(filter);
				}
			}
			auto &plan = fragment->GetPlan();
			const auto derive_ranges = HasSparseJoinKey(binding, context, *plan, inputs);
			if (!derive_ranges || (*derive_ranges && !Charge(context.budget))) {
				return;
			}
			paid = false;
			profile.Mark(1);
			if (pull_up) {
				FilterPullup::JoinDecomposition retire = [&](const LogicalComparisonJoin &join) {
					auto found = original_nodes.find(reinterpret_cast<uintptr_t>(&join));
					if (found != original_nodes.end()) {
						found->second.decomposed = true;
					}
				};
				FilterPullup pullup(context.optimizer.context, false, false, retire);
				fragment->GetPlan() = pullup.Rewrite(std::move(fragment->GetPlan()));
			}
			profile.Mark(2);
			context.budget.CheckInterrupt();
			FilterPushdown pushdown(context.optimizer, FilterPushdown::ProjectionMode::PRESERVE_EVALUATION);

			// The native rewrite takes ownership. All Memo reads that can pause must finish first.
			fragment->GetPlan() = pushdown.RewriteWithProperties(
			    std::move(fragment->GetPlan()),
			    [&](LogicalOperator &op, const BoundColumnRefExpression &column,
			        vector<unique_ptr<Expression>> &filters) {
				    auto found = inputs.find(reinterpret_cast<uintptr_t>(&op));
				    if (found == inputs.end() || op.type != LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR) {
					    return false;
				    }
				    auto &input = found->second;
				    auto entry = input.columns.find(column.Binding());
				    if (column.Depth() || entry == input.columns.end() ||
				        op.types[entry->second.slot] != column.GetReturnType()) {
					    throw InternalException("Native filter rewrite requested an invalid input column");
				    }
				    if (op.types[entry->second.slot].EqualsIncludingCollation(column.GetReturnType())) {
					    for (auto &filter : entry->second.filters) {
						    filters.push_back(filter->Copy());
					    }
				    }
				    return true;
			    },
			    [&](const LogicalOperator &op) -> optional<bool> {
				    if (op.type != LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR ||
				        !inputs.count(reinterpret_cast<uintptr_t>(&op))) {
					    return nullopt;
				    }
				    // IsRegionLegal already verified rewrite safety for every opaque input.
				    return false;
			    });
			// Use the scan statistics to prove the bounds independently of the cost estimate and compression.
			if (*derive_ranges && plan->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
				StatisticsPropagator stats(context.optimizer, plan, StatisticsPropagationMode::JOIN_FILTERS);
				stats.PropagateStatistics(plan);
			}
			profile.Mark(3);
			inputs.clear();
			demand = FilterDemand();
			changed = removed_implied;
			phase = Phase::COMPARE;
		}
		if (phase == Phase::COMPARE) {
			while (!rewritten.empty()) {
				if (!Charge(context.budget)) {
					return;
				}
				auto entry = rewritten.back();

				auto &node = entry.slot.get();
				if (node->type == LogicalOperatorType::LOGICAL_FILTER && node->children.size() == 1 &&
				    node->children[0]->type == LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR &&
				    !node->Cast<LogicalFilter>().HasProjectionMap()) {
					auto group = fragment->GetInputGroup(*node->children[0]);
					if (group) {
						for (; predicate_index < node->expressions.size(); predicate_index++) {
							auto &filter = node->expressions[predicate_index];
							if (!checked_implied) {
								if (context.filter_properties->IsFilterImplied(*group, *filter)) {
									continue;
								}
								if (context.budget.IsExhausted()) {
									return;
								}
								checked_implied = true;
							}
							if (!context.filter_properties->HasAppliedOptionalFilter(*group, *filter)) {
								if (context.budget.IsExhausted()) {
									return;
								}
								retained.push_back(std::move(filter));
							}
							checked_implied = false;
						}
						predicate_index = 0;
						node->expressions = std::move(retained);
						if (node->expressions.empty()) {
							auto input = std::move(node->children[0]);
							node = std::move(input);
						}
					}
				}

				paid = false;
				rewritten.pop_back();
				// Compare the parent's edge only after removing any temporary filter on that edge.
				auto &op = *node;
				if (op.type == LogicalOperatorType::LOGICAL_FILTER &&
				    !context.OptimizerDisabled(OptimizerType::REORDER_FILTER)) {
					ExpressionHeuristics(context.optimizer).ReorderLocal(op);
				}
				const auto id = reinterpret_cast<uintptr_t>(&op);
				// Pushdown can rebuild an unchanged filter at a different address.
				const bool compare_filter =
				    !changed && op.type == LogicalOperatorType::LOGICAL_FILTER && !op.HasProjectionMap();
				remaining_cross_products += op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
				remaining_nodes++;
				// A decomposed join's address may already belong to its replacement.
				const bool compare_join = !changed && op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN;
				auto found = original_nodes.find(compare_filter || compare_join ? entry.expected : id);
				optional_ptr<OriginalNode> original;
				if (found != original_nodes.end()) {
					original = found->second;
				}
				if (!original || original->type != op.type || original->children.size() != op.children.size()) {
					changed = true;
				} else if (compare_filter) {
					changed = nested_estimate || !original->MatchesFilter(op);
				} else if (!original->decomposed && entry.expected != id) {
					changed = true;
				} else if (original->frozen_expressions) {
					changed = changed || !Expression::ListEquals(original->source->expressions, op.expressions);
				} else {
					if (original->decomposed) {
						changed = changed || nested_estimate || !original->source ||
						          !SameComparisonJoinParameters(original->source->Cast<LogicalComparisonJoin>(),
						                                        op.Cast<LogicalComparisonJoin>());
					}
					idx_t index = 0;
					LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *value) {
						if (!changed && index < original->expressions.size()) {
							auto &before = original->expressions[index].get();
							changed = original->decomposed ? !SharedExpressionEquality {nullptr}(before, **value)
							                               : !before.Equals(**value);
						}
						index++;
					});
					changed = changed || index != original->expressions.size();
					if (original->join_type && op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
						changed = changed || *original->join_type != op.Cast<LogicalComparisonJoin>().join_type;
					}
				}
				try {
					if (!fragment->GetInputGroup(op) || op.type != LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR) {
						NativeOperatorSnapshot::ValidateSupportedOperator(op);
					}
				} catch (NotImplementedException &) {
					return;
				}
				for (idx_t i = 0; i < op.children.size(); i++) {
					rewritten.push_back({op.children[i], changed ? 0 : original->children[i]});
				}
				if (!op.children.empty()) {
					continue;
				}
				if (!original || original->type != op.type || !original->children.empty() || original->seen) {
					return;
				}
				original->seen = true;
				missing_leaves--;
				if (op.type == LogicalOperatorType::LOGICAL_GET) {
					const bool scan_changed =
					    !SameFilterRegionScan(op.Cast<LogicalGet>(), original->source->Cast<LogicalGet>());
					changed_scan = changed_scan || scan_changed;
					changed = changed || scan_changed;
				}
			}
			context.budget.CheckInterrupt();
			profile.Mark(4);
			if (missing_leaves) {
				return;
			}
			changed = changed || remaining_cross_products != original_cross_products ||
			          remaining_nodes != original_nodes.size();
			if (!changed || (fragment->GetPlan()->children.empty() && fragment->GetInputGroup(*fragment->GetPlan()) &&
			                 !changed_scan)) {
				return;
			}
			fragment->GetPlan()->ResolveOperatorTypes();

			mapping = fragment->GetOutputMapping();
			phase = Phase::CAPTURE;
		}
		if (phase == Phase::CAPTURE) {
			candidate = fragment->ResumeCandidateCapture();
			if (!candidate) {
				return;
			}
			phase = Phase::EMIT;
		}
		emit.TryEmitPreparedPlan(*candidate, mapping);
	}
};
} // namespace

void RegisterNativeFilterRules(NativeRuleRegistry &registry) {
	NativeRuleDefinition rule;
	rule.name = "native_relation_filter_pushdown";
	rule.dependency = NativeRuleDependency::BINDING_FILTER_PROPERTIES;
	rule.option = OptimizerType::FILTER_PUSHDOWN;
	rule.pattern = MemoPattern::CreateFilterLocalPattern();
	rule.filter_input_parent_type = LogicalOperatorType::LOGICAL_FILTER;
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		return IsRegionLegal(binding, context, true);
	};
	rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto state = make_shared_ptr<RelationFilterGeneration>();
		state->Run(binding, context, emit);
		if (context.budget.IsExhausted()) {
			emit.Suspend([state](const MemoBinding &next, NativeRuleContext &ctx, NativeCandidateEmitter &out) {
				state->Run(next, ctx, out);
			});
		}
	};
	registry.RegisterBuiltin(std::move(rule));

	NativeRuleDefinition columns;
	columns.name = "native_filter_output_columns";
	columns.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	columns.stage_independent = true;
	columns.option = OptimizerType::COLUMN_LIFETIME;
	columns.pattern = MemoPattern::CreateColumnLifetimePattern();
	columns.root_types = {LogicalOperatorType::LOGICAL_PROJECTION, LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY};
	columns.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		return IsRegionLegal(binding, context);
	};
	columns.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		ColumnLifetimeBindingAnalysis analysis(binding, context);
		if (!analysis.Generate(context, emit)) {
			auto saved = make_shared_ptr<ColumnLifetimeBindingAnalysis>(std::move(analysis));
			emit.Suspend([saved](const MemoBinding &, NativeRuleContext &ctx, NativeCandidateEmitter &out) {
				saved->Generate(ctx, out);
			});
		}
	};
	registry.RegisterBuiltin(std::move(columns));
}

void RegisterNativeFilteringJoinRules(NativeRuleRegistry &registry) {
	registry.RegisterBuiltin(CreateInListRule(LogicalOperatorType::LOGICAL_FILTER));
	registry.RegisterBuiltin(CreateInListRule(LogicalOperatorType::LOGICAL_PROJECTION));
	registry.RegisterBuiltin(CreateWindowJoinRule(true));
	registry.RegisterBuiltin(CreateWindowJoinRule(false));
	registry.RegisterBuiltin(CreateFilteringMarkRule());
	registry.RegisterBuiltin(CreateDomainRule<true, false>());
	registry.RegisterBuiltin(CreateDomainRule<false, false>());
	registry.RegisterBuiltin(CreateDomainRule<true, true>());
	registry.RegisterBuiltin(CreateDomainRule<false, true>());
}
} // namespace duckdb
