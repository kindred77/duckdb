#include "duckdb/optimizer/cbo/operators/physical_statement.hpp"
#include "duckdb/optimizer/duplicate_eliminated_domain_optimizer.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/planner/operator/logical_copy_to_file.hpp"
#include "duckdb/optimizer/group_by_top_key.hpp"
#include "duckdb/optimizer/cbo/optimizer/cost_based_optimizer.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include <optional>
#include "duckdb/optimizer/cbo/engine/physical_search_session.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/partitioned_execution.hpp"
#include "duckdb/storage/storage_info.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/optimizer/disjunctive_join_rewriter.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/optimizer/cbo/operators/native_implementation.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_explain.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_prepare.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/function/table/table_scan.hpp"
#include "duckdb/common/multi_file/table_function_multi_file.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/common/enums/output_type.hpp"
#include "duckdb/common/tree_renderer.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/logging/log_type.hpp"

#include <algorithm>
#include <chrono>

namespace duckdb {
namespace {
class NativeCBORun {
public:
	NativeCBORun(bool &running, bool &failed, shared_ptr<const cbo::PublicationSnapshot> &publications)
	    : publications(publications), running(running) {
		if (running) {
			failed = true;
			throw InternalException("CBO optimizer cannot be reentered");
		}
		running = true;
		failed = false;
	}
	~NativeCBORun() {
		publications.reset();
		running = false;
	}

private:
	shared_ptr<const cbo::PublicationSnapshot> &publications;
	bool &running;
};

bool HasOptimizerCallbacks(ClientContext &context) {
	for (auto &extension : OptimizerExtension::Iterate(context)) {
		if (extension.pre_optimize_function || extension.optimize_function) {
			return true;
		}
	}
	return false;
}

bool IsSingletonOuterJoin(const LogicalOperator &op) {
	if (op.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN || op.children.size() != 2) {
		return false;
	}
	auto &join = op.Cast<LogicalComparisonJoin>();
	if (join.join_type != JoinType::LEFT || !join.conditions.empty() || !join.expressions.empty() ||
	    !join.mark_types.empty() || !join.duplicate_eliminated_columns.empty() || join.delim_flipped ||
	    !join.left_projection_map.empty() || !join.right_projection_map.empty() ||
	    join.children[1]->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		return false;
	}
	auto &aggregate = join.children[1]->Cast<LogicalAggregate>();
	return aggregate.children.size() == 1 && aggregate.groups.empty() && aggregate.grouping_functions.empty() &&
	       (aggregate.grouping_sets.empty() ||
	        (aggregate.grouping_sets.size() == 1 && aggregate.grouping_sets[0].empty()));
}

bool HasNativeValuesLayout(ClientContext &context, const LogicalExpressionGet &values) {
	if (values.children.size() != 1 || values.expressions.empty() || values.expr_types.empty() ||
	    values.expressions.size() > 100000 / values.expr_types.size()) {
		return false;
	}
	for (const auto &row : values.expressions) {
		if (row.size() != values.expr_types.size()) {
			return false;
		}
		for (idx_t i = 0; i < row.size(); i++) {
			context.InterruptCheck();
			if (!row[i]->GetReturnType().EqualsIncludingCollation(values.expr_types[i])) {
				return false;
			}
		}
	}
	return true;
}

bool IsLiteralValue(const Expression &expression) {
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
		return true;
	}
	// Binding can wrap a literal with a no-op cast when inferring the VALUES column type.
	if (!BoundCastExpression::IsCast(expression)) {
		return false;
	}
	auto &cast = expression.Cast<BoundFunctionExpression>();
	if (!BoundCastExpression::HasValidBindData(cast)) {
		return false;
	}
	auto &child = BoundCastExpression::Child(cast);
	if (child.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		return false;
	}
	auto &conversion = BoundCastExpression::GetBoundCast(cast);
	if (child.GetReturnType().EqualsIncludingCollation(expression.GetReturnType()) && conversion.IsNopCast()) {
		return true;
	}
	return child.Cast<BoundConstantExpression>().GetValue().IsNull() &&
	       cast.Function().GetNullHandling() == FunctionNullHandling::DEFAULT_NULL_HANDLING &&
	       !conversion.HasInitLocalState() && cast.IsFoldable();
}

void LowerNativeInputOperators(unique_ptr<LogicalOperator> &plan, SearchBudget &budget) {
	vector<pair<reference<unique_ptr<LogicalOperator>>, idx_t>> pending;
	pending.emplace_back(plan, 0);
	idx_t nodes = 0;
	while (!pending.empty()) {
		auto entry = pending.back();
		pending.pop_back();
		budget.RecordMandatoryWork();
		if (entry.second >= 1000 || ++nodes > 100000) {
			throw InvalidInputException("CBO input lowering traversal limit exceeded");
		}
		auto &node = entry.first.get();
		unique_ptr<LogicalOperator> replacement;
		if (IsSingletonOuterJoin(*node)) {
			replacement = make_uniq<LogicalCrossProduct>(std::move(node->children[0]), std::move(node->children[1]));
		} else if (node->type == LogicalOperatorType::LOGICAL_EXPRESSION_GET &&
		           node->children[0]->type == LogicalOperatorType::LOGICAL_DUMMY_SCAN &&
		           node->Cast<LogicalExpressionGet>().expressions.size() == 1) {
			auto &values = node->Cast<LogicalExpressionGet>();
			auto &row = values.expressions[0];
			const bool literal = std::all_of(row.begin(), row.end(), [&](const unique_ptr<Expression> &expression) {
				budget.CheckInterrupt();
				return IsLiteralValue(*expression);
			});
			if (literal) {
				// A single literal row needs only a projection over the existing dummy scan.
				replacement = make_uniq<LogicalProjection>(values.table_index, std::move(row));
				replacement->children = std::move(values.children);
			}
		}
		if (replacement) {
			replacement->types = std::move(node->types);
			if (node->has_estimated_cardinality) {
				replacement->SetEstimatedCardinality(node->estimated_cardinality);
			}
			node = std::move(replacement);
		}
		for (auto &child : node->children) {
			pending.emplace_back(child, entry.second + 1);
		}
	}
}

bool CanOptimizeScalars(ClientContext &context, const LogicalOperator &op, idx_t &expressions) {
	vector<pair<reference<const Expression>, idx_t>> scalar;
	LogicalOperatorVisitor::EnumerateExpressions(
	    op, [&](const unique_ptr<Expression> *expression) { scalar.emplace_back(**expression, 0); });
	while (!scalar.empty()) {
		context.InterruptCheck();
		auto current = scalar.back();
		scalar.pop_back();
		auto &expression = current.first.get();
		if (expression.GetExpressionClass() == ExpressionClass::BOUND_AGGREGATE) {
			auto &aggregate = expression.Cast<BoundAggregateExpression>();
			if (aggregate.StateExportMode() != AggregateStateExportMode::STATE_EXPORT &&
			    aggregate.Function().HasRewriteCallback() &&
			    aggregate.Function().GetRewritePolicy() == AggregateRewritePolicy::MANDATORY) {
				return false;
			}
		}
		if (current.second >= 1000 || ++expressions > 100000 ||
		    expression.GetReturnType().id() == LogicalTypeId::UNKNOWN ||
		    expression.GetReturnType().id() == LogicalTypeId::INVALID ||
		    expression.GetExpressionClass() == ExpressionClass::BOUND_SUBQUERY ||
		    expression.GetExpressionClass() == ExpressionClass::BOUND_REF ||
		    (expression.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
		     expression.Cast<BoundColumnRefExpression>().Depth())) {
			return false;
		}
		ExpressionIterator::EnumerateChildren(
		    expression, [&](const Expression &child) { scalar.emplace_back(child, current.second + 1); });
	}
	return true;
}

enum class OrderedScanSearch : uint8_t { DEFAULT, SMALL, STAGED, DISTINCT, FILTERED_JOIN };

enum class DistinctInput : uint8_t { OTHER, SIMPLE, FILTERED_JOIN };

struct InputRuleEligibility {
	bool key_domains = false;
	bool placement = false;
	bool has_mark = false;
	bool grouped_join_graph = false;
	bool grouped_join_layout = false;
	bool grouped_inner_join = false;
	bool has_conditional_join = false;
	bool price_conditional_layouts = false;
	bool filtered_aggregate_join = false;
	bool filtered_set_join = false;
	bool scalar_count_layout = false;
	bool filtered_scalar_outer_join = false;
	bool simple_outer_aggregate = false;
	bool multi_branch_distinct = false;
	bool materialized_join_graph = false;
	idx_t grouped_aggregates = 0;
	OrderedScanSearch ordered_scan = OrderedScanSearch::DEFAULT;
	DistinctInput distinct_input = DistinctInput::OTHER;
	bool grouped_chain = false;

	void ApplyRulePolicy(NativeRulePolicy &policy) const;
	void ClassifyInput(const LogicalOperator &plan, NativeRulePolicy &policy, SearchBudget &budget, idx_t remaining);
	void ConfigureStages(vector<SearchStage> &stages, const NativeRuleRegistry &registry, idx_t aggregate_begin,
	                     idx_t aggregate_end, const NativeRulePolicy &policy, const Memo &memo,
	                     NativeStatisticsProvider &statistics, optional_ptr<const CostContext> incumbent,
	                     SearchBudget &budget, idx_t remaining) const;
};

// DISTINCT set operations bind as grouping over a null-safe semi or anti join.
static bool IsFilteredSetJoin(ClientContext &context, const LogicalOperator &input) {
	if (input.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN || input.children.size() != 2) {
		return false;
	}
	auto &join = input.Cast<LogicalComparisonJoin>();
	if ((join.join_type != JoinType::SEMI && join.join_type != JoinType::ANTI) || join.conditions.empty()) {
		return false;
	}
	for (auto &condition : join.conditions) {
		context.InterruptCheck();
		if (!condition.IsComparison() || condition.GetComparisonType() != ExpressionType::COMPARE_NOT_DISTINCT_FROM) {
			return false;
		}
	}
	for (auto &child : input.children) {
		reference<const LogicalOperator> side = *child;
		if (side.get().type == LogicalOperatorType::LOGICAL_PROJECTION && side.get().children.size() == 1) {
			for (auto &expr : side.get().expressions) {
				context.InterruptCheck();
				if (expr->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
					return false;
				}
			}
			side = *side.get().children.front();
		}
		if (side.get().type != LogicalOperatorType::LOGICAL_FILTER || side.get().children.size() != 1 ||
		    side.get().children.front()->type != LogicalOperatorType::LOGICAL_GET) {
			return false;
		}
	}
	return true;
}

static bool GroupsBothInputs(ClientContext &context, const LogicalAggregate &aggregate, TableIndex left,
                             TableIndex right) {
	bool uses_left = false;
	bool uses_right = false;
	for (auto &group : aggregate.groups) {
		context.InterruptCheck();
		if (group->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			continue;
		}
		const auto table = group->Cast<BoundColumnRefExpression>().Binding().table_index;
		uses_left |= table == left;
		uses_right |= table == right;
		if (uses_left && uses_right) {
			return true;
		}
	}
	return false;
}

bool CanOptimizePlan(ClientContext &context, const LogicalOperator &plan, idx_t initial_depth, CBOAdmission admission,
                     optional_ptr<InputRuleEligibility> eligible = nullptr) {
	context.InterruptCheck();
	if (HasOptimizerCallbacks(context)) {
		return false;
	}
	vector<NativeTopKeyPair> pairs;
	if (!GroupByTopKey::DescribeExistingPairs(
	        plan, pairs, [&]() { context.InterruptCheck(); }, false)) {
		return false;
	}
	struct CapabilityNode {
		reference<const LogicalOperator> op;
		idx_t depth;
		optional_idx cte_scope;
	};
	vector<CapabilityNode> pending {{plan, initial_depth, {}}};
	vector<pair<reference<const LogicalCTE>, optional_idx>> cte_scopes;
	unordered_set<TableIndex> cte_producers;
	bool has_delim = false;
	bool has_grouped_input = false;
	bool recursive = false;
	idx_t nodes = 0;
	idx_t expressions = 0;
	while (!pending.empty()) {
		context.InterruptCheck();
		auto entry = pending.back();
		pending.pop_back();
		auto &op = entry.op.get();
		if (entry.depth >= 1000 || ++nodes > 100000) {
			return false;
		}
		if (eligible && entry.cte_scope.IsValid() && op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT) {
			eligible->materialized_join_graph = true;
		}
		if (eligible && !eligible->placement && op.type == LogicalOperatorType::LOGICAL_PROJECTION &&
		    op.children.size() == 1 && op.children.front()->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
		    op.children.front()->Cast<LogicalComparisonJoin>().join_type == JoinType::INNER) {
			for (auto &expr : op.expressions) {
				if (expr->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
					eligible->placement = true;
					break;
				}
			}
		}
		if (eligible && op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			// Mixed DISTINCT stages can introduce shared inputs and multiple aggregate branches.
			if (op.expressions.size() > 1 && !eligible->multi_branch_distinct) {
				for (auto &expression : op.expressions) {
					context.InterruptCheck();
					if (expression->Cast<BoundAggregateExpression>().IsDistinct()) {
						eligible->multi_branch_distinct = true;
						break;
					}
				}
			}
			const bool grouped = !op.Cast<LogicalAggregate>().groups.empty();
			if (grouped) {
				eligible->grouped_aggregates++;
			}
			auto inner_join = [](const LogicalOperator &input) {
				return input.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
				       input.Cast<LogicalComparisonJoin>().join_type == JoinType::INNER;
			};
			if (op.children.size() == 1) {
				reference<const LogicalOperator> input = *op.children.front();
				while (input.get().type == LogicalOperatorType::LOGICAL_PROJECTION &&
				       input.get().children.size() == 1) {
					context.InterruptCheck();
					input = *input.get().children.front();
				}
				if (input.get().type == LogicalOperatorType::LOGICAL_FILTER && input.get().children.size() == 1) {
					auto &child = *input.get().children.front();
					if (child.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
						auto type = child.Cast<LogicalComparisonJoin>().join_type;
						eligible->filtered_aggregate_join |= type == JoinType::INNER;
						if (type == JoinType::LEFT || type == JoinType::RIGHT) {
							eligible->filtered_scalar_outer_join |= !grouped;
							eligible->scalar_count_layout |=
							    !grouped && !entry.cte_scope.IsValid() && MatchesScalarCountLayout(op);
							eligible->simple_outer_aggregate |= op.expressions.size() == 1;
						}
					}
				}
			}
			if (grouped && op.expressions.empty() && op.children.size() == 1 && !entry.cte_scope.IsValid()) {
				eligible->filtered_set_join |= IsFilteredSetJoin(context, *op.children.front());
			}
			if (grouped && op.children.size() == 1 && inner_join(*op.children.front())) {
				eligible->grouped_inner_join = true;
				for (auto &child : op.children.front()->children) {
					if (inner_join(*child)) {
						eligible->grouped_join_graph = true;
						eligible->grouped_join_layout |= !entry.cte_scope.IsValid() && MatchesGroupedJoinLayout(op);
						break;
					}
				}
				// Normalization leaves these CASE arguments intact for partial aggregation.
				auto &inputs = op.children.front()->children;
				if (eligible->grouped_aggregates == 1 && inputs.size() == 2 &&
				    inputs[0]->type == LogicalOperatorType::LOGICAL_GET &&
				    inputs[1]->type == LogicalOperatorType::LOGICAL_GET &&
				    !op.Cast<LogicalAggregate>().preserve_input_order) {
					idx_t conditional_count = 0;
					for (auto &expression : op.expressions) {
						context.InterruptCheck();
						auto &args = expression->Cast<BoundAggregateExpression>().GetChildren();
						if (args.size() == 1 && args.front()->GetExpressionClass() == ExpressionClass::BOUND_CASE) {
							conditional_count++;
						}
					}
					if (conditional_count) {
						eligible->has_conditional_join = true;
						// Filtered aggregates can replace all CASE inputs without reducing the join first.
						eligible->price_conditional_layouts =
						    conditional_count == op.expressions.size() ||
						    GroupsBothInputs(context, op.Cast<LogicalAggregate>(),
						                     inputs[0]->Cast<LogicalGet>().table_index,
						                     inputs[1]->Cast<LogicalGet>().table_index);
					}
				}
			}
		}
		if (eligible && op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			eligible->has_mark |= op.Cast<LogicalComparisonJoin>().join_type == JoinType::MARK;
			for (auto &child : op.children) {
				eligible->placement |= op.Cast<LogicalComparisonJoin>().join_type == JoinType::INNER &&
				                       child->type == LogicalOperatorType::LOGICAL_PROJECTION;
				has_grouped_input |= child->type == LogicalOperatorType::LOGICAL_PROJECTION &&
				                     child->children.size() == 1 &&
				                     child->children[0]->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
			}
		}
		recursive |= op.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE;
		has_delim |=
		    op.type == LogicalOperatorType::LOGICAL_DELIM_JOIN || op.type == LogicalOperatorType::LOGICAL_DELIM_GET;
		if (op.type == LogicalOperatorType::LOGICAL_ASOF_JOIN && Settings::Get<DebugAsofIejoinSetting>(context)) {
			return false;
		}
		if (op.type == LogicalOperatorType::LOGICAL_GET) {
			auto &get = op.Cast<LogicalGet>();
			if (get.bind_data && !get.function.supports_bind_data_copy &&
			    !TableScanFunction::SupportsBindDataCopy(get.function) &&
			    !TableFunctionMultiFileWrapper::SupportsBindDataCopy(get.function, *get.bind_data)) {
				return false;
			}
		}
		if (op.type == LogicalOperatorType::LOGICAL_EXPRESSION_GET &&
		    !HasNativeValuesLayout(context, op.Cast<LogicalExpressionGet>())) {
			return false;
		}
		try {
			NativeOperatorSnapshot::ValidateSupportedOperator(op);
		} catch (const NotImplementedException &) {
			return false;
		}
		if (!IsSingletonOuterJoin(op) && !DefaultImplementationRules().CanImplement(op)) {
			return false;
		}
		if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			auto &consumer = op.Cast<LogicalCTERef>();
			auto scope = entry.cte_scope;
			while (scope.IsValid() && cte_scopes[scope.GetIndex()].first.get().table_index != consumer.cte_index) {
				context.InterruptCheck();
				scope = cte_scopes[scope.GetIndex()].second;
			}
			if (!scope.IsValid()) {
				return false;
			}
			auto &producer = cte_scopes[scope.GetIndex()].first.get();
			if (producer.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE &&
			    consumer.correlated_columns != producer.correlated_columns.size()) {
				return false;
			}
			if (consumer.is_recurring && (producer.type != LogicalOperatorType::LOGICAL_RECURSIVE_CTE ||
			                              !producer.Cast<LogicalRecursiveCTE>().ref_recurring)) {
				return false;
			}
			if (consumer.chunk_types.size() != producer.column_count) {
				return false;
			}
			const auto &types = producer.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE
			                        ? producer.Cast<LogicalRecursiveCTE>().ReferenceTypes(consumer.is_recurring)
			                        : producer.children[0]->types;
			for (idx_t i = 0; i < types.size(); i++) {
				context.InterruptCheck();
				if (!types[i].EqualsIncludingCollation(consumer.chunk_types[i])) {
					return false;
				}
			}
		}
		if (!CanOptimizeScalars(context, op, expressions)) {
			return false;
		}
		if (op.type == LogicalOperatorType::LOGICAL_ANY_JOIN) {
			auto split = DisjunctiveJoinRewriter::Classify(op);
			// Keep automatic routing on the native rewrite while split search regresses short queries.
			if (split != DisjunctiveJoinRewriter::SplitKind::NONE &&
			    (admission == CBOAdmission::CLIENT || split == DisjunctiveJoinRewriter::SplitKind::EXPRESSION_KEYS) &&
			    !DBConfig::GetConfig(context).GetDisabledOptimizers().count(OptimizerType::DISJUNCTIVE_JOIN_REWRITER)) {
				return false;
			}
		}
		if (op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE ||
		    op.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
			auto &cte = op.Cast<LogicalCTE>();
			if (!cte.table_index.IsValid() || !cte.column_count || !cte_producers.insert(cte.table_index).second ||
			    (!cte.children[0]->types.empty() && cte.column_count != cte.children[0]->types.size())) {
				return false;
			}
			auto scope = cte_scopes.size();
			cte_scopes.emplace_back(cte, entry.cte_scope);
			pending.push_back({*cte.children[1], entry.depth + 1, scope});
			pending.push_back({*cte.children[0], entry.depth + 1, entry.cte_scope});
		} else {
			for (auto &child : op.children) {
				pending.push_back({*child, entry.depth + 1, entry.cte_scope});
			}
		}
	}
	if (eligible) {
		eligible->key_domains = has_grouped_input && !recursive && !plan.CTEContainsDML() &&
		                        DuplicateEliminatedDomainOptimizer::CanOptimizeDomains(plan);
	}
	return !has_delim || NativeAdmission::HasValidDelimScopes(context, plan);
}

static bool IsBinaryScanJoin(const LogicalOperator &join, SearchBudget &budget, bool allow_mark) {
	if (join.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN || join.children.size() != 2) {
		return false;
	}
	auto type = join.Cast<LogicalComparisonJoin>().join_type;
	if (type != JoinType::INNER && !(allow_mark && type == JoinType::MARK)) {
		return false;
	}
	for (auto &child : join.children) {
		reference<const LogicalOperator> input = *child;
		while (input.get().children.size() == 1 && (input.get().type == LogicalOperatorType::LOGICAL_FILTER ||
		                                            input.get().type == LogicalOperatorType::LOGICAL_PROJECTION)) {
			budget.RecordMandatoryWork();
			input = *input.get().children.front();
		}
		if (input.get().type != LogicalOperatorType::LOGICAL_GET || !input.get().children.empty()) {
			return false;
		}
	}
	return true;
}

static OrderedScanSearch ClassifyOrderedScan(const LogicalOperator &plan, SearchBudget &budget, bool distinct_enabled) {
	reference<const LogicalOperator> current = plan;
	optional_ptr<const LogicalMaterializedCTE> producer;
	if (plan.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE && plan.children.size() == 2) {
		auto &cte = plan.Cast<LogicalMaterializedCTE>();
		if (cte.materialize == CTEMaterialize::CTE_MATERIALIZE_ALWAYS || !cte.correlated_columns.empty()) {
			return OrderedScanSearch::DEFAULT;
		}
		producer = cte;
		current = *plan.children[1];
	}
	while (current.get().type == LogicalOperatorType::LOGICAL_PROJECTION && current.get().children.size() == 1) {
		budget.RecordMandatoryWork();
		current = *current.get().children.front();
	}
	const bool limited = current.get().type == LogicalOperatorType::LOGICAL_LIMIT;
	bool small = false;
	if (limited) {
		auto &limit = current.get().Cast<LogicalLimit>();
		if (limit.children.size() != 1 || limit.limit_val.Type() != LimitNodeType::CONSTANT_VALUE ||
		    (limit.offset_val.Type() != LimitNodeType::UNSET &&
		     limit.offset_val.Type() != LimitNodeType::CONSTANT_VALUE)) {
			return OrderedScanSearch::DEFAULT;
		}
		const auto offset =
		    limit.offset_val.Type() == LimitNodeType::CONSTANT_VALUE ? limit.offset_val.GetConstantValue() : 0;
		const auto count = limit.limit_val.GetConstantValue();
		small = count <= STANDARD_VECTOR_SIZE && offset <= DEFAULT_ROW_GROUP_SIZE &&
		        count <= DEFAULT_ROW_GROUP_SIZE - offset;
		current = *limit.children.front();
	}
	if (current.get().type != LogicalOperatorType::LOGICAL_ORDER_BY || current.get().children.size() != 1) {
		return OrderedScanSearch::DEFAULT;
	}
	current = *current.get().children.front();
	bool grouped = false;
	bool split_distinct = false;
	bool filtered = false;
	while (true) {
		budget.RecordMandatoryWork();
		auto &op = current.get();
		if (small && filtered && !grouped && plan.type != LogicalOperatorType::LOGICAL_MATERIALIZED_CTE &&
		    IsBinaryScanJoin(op, budget, false)) {
			return OrderedScanSearch::FILTERED_JOIN;
		}
		// A unary consumer can expose the producer scan after single-use inlining.
		if (producer && op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			auto &ref = op.Cast<LogicalCTERef>();
			if (ref.cte_index != producer->table_index || ref.correlated_columns || ref.is_recurring) {
				return OrderedScanSearch::DEFAULT;
			}
			current = *producer->children.front();
			producer = nullptr;
			continue;
		}
		if (!grouped && op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY && op.children.size() == 1 &&
		    !op.Cast<LogicalAggregate>().groups.empty()) {
			grouped = true;
			// The extra grouping on DISTINCT arguments can itself trigger range expansion.
			split_distinct = distinct_enabled && op.expressions.size() == 1 &&
			                 op.expressions.front()->Cast<BoundAggregateExpression>().IsDistinct();
		} else if (!PartitionedExecution::CanTraceInput(op.type, op.children.size())) {
			break;
		}
		if (op.children.empty()) {
			if (producer) {
				return OrderedScanSearch::DEFAULT;
			}
			if (limited && small && !grouped) {
				return OrderedScanSearch::SMALL;
			}
			if (split_distinct && !limited && plan.type != LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
				return OrderedScanSearch::DISTINCT;
			}
			return limited || filtered || split_distinct ? OrderedScanSearch::STAGED : OrderedScanSearch::DEFAULT;
		}
		filtered |= op.type == LogicalOperatorType::LOGICAL_FILTER;
		current = *op.children.front();
	}
	return OrderedScanSearch::DEFAULT;
}

static bool IsGroupedCTEChain(const LogicalOperator &plan, SearchBudget &budget) {
	auto grouped = [&](const LogicalOperator &input) {
		reference<const LogicalOperator> current = input;
		while (current.get().children.size() == 1) {
			budget.RecordMandatoryWork();
			auto &op = current.get();
			if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				return !op.Cast<LogicalAggregate>().groups.empty();
			}
			if (op.type != LogicalOperatorType::LOGICAL_PROJECTION && op.type != LogicalOperatorType::LOGICAL_FILTER &&
			    op.type != LogicalOperatorType::LOGICAL_ORDER_BY) {
				break;
			}
			current = *op.children.front();
		}
		return false;
	};
	reference<const LogicalOperator> current = plan;
	while (current.get().type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
		budget.RecordMandatoryWork();
		if (current.get().children.size() != 2 || !grouped(*current.get().children[0])) {
			return false;
		}
		current = *current.get().children[1];
	}
	return plan.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE && grouped(current.get());
}

static DistinctInput ClassifyDistinctInput(const LogicalOperator &plan, SearchBudget &budget) {
	reference<const LogicalOperator> current = plan;
	while (current.get().children.size() == 1) {
		budget.RecordMandatoryWork();
		auto &op = current.get();
		if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			auto &input = *op.children.front();
			auto scan = [](const LogicalOperator &child) {
				return child.type == LogicalOperatorType::LOGICAL_GET && child.children.empty();
			};
			if (input.type == LogicalOperatorType::LOGICAL_FILTER && input.children.size() == 1) {
				auto &child = *input.children.front();
				if (scan(child)) {
					return DistinctInput::SIMPLE;
				}
				if (IsBinaryScanJoin(child, budget, true)) {
					for (auto &expr : op.expressions) {
						budget.RecordMandatoryWork();
						if (expr->Cast<BoundAggregateExpression>().IsDistinct()) {
							return DistinctInput::FILTERED_JOIN;
						}
					}
				}
				return DistinctInput::OTHER;
			}
			return input.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
			               input.Cast<LogicalComparisonJoin>().join_type == JoinType::INNER &&
			               input.children.size() == 2 && scan(*input.children[0]) && scan(*input.children[1])
			           ? DistinctInput::SIMPLE
			           : DistinctInput::OTHER;
		}
		if (op.type != LogicalOperatorType::LOGICAL_PROJECTION && op.type != LogicalOperatorType::LOGICAL_ORDER_BY) {
			break;
		}
		current = *op.children.front();
	}
	return DistinctInput::OTHER;
}

static const CostContext &SkipUnaryCosts(const CostContext &input, SearchBudget &budget) {
	reference<const CostContext> current = input;
	while (current.get().children.size() == 1) {
		budget.RecordMandatoryWork();
		current = *current.get().children.front();
	}
	return current.get();
}

static bool HasSmallJoinInputs(const CostContext &root, SearchBudget &budget) {
	auto &join = SkipUnaryCosts(root, budget);
	if (join.input.operation != CostOperation::HASH_JOIN || join.children.size() != 2) {
		return false;
	}
	for (auto &child : join.children) {
		auto &leaf = SkipUnaryCosts(*child, budget);
		auto &output = leaf.input.output;
		if (leaf.input.operation != CostOperation::SCAN || !leaf.children.empty() || output.has_unknown_rows ||
		    output.global_rows <= 0 || output.global_rows > STANDARD_VECTOR_SIZE) {
			return false;
		}
	}
	return true;
}

static optional<double> FilteredJoinThreshold(const CostContext &root, SearchBudget &budget) {
	auto &join = SkipUnaryCosts(root, budget);
	if (join.input.operation != CostOperation::HASH_JOIN || join.children.size() != 2) {
		return nullopt;
	}
	for (auto &child : join.children) {
		if (!SkipUnaryCosts(*child, budget).children.empty()) {
			return nullopt;
		}
	}
	// Stop only if the new plan saves at least the original join's entire local work.
	const auto local = join.cost.total - join.cost.child_cost;
	if (local <= 0 || local > root.cost.total || root.cost.total - local >= root.cost.total) {
		return nullopt;
	}
	return root.cost.total - local;
}

static const CostContext &CTEConsumer(const CostContext &root, vector<reference<const CostContext>> &producers,
                                      SearchBudget &budget) {
	reference<const CostContext> current = root;
	while (current.get().input.operation == CostOperation::CTE && current.get().children.size() == 2) {
		budget.RecordMandatoryWork();
		producers.emplace_back(*current.get().children.front());
		current = *current.get().children.back();
		while (current.get().input.operation == CostOperation::PASS_THROUGH && current.get().children.size() == 1) {
			budget.RecordMandatoryWork();
			current = *current.get().children.front();
		}
	}
	return current.get();
}

static optional<double> CTEBuildThreshold(const CostContext &root, const Memo &memo, SearchBudget &budget,
                                          vector<reference<const CostContext>> &pending) {
	double savings = 0;
	while (!pending.empty()) {
		auto &node = pending.back().get();
		pending.pop_back();
		budget.RecordMandatoryWork();
		for (auto &child : node.children) {
			pending.emplace_back(*child);
		}
		if (node.input.operation != CostOperation::HASH_JOIN || node.children.size() != 2 ||
		    node.cost.build_rows <= node.cost.probe_rows || node.children[0]->input.output.has_unknown_rows ||
		    node.children[1]->input.output.has_unknown_rows) {
			continue;
		}
		auto is_reader = [&](const CostContext &input) {
			return memo.GetOperatorSnapshot(input.expression).GetOperator().type ==
			       LogicalOperatorType::LOGICAL_CTE_REF;
		};
		auto &probe = *node.children.front();
		bool reads_cte = is_reader(probe);
		if (probe.input.operation == CostOperation::HASH_JOIN && probe.children.size() == 2) {
			reads_cte = is_reader(*probe.children.front()) || is_reader(*probe.children.back());
		}
		auto &op = memo.GetOperatorSnapshot(node.expression).GetOperator();
		if (reads_cte && op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
		    op.Cast<LogicalComparisonJoin>().join_type == JoinType::INNER &&
		    memo.GetOperatorSnapshot(node.children[1]->expression).GetOperator().type ==
		        LogicalOperatorType::LOGICAL_GET) {
			// Require the whole plan to save one pass over the excess build rows.
			savings += (node.cost.build_rows - node.cost.probe_rows) / node.cost.threads;
		}
	}
	if (savings >= root.cost.total || root.cost.total - savings >= root.cost.total) {
		return nullopt;
	}
	return root.cost.total - savings;
}

static optional<double> DominantConditionalProducer(const CostContext &root, const Memo &memo, SearchBudget &budget,
                                                    const vector<reference<const CostContext>> &producers) {
	for (auto &producer : producers) {
		reference<const CostContext> current = producer;
		while (current.get().children.size() == 1) {
			budget.RecordMandatoryWork();
			const auto &node = current.get();
			const auto &child = *node.children.front();
			current = child;
			if (node.input.operation != CostOperation::HASH_AGGREGATE &&
			    node.input.operation != CostOperation::PERFECT_HASH_AGGREGATE) {
				continue;
			}
			if (child.input.operation != CostOperation::HASH_JOIN ||
			    node.cost.total - node.cost.child_cost <= root.cost.total / 2 || child.cost.total <= 0) {
				break;
			}
			const auto &op = memo.GetOperatorSnapshot(node.expression).GetOperator();
			for (auto &expr : op.expressions) {
				budget.RecordMandatoryWork();
				const auto &args = expr->Cast<BoundAggregateExpression>().GetChildren();
				if (args.size() == 1 && args.front()->GetExpressionClass() == ExpressionClass::BOUND_CASE) {
					// Require a saving at least as large as the entire join feeding this aggregate.
					const auto target = root.cost.total - child.cost.total;
					if (target >= 0 && target < root.cost.total) {
						return target;
					}
				}
			}
			break;
		}
	}
	return nullopt;
}

static optional<double> DominantConsumerSort(const CostContext &root, const CostContext &consumer) {
	if (consumer.input.operation != CostOperation::LIMIT || consumer.children.size() != 1) {
		return nullopt;
	}
	auto &sort = *consumer.children.front();
	if (sort.input.operation != CostOperation::SORT) {
		return nullopt;
	}
	// Stop only if the entire alternative costs less than the original sort alone.
	auto local = sort.cost.total - sort.cost.child_cost;
	if (local > root.cost.total / 2 && local < root.cost.total) {
		return local;
	}
	return nullopt;
}

static bool HasExpandingGroupedJoin(const CostContext &root, SearchBudget &budget) {
	reference<const CostContext> current = root;
	while (current.get().children.size() == 1) {
		budget.RecordMandatoryWork();
		auto &child = *current.get().children.front();
		auto operation = current.get().input.operation;
		if (operation == CostOperation::HASH_AGGREGATE || operation == CostOperation::PERFECT_HASH_AGGREGATE ||
		    operation == CostOperation::PARTITIONED_AGGREGATE) {
			const auto &join = child.input;
			return join.operation == CostOperation::HASH_JOIN && join.inputs.size() == 2 &&
			       !join.output.has_unknown_rows && !join.inputs[0].has_unknown_rows &&
			       !join.inputs[1].has_unknown_rows &&
			       join.output.global_rows > MaxValue(join.inputs[0].global_rows, join.inputs[1].global_rows);
		}
		current = child;
	}
	return false;
}

std::optional<NativePhysicalImplementation> StatementSink(LogicalOperatorType type) {
	auto rule = cbo::StatementRule::Lookup(type);
	if (rule && rule->sink) {
		return rule->implementation;
	}
	return std::nullopt;
}

bool ReturnsRows(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_INSERT:
		return op.Cast<LogicalInsert>().return_chunk;
	case LogicalOperatorType::LOGICAL_UPDATE:
		return op.Cast<LogicalUpdate>().return_chunk;
	case LogicalOperatorType::LOGICAL_DELETE:
		return op.Cast<LogicalDelete>().return_chunk;
	case LogicalOperatorType::LOGICAL_MERGE_INTO:
		return op.Cast<LogicalMergeInto>().return_chunk;
	default:
		return false;
	}
}

bool IsReturningProjection(const LogicalOperator &op) {
	return op.type == LogicalOperatorType::LOGICAL_PROJECTION && op.children.size() == 1 &&
	       ReturnsRows(*op.children.front());
}

bool IsOrderedActionList(const LogicalOperator &plan) {
	if (plan.type != LogicalOperatorType::LOGICAL_UNION || plan.children.size() < 2 || !plan.children.front()) {
		return false;
	}
	auto &setop = plan.Cast<LogicalSetOperation>();
	const auto action = plan.children.front()->type;
	return setop.setop_all && !setop.allow_out_of_order && setop.column_count == 1 &&
	       (action == LogicalOperatorType::LOGICAL_INSERT || action == LogicalOperatorType::LOGICAL_COPY_TO_FILE);
}

bool CanOptimizeStatement(ClientContext &context, const LogicalOperator &plan, idx_t depth, CBOAdmission admission) {
	context.InterruptCheck();
	if (depth >= 1000 || HasOptimizerCallbacks(context)) {
		return false;
	}
	if (plan.type == LogicalOperatorType::LOGICAL_PREPARE) {
		auto &prepare = plan.Cast<LogicalPrepare>();
		if (plan.children.size() != 1 || !prepare.prepared->properties.bound_all_parameters ||
		    prepare.prepared->properties.always_require_rebind ||
		    (!prepare.prepared->properties.read_databases.empty() && Optimizer::ContainsDataSource(plan))) {
			return false;
		}
		return CanOptimizeStatement(context, *plan.children[0], depth + 1, admission);
	}
	if (IsReturningProjection(plan)) {
		idx_t expressions = 0;
		return CanOptimizeScalars(context, plan, expressions) &&
		       CanOptimizeStatement(context, *plan.children.front(), depth + 1, admission);
	}
	if (plan.type == LogicalOperatorType::LOGICAL_EXPORT) {
		if (!NativeAdmission::IsSupported(plan, NativePhysicalImplementation::EXPORT_DATABASE, plan.children.size())) {
			return false;
		}
		return CanOptimizeStatement(context, *plan.children.front(), depth + 1, admission);
	}
	if (IsOrderedActionList(plan)) {
		if (!NativeAdmission::IsSupported(plan, NativePhysicalImplementation::UNION_ALL, plan.children.size())) {
			return false;
		}
		for (auto &action : plan.children) {
			if (!action || action->type != plan.children.front()->type || ReturnsRows(*action) ||
			    !CanOptimizeStatement(context, *action, depth + 1, admission)) {
				return false;
			}
		}
		return true;
	}
	if (auto sink = StatementSink(plan.type)) {
		return NativeAdmission::IsSupported(plan, *sink, plan.children.size()) &&
		       CanOptimizePlan(context, *plan.children[0], depth + 1, admission);
	}
	if (plan.type == LogicalOperatorType::LOGICAL_EXPLAIN) {
		return plan.children.size() == 1 && CanOptimizeStatement(context, *plan.children[0], depth + 1, admission);
	}
	return CanOptimizePlan(context, plan, depth, admission);
}

unique_ptr<cbo::PhysicalExpression> MakePhysicalStatementNode(unique_ptr<LogicalOperator> logical,
                                                              NativePhysicalImplementation implementation, idx_t stage,
                                                              double selected_cost) {
	const auto family = NativeFamily(implementation);
	auto rule = cbo::StatementRule::Lookup(logical->type);
	if (!rule || rule->implementation != implementation) {
		throw InternalException("Missing physical statement rule");
	}
	auto wrapper = MakeNativeExpression(rule->create.get()(family, logical->children.size()));
	NativeBinding(*wrapper).physical_operator = family;
	NativeBinding(*wrapper).implementation = implementation;
	wrapper->source_stage = stage;
	wrapper->source_cost_context = DConstants::INVALID_INDEX;
	wrapper->selected_cost = selected_cost;
	wrapper->enforcer = false;
	wrapper->single_source = implementation == NativePhysicalImplementation::COLUMN_DATA_SCAN;
	logical->children.clear();
	// An ordered action list derives its layout from the first selected action before detaching.
	if (implementation != NativePhysicalImplementation::UNION_ALL) {
		logical->ResolveOperatorTypesFromChildren();
	}
	wrapper->output_types = logical->types;
	wrapper->output_bindings = logical->GetColumnBindings();
	wrapper->bound_outputs = wrapper->output_bindings;
	if (wrapper->output_types.size() != wrapper->output_bindings.size()) {
		throw InternalException("Native statement changed its output layout");
	}
	for (idx_t slot = 0; slot < wrapper->output_types.size(); slot++) {
		wrapper->output_positions.push_back(slot);
	}
	wrapper->estimated_cardinality = logical->estimated_cardinality;
	NativeBinding(*wrapper).local_operator = std::move(logical);
	return wrapper;
}

// These rewrites consolidate two independent reads of the same bound table.
bool HasRepeatedTable(const Memo &memo, SearchBudget &budget) {
	const auto &sources = memo.GetStatisticsSources();
	if (sources.size() < 2) {
		return false;
	}
	reference_set_t<TableCatalogEntry> tables;
	for (auto id : sources) {
		budget.RecordMandatoryWork();
		auto &op = memo.GetOperatorSnapshot(id).GetOperator();
		if (op.type == LogicalOperatorType::LOGICAL_GET) {
			auto table = op.Cast<LogicalGet>().GetTable();
			if (table && !tables.insert(*table).second) {
				return true;
			}
		}
	}
	return false;
}

void InputRuleEligibility::ApplyRulePolicy(NativeRulePolicy &policy) const {
	if (!placement || policy.disabled.count(OptimizerType::STATISTICS_PROPAGATION)) {
		policy.disabled.insert(OptimizerType::PROJECTION_PLACEMENT);
	}
	if (!key_domains) {
		policy.disabled.insert(OptimizerType::DUPLICATE_ELIMINATED_DOMAIN);
	}
}

void InputRuleEligibility::ClassifyInput(const LogicalOperator &plan, NativeRulePolicy &policy, SearchBudget &budget,
                                         idx_t remaining) {
	const bool distinct_enabled = !policy.disabled.count(OptimizerType::DISTINCT_AGGREGATE_REWRITE);
	if (!policy.disabled.count(OptimizerType::TOP_N) && !policy.disabled.count(OptimizerType::PARTITIONED_EXECUTION) &&
	    (plan.type != LogicalOperatorType::LOGICAL_MATERIALIZED_CTE ||
	     !policy.disabled.count(OptimizerType::CTE_INLINING))) {
		ordered_scan = ClassifyOrderedScan(plan, budget, distinct_enabled);
		if (ordered_scan == OrderedScanSearch::SMALL) {
			policy.disabled.insert(OptimizerType::PARTITIONED_EXECUTION);
		}
	}
	if (remaining / 8 > 0) {
		grouped_chain = grouped_aggregates >= 2 && !has_mark && IsGroupedCTEChain(plan, budget);
		if (distinct_enabled && (multi_branch_distinct || has_mark)) {
			distinct_input = ClassifyDistinctInput(plan, budget);
		}
	}
}

void InputRuleEligibility::ConfigureStages(vector<SearchStage> &stages, const NativeRuleRegistry &registry,
                                           idx_t aggregate_begin, idx_t aggregate_end, const NativeRulePolicy &policy,
                                           const Memo &memo, NativeStatisticsProvider &statistics,
                                           optional_ptr<const CostContext> incumbent, SearchBudget &budget,
                                           idx_t remaining) const {
	const bool pushdown = !policy.disabled.count(OptimizerType::FILTER_PUSHDOWN);
	const bool build_side = !policy.disabled.count(OptimizerType::BUILD_SIDE_PROBE_SIDE);
	const bool case_filter = !policy.disabled.count(OptimizerType::CASE_TO_FILTER_AGGREGATE);
	const bool distinct_join = distinct_input == DistinctInput::FILTERED_JOIN && pushdown;
	const bool distinct_split = ordered_scan == OrderedScanSearch::DISTINCT || distinct_join ||
	                            (multi_branch_distinct && distinct_input == DistinctInput::SIMPLE);
	// Partial aggregation can still expand a multiway join when its order is fixed.
	const bool partial = !policy.disabled.count(OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN);
	const bool grouped_graph = grouped_join_graph && (partial || !policy.disabled.count(OptimizerType::JOIN_ORDER));
	const bool reuse = has_mark &&
	                   (grouped_aggregates >= 2 || (grouped_aggregates && materialized_join_graph && pushdown)) &&
	                   !policy.disabled.count(OptimizerType::AGGREGATE_REUSE) &&
	                   !policy.disabled.count(OptimizerType::MARK_JOIN_SIMPLIFIER);
	const bool expanding = grouped_graph && incumbent && partial && HasExpandingGroupedJoin(*incumbent, budget);
	const bool filtered = filtered_aggregate_join && pushdown;
	const bool range_split = ordered_scan == OrderedScanSearch::STAGED;
	optional<double> cte_threshold;
	auto cte_option = OptimizerType::TOP_N;
	if (incumbent && !reuse && !expanding && !range_split && incumbent->input.operation == CostOperation::CTE) {
		vector<reference<const CostContext>> producers;
		auto &consumer = CTEConsumer(*incumbent, producers, budget);
		if (producers.size() >= 2 && !filtered && !policy.disabled.count(OptimizerType::TOP_N)) {
			cte_threshold = DominantConsumerSort(*incumbent, consumer);
		}
		if (!cte_threshold && !distinct_split && !statistics.HasRecursiveCTE()) {
			optional<double> conditional_target;
			if (producers.size() >= 2 && !filtered && !multi_branch_distinct && partial && case_filter) {
				conditional_target = DominantConditionalProducer(*incumbent, memo, budget, producers);
			}
			if ((producers.size() >= 2 || grouped_graph) && build_side) {
				if (producers.size() == 1) {
					producers.emplace_back(consumer);
				}
				cte_threshold = CTEBuildThreshold(*incumbent, memo, budget, producers);
				if (cte_threshold) {
					cte_option = OptimizerType::BUILD_SIDE_PROBE_SIDE;
				}
			}
			if (!cte_threshold && conditional_target) {
				cte_threshold = conditional_target;
				cte_option = OptimizerType::CASE_TO_FILTER_AGGREGATE;
			}
		}
	}
	// Producer choices multiply consumer contexts. Price relational alternatives before layout variants.
	const bool grouped_cte = grouped_chain && incumbent && !expanding && !filtered && !range_split && !cte_threshold;
	const bool conditional_join = !reuse && !expanding && partial && has_conditional_join && grouped_aggregates == 1 &&
	                              !multi_branch_distinct && !filtered && !range_split && !cte_threshold && case_filter;
	const bool early_join = pushdown && (ordered_scan == OrderedScanSearch::FILTERED_JOIN ||
	                                     (simple_outer_aggregate && incumbent && !multi_branch_distinct && build_side &&
	                                      HasSmallJoinInputs(*incumbent, budget)));
	const bool set_join = filtered_set_join && grouped_aggregates == 1 && !has_mark && !multi_branch_distinct &&
	                      !filtered && !cte_threshold && pushdown && build_side;
	const bool bounded_expansion = set_join || early_join || range_split || distinct_split || grouped_cte ||
	                               conditional_join ||
	                               (cte_threshold && cte_option != OptimizerType::CASE_TO_FILTER_AGGREGATE);
	if (reuse || expanding || filtered || bounded_expansion || cte_threshold) {
		// Price ordinary inputs before join or range expansion can exhaust the query budget.
		vector<RuleId> early_rules;
		auto threshold = cte_threshold;
		const bool targeted = !distinct_split && (range_split || threshold);
		const bool aggregates = !targeted && (reuse || expanding || conditional_join);
		bool price_join_layouts = false;
		if (targeted) {
			price_join_layouts = threshold && cte_option == OptimizerType::CASE_TO_FILTER_AGGREGATE;
		} else if (aggregates) {
			price_join_layouts = conditional_join && price_conditional_layouts;
		} else if (filtered && incumbent && !multi_branch_distinct && !distinct_join) {
			threshold = FilteredJoinThreshold(*incumbent, budget);
			price_join_layouts = !threshold && grouped_aggregates == 1 && !has_mark;
		}
		price_join_layouts = price_join_layouts && !policy.disabled.count(OptimizerType::COLUMN_LIFETIME);
		const bool price_grouping = threshold || grouped_cte;
		auto include = [&](idx_t i) {
			auto &option = registry.GetExplorationRule(RuleId(i)).option;
			if (price_join_layouts &&
			    ((option && *option == OptimizerType::COLUMN_LIFETIME) ||
			     (filtered && registry.GetExplorationRule(RuleId(i)).id == cbo::TransformId::GROUPED_JOIN_LAYOUT))) {
				return true;
			}
			if (targeted) {
				return threshold ? (option && *option == cte_option)
				                 : (!option || *option != OptimizerType::PARTITIONED_EXECUTION);
			}
			if (aggregates) {
				return i >= aggregate_begin && i < aggregate_end;
			}
			if (!option) {
				return false;
			}
			switch (*option) {
			case OptimizerType::FILTER_PUSHDOWN:
				return true;
			case OptimizerType::BUILD_SIDE_PROBE_SIDE:
				return early_join || set_join || distinct_join;
			case OptimizerType::COLUMN_LIFETIME:
				return early_join || set_join || grouped_cte;
			case OptimizerType::TOP_N:
				return early_join;
			case OptimizerType::JOIN_ORDER:
				return early_join || price_grouping;
			case OptimizerType::DISTINCT_AGGREGATE_REWRITE:
				return distinct_split || price_grouping;
			case OptimizerType::MARK_JOIN_SIMPLIFIER:
				return distinct_join;
			case OptimizerType::COMPRESSED_MATERIALIZATION:
				return ordered_scan == OrderedScanSearch::DISTINCT;
			case OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN:
				return price_grouping;
			default:
				return false;
			}
		};
		const bool aggregates_only = aggregates && !price_join_layouts;
		const auto end = aggregates_only ? aggregate_end : registry.GetRuleCount();
		for (idx_t i = aggregates_only ? aggregate_begin : 0; i < end; i++) {
			if (aggregates_only || include(i)) {
				early_rules.emplace_back(i);
			}
		}
		stages[1] = {SearchStageId(1), std::move(early_rules),
		             cte_option == OptimizerType::BUILD_SIDE_PROBE_SIDE ? remaining / 2 : remaining / 8, threshold};
		const auto expansion_budget = reuse ? remaining / 2 : remaining / 8;
		stages.push_back({SearchStageId(2), nullopt,
		                  bounded_expansion ? MinValue<idx_t>(4096, expansion_budget) : expansion_budget});
		// Memo changes invalidate earlier winners. Reprice the final Memo without further transformations.
		stages.push_back({SearchStageId(3), vector<RuleId> {}});
	} else if (grouped_graph || (filtered_scalar_outer_join && build_side) ||
	           (partial && grouped_inner_join && !multi_branch_distinct)) {
		// Price the complete layout before exploring its individual join inputs.
		const bool count_layout =
		    scalar_count_layout && !policy.disabled.count(OptimizerType::OUTER_JOIN_SIMPLIFICATION);
		if (((grouped_join_layout && grouped_aggregates == 1) || count_layout) && pushdown && build_side &&
		    !policy.disabled.count(OptimizerType::JOIN_ORDER) &&
		    !policy.disabled.count(OptimizerType::COLUMN_LIFETIME) &&
		    !policy.disabled.count(OptimizerType::STATISTICS_PROPAGATION)) {
			vector<RuleId> layouts, others;
			for (idx_t i = 0; i < registry.GetRuleCount(); i++) {
				auto id = registry.GetExplorationRule(RuleId(i)).id;
				(id && *id == cbo::TransformId::GROUPED_JOIN_LAYOUT ? layouts : others).emplace_back(i);
			}
			const auto layout_work = remaining / 32;
			stages[1] = {SearchStageId(1), std::move(layouts), layout_work};
			stages.push_back({SearchStageId(2), std::move(others), remaining / 8 - layout_work});
			stages.push_back({SearchStageId(3), vector<RuleId> {}});
			return;
		}
		// Aggregate rewrites can exhaust the budget before either join orientation is repriced.
		stages[1].optional_work_limit = remaining / 8;
		stages.push_back({SearchStageId(2), vector<RuleId> {}});
	}
}

double NativePlanningMilliseconds(std::chrono::steady_clock::time_point start) {
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}
} // namespace

CostBasedOptimizer::CostBasedOptimizer(Binder &binder, ClientContext &context)
    : CostBasedOptimizer(binder, context, CostBasedOptimizerOptions()) {
}
CostBasedOptimizer::CostBasedOptimizer(Binder &binder, ClientContext &context, CostBasedOptimizerOptions options)
    : binder(binder), context(context), options(std::move(options)) {
}

bool CostBasedOptimizer::CanOptimize(ClientContext &context, const LogicalOperator &plan, idx_t initial_depth) {
	return CanOptimizePlan(context, plan, initial_depth, CBOAdmission::DIRECT);
}

bool CostBasedOptimizer::ShouldOptimize(ClientContext &context, const LogicalOperator &plan) {
	return Settings::Get<DebugEnableCboSetting>(context) && Settings::Get<EnableOptimizerSetting>(context) &&
	       !Settings::Get<DebugDisableOptimizerSetting>(context) &&
	       CanOptimizeStatement(context, plan, 0, CBOAdmission::CLIENT);
}

cbo::PhysicalPlan CostBasedOptimizer::SelectStatement(unique_ptr<LogicalOperator> plan, idx_t depth,
                                                      const SearchInspection &inspect, NativeSelectionPurpose purpose) {
	CheckCurrent();
	D_ASSERT(plan && depth < 1000);
	const auto type = plan->type;
	if (IsOrderedActionList(*plan)) {
		// Preserve the binder's dependency order outside set-operation transformations.
		cbo::PhysicalPlan selected;
		vector<unique_ptr<cbo::PhysicalExpression>> actions;
		for (auto &action : plan->children) {
			// An earlier action can run callbacks that change the next action's capabilities.
			if (!actions.empty() && !CanOptimizeStatement(context, *action, depth + 1, CBOAdmission::DIRECT)) {
				throw NotImplementedException("CBO statement is outside the registered native capability domain");
			}
			auto branch = SelectStatement(std::move(action), depth + 1, inspect, purpose);
			actions.push_back(std::move(branch.root));
		}
		plan->types = actions.front()->output_types;
		plan->SetEstimatedCardinality(actions.size());
		selected.root = MakePhysicalStatementNode(std::move(plan), NativePhysicalImplementation::UNION_ALL,
		                                          actions.back()->source_stage, info.selected_cost);
		selected.root->children = std::move(actions);
		return selected;
	}
	if (type == LogicalOperatorType::LOGICAL_EXPORT) {
		auto selected = SelectStatement(std::move(plan->children.front()), depth + 1, inspect, purpose);
		plan->SetEstimatedCardinality(1);
		auto wrapper = MakePhysicalStatementNode(std::move(plan), NativePhysicalImplementation::EXPORT_DATABASE,
		                                         selected.root->source_stage, info.selected_cost);
		wrapper->children.push_back(std::move(selected.root));
		selected.root = std::move(wrapper);
		return selected;
	}
	const auto sink = StatementSink(type);
	const bool returning = IsReturningProjection(*plan);
	if (type != LogicalOperatorType::LOGICAL_EXPLAIN && type != LogicalOperatorType::LOGICAL_PREPARE && !sink &&
	    !returning) {
		return SelectPlan(std::move(plan), inspect, purpose);
	}
	const bool consumes_bindings = type == LogicalOperatorType::LOGICAL_DELETE ||
	                               type == LogicalOperatorType::LOGICAL_UPDATE ||
	                               type == LogicalOperatorType::LOGICAL_MERGE_INTO;
	vector<ColumnBinding> bindings;
	if (consumes_bindings) {
		bindings = plan->children[0]->GetColumnBindings();
	}
	if (type == LogicalOperatorType::LOGICAL_EXPLAIN &&
	    plan->Cast<LogicalExplain>().explain_type == ExplainType::EXPLAIN_SQL) {
		purpose = NativeSelectionPurpose::LOGICAL_INSPECTION;
	}
	const bool writer_statistics = type == LogicalOperatorType::LOGICAL_COPY_TO_FILE &&
	                               plan->Cast<LogicalCopyToFile>().function.copy_to_propagate_statistics;
	auto selected = writer_statistics ? SelectPlan(std::move(plan->children[0]), inspect, purpose, plan)
	                                  : SelectStatement(std::move(plan->children[0]), depth + 1, inspect, purpose);
	const auto stage = selected.root->source_stage;
	const auto cost = selected.root->selected_cost;
	auto checkpoint = [&]() {
		CheckCurrent();
	};
	if (consumes_bindings) {
		// The selected root restores output order, but may use fresh table indexes.
		const auto &input = *selected.root;
		if (bindings.size() != input.bound_outputs.size() || bindings.size() != input.output_positions.size()) {
			throw InternalException("Selected mutation input changed its width");
		}
		column_binding_map_t<ColumnBinding> replacements;
		for (idx_t i = 0; i < bindings.size(); i++) {
			checkpoint();
			auto inserted = replacements.emplace(bindings[i], input.bound_outputs[i]);
			if (input.output_positions[i] != i ||
			    (!inserted.second && inserted.first->second != input.bound_outputs[i])) {
				throw InternalException("Selected mutation input has ambiguous positions");
			}
		}
		NativeRuleFragment::RebindLocalOperator(*plan, nullptr, replacements, false, checkpoint);
	}
	auto implementation = NativePhysicalImplementation::PREPARE;
	if (type == LogicalOperatorType::LOGICAL_EXPLAIN) {
		auto &explain = plan->Cast<LogicalExplain>();
		if (explain.explain_type == ExplainType::EXPLAIN_SQL) {
			EmitSelectedWarnings(*selected.root);
			plan->children[0] = NativePlanSelection::ConsumeLogicalTree(std::move(selected.root), checkpoint);
			auto result = explain.CreateSQLResult(context, binder.GenerateTableIndex());
			selected.root = MakePhysicalStatementNode(std::move(result), NativePhysicalImplementation::COLUMN_DATA_SCAN,
			                                          stage, cost);
			return selected;
		}
		selected.root = NativePlanSelection::WithLogicalView(
		    std::move(selected.root),
		    [&](LogicalOperator &logical) { explain.logical_plan_opt = logical.ToString(context, explain.format); },
		    checkpoint);
		auto renderer = TreeRenderer::CreateRenderer(context, explain.format);
		if (explain.explain_type == ExplainType::EXPLAIN_STANDARD && (!renderer || !renderer->RendersSinglePlan()) &&
		    Settings::Get<ExplainOutputSetting>(context) == ExplainOutputType::OPTIMIZED_ONLY) {
			EmitSelectedWarnings(*selected.root);
			auto result = LogicalExplain::CreateResult(context, binder.GenerateTableIndex(),
			                                           {{"logical_opt", explain.logical_plan_opt}});
			selected.root = MakePhysicalStatementNode(std::move(result), NativePhysicalImplementation::COLUMN_DATA_SCAN,
			                                          stage, cost);
			return selected;
		}
		implementation = NativePhysicalImplementation::EXPLAIN;
	} else if (returning) {
		// A write can change every input value. Prepare callbacks without pre-write column statistics.
		if (!Optimizer::OptimizerDisabled(context, OptimizerType::STATISTICS_PROPAGATION)) {
			StatisticsPropagator statistics(context, checkpoint);
			for (auto &expression : plan->expressions) {
				checkpoint();
				statistics.PropagateExpressionStatistics(expression, {});
			}
		}
		plan->SetEstimatedCardinality(selected.root->estimated_cardinality);
		implementation = NativePhysicalImplementation::PROJECTION;
	} else if (sink) {
		plan->SetEstimatedCardinality(ReturnsRows(*plan) ? selected.root->estimated_cardinality : 1);
		implementation = *sink;
	}
	auto wrapper = MakePhysicalStatementNode(std::move(plan), implementation, stage, cost);
	wrapper->children.push_back(std::move(selected.root));
	selected.root = std::move(wrapper);
	CheckCurrent();
	return selected;
}

// Logical-only EXPLAIN skips the physical constructors that issue these warnings.
void CostBasedOptimizer::EmitSelectedWarnings(const cbo::PhysicalExpression &node) {
	context.InterruptCheck();
	if (node.warn_unordered_offset) {
		CheckCurrent();
		LogicalLimit::WarnUnorderedOffset(context);
		CheckCurrent();
	}
	for (auto &child : node.children) {
		EmitSelectedWarnings(*child);
	}
}

void CostBasedOptimizer::CheckCurrent() const {
	context.InterruptCheck();
	if (failed) {
		throw InternalException("CBO optimizer failed during a reentrant callback");
	}
	if (validate_configuration) {
		validate_configuration();
	}
}

cbo::PhysicalPlan CostBasedOptimizer::SelectPlan(unique_ptr<LogicalOperator> plan, const SearchInspection &inspect,
                                                 NativeSelectionPurpose purpose,
                                                 optional_ptr<unique_ptr<LogicalOperator>> copy_owner) {
	D_ASSERT(plan);
	const auto start = std::chrono::steady_clock::now();
	auto &logger = Logger::Get(context);
	const bool profile_enabled = logger.ShouldLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG);
	std::array<idx_t, 4> profile_marks {};
	auto mark = [&](idx_t index) {
		if (profile_enabled) {
			profile_marks[index] =
			    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
		}
	};
	SearchTaskProfile task_profile;
	NativeRulePolicy policy;
	const bool enabled = Settings::Get<EnableOptimizerSetting>(context);
	const bool debug_disabled = Settings::Get<DebugDisableOptimizerSetting>(context);
	policy.enabled = enabled && !debug_disabled;
	policy.disabled = DBConfig::GetConfig(context).GetDisabledOptimizers();
	const auto native_memory_limit = BufferManager::GetBufferManager(context).GetMaxMemory();
	const auto native_threads = TaskScheduler::GetScheduler(context).NumberOfThreads();
	const auto default_collation = Settings::Get<DefaultCollationSetting>(context);
	const auto perfect_hash_threshold = Settings::Get<PerfectHtThresholdSetting>(context);
	const auto merge_threshold = Settings::Get<ScalarAggregateMergeThresholdSetting>(context);
	const auto asof_threshold = Settings::Get<AsofLoopJoinThresholdSetting>(context);
	const auto asof_ie = Settings::Get<DebugAsofIejoinSetting>(context);
	validate_configuration = [this, merge_threshold, asof_threshold, asof_ie, enabled, debug_disabled, policy,
	                          native_memory_limit, native_threads, default_collation, perfect_hash_threshold]() {
		if (enabled != Settings::Get<EnableOptimizerSetting>(context) ||
		    debug_disabled != Settings::Get<DebugDisableOptimizerSetting>(context) ||
		    policy.disabled != DBConfig::GetConfig(context).GetDisabledOptimizers() ||
		    native_memory_limit != BufferManager::GetBufferManager(context).GetMaxMemory() ||
		    native_threads != TaskScheduler::GetScheduler(context).NumberOfThreads() ||
		    default_collation != Settings::Get<DefaultCollationSetting>(context) ||
		    perfect_hash_threshold != Settings::Get<PerfectHtThresholdSetting>(context) ||
		    merge_threshold != Settings::Get<ScalarAggregateMergeThresholdSetting>(context) ||
		    asof_threshold != Settings::Get<AsofLoopJoinThresholdSetting>(context) ||
		    asof_ie != Settings::Get<DebugAsofIejoinSetting>(context) || HasOptimizerCallbacks(context)) {
			throw InternalException("CBO configuration changed during query planning");
		}
	};
	CheckCurrent();
	// Independent COPY inputs share the statement's optional work limit.
	const auto remaining = options.optional_work_limit - info.optional_work;
	SearchBudget budget(context, remaining);
	NativeRuleRegistry registry;
	RegisterNativeRowNumberRules(registry);
	const auto aggregate_begin = registry.GetRuleCount();
	RegisterNativeAggregateRules(registry);
	const auto aggregate_end = registry.GetRuleCount();
	RegisterNativeSetOperationRules(registry);
	RegisterNativeJoinRules(registry);
	RegisterNativeTopNRules(registry);
	RegisterNativeLimitRules(registry);
	RegisterNativeScanRules(registry);
	RegisterNativeFilterRules(registry);
	RegisterNativeCompressionRules(registry);
	RegisterNativePartitionedExecutionRules(registry);
	RegisterNativeCommonSubExpressionRules(registry);
	RegisterNativeImplementationRules(registry);
	if (publications) {
		publications->Register(registry);
	}
	registry.Freeze();
	if (profile_enabled) {
		task_profile.transform_calls.resize(registry.GetRuleCount(), 0);
		task_profile.transform_elapsed_ns.resize(registry.GetRuleCount(), 0);
	}
	auto stages =
	    options.stages
	        ? *options.stages
	        : vector<SearchStage> {{SearchStageId(0), vector<RuleId> {}, MinValue<idx_t>(4096, remaining / 8)},
	                               {SearchStageId(1)}};
	if (options.stages) {
		// Reject caller-supplied stages before normalization and seed callbacks.
		SearchStage::Validate(stages, registry.GetRuleCount(), budget);
	}
	Optimizer native(binder, context);
	LowerNativeInputOperators(plan, budget);
	if (policy.enabled) {
		plan = NativeRuleAdapter::NormalizeInput(native, std::move(plan), budget, copy_owner);
	}
	CTEFilterDependency::Clear(*plan);
	Planner::VerifyPlan(context, plan);
	CheckCurrent();
	InputRuleEligibility eligible;
	if (!CanOptimizePlan(context, *plan, 0, CBOAdmission::DIRECT, &eligible)) {
		throw NotImplementedException("CBO prepared input is outside the registered native capability domain");
	}
	eligible.ApplyRulePolicy(policy);
	const bool default_search = !options.stages && policy.enabled;
	if (default_search) {
		eligible.ClassifyInput(*plan, policy, budget, remaining);
	}
	mark(0);
	MemoProfile memo_profile;
	Memo memo(1000, 100000, profile_enabled ? &memo_profile : nullptr);
	auto root = memo.InsertLogicalPlan(std::move(plan));
	if (policy.enabled && !HasRepeatedTable(memo, budget)) {
		policy.disabled.insert(OptimizerType::SELF_JOIN_AGGREGATE);
		policy.disabled.insert(OptimizerType::AGGREGATE_REUSE);
		policy.disabled.insert(OptimizerType::SCALAR_AGGREGATE_MERGE);
	}
	NativeStatisticsProvider statistics(context, memo, budget);
	PhysicalSearchSession provider(context, memo, statistics, registry, profile_enabled ? &task_profile : nullptr);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto environment = options.environment;
	environment.resources.memory_limit_bytes =
	    MinValue(environment.resources.memory_limit_bytes, double(native_memory_limit));
	environment.resources.max_threads = MinValue(environment.resources.max_threads, native_threads);
	NativeRuleSearch rules(native, memo, budget, registry, policy, statistics,
	                       collect_details ? NativeRuleHistory::KEEP : NativeRuleHistory::DISCARD);
	SearchEngine engine(memo, statistics, budget, provider, options.enable_pruning, 100000, &rules, false,
	                    profile_enabled ? &task_profile : nullptr,
	                    inspect ? SearchEngine::CostHistory::KEEP : SearchEngine::CostHistory::DISCARD);
	mark(1);
	auto incumbent = engine.CreateIncumbent(root, required, environment, stages[0].id);
	if (default_search && remaining / 8 > 0) {
		eligible.ConfigureStages(stages, registry, aggregate_begin, aggregate_end, policy, memo, statistics, incumbent,
		                         budget, remaining);
	}
	info.had_incumbent = (!info.search_finished || info.had_incumbent) && incumbent != nullptr;
	info.incumbent_cost += incumbent ? incumbent->cost.total : 0;
	info.initial_contexts += engine.GetContextCount();
	CheckCurrent();
	mark(2);
	info.pre_search_work += budget.GetConsumedWork();
	auto result = engine.OptimizeStages(root, required, stages, environment);
	mark(3);
	CheckCurrent();
	auto count_alternative = [](LogicalOperatorType type, idx_t &aggregates, idx_t &joins) {
		aggregates += type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
		joins += type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
		         type == LogicalOperatorType::LOGICAL_ANY_JOIN || type == LogicalOperatorType::LOGICAL_DELIM_JOIN;
	};
	unordered_map<idx_t, LogicalOperatorType> alternatives;
	for (auto &record : rules.GetCandidateRecords()) {
		budget.RecordMandatoryWork();
		if (!record.memo_changed || record.source == record.insertion.expression) {
			continue;
		}
		auto type = memo.GetOperatorSnapshot(record.source).GetOperator().type;
		info.logical_candidates++;
		count_alternative(type, info.aggregate_candidates, info.join_candidates);
		alternatives.emplace(record.insertion.expression.index, type);
	}

	if (!info.search_finished || info.outcome == SearchOutcome::COMPLETED || !result.best) {
		info.outcome = result.outcome;
	}
	info.search_finished = true;
	if (collect_details) {
		for (const auto &stage : engine.GetStageResults()) {
			budget.RecordMandatoryWork();
			info.stages.push_back({stage.stage, stage.result.outcome, stage.optional_work, stage.result.best != nullptr,
			                       stage.result.best ? stage.result.best->cost.total : 0, stage.exploration_rules});
		}
	}
	info.groups += memo.GetGroupCount();
	info.expressions += memo.GetExpressionCount();
	info.contexts += engine.GetContextCount();
	info.pruned_candidates += engine.GetPrunedCandidateCount();
	info.optional_work += budget.GetConsumedWork();
	const auto prior_mandatory = info.mandatory_work;
	info.mandatory_work = prior_mandatory + budget.GetMandatoryWorkCount();
	if (!result.best) {
		if (result.outcome == SearchOutcome::BUDGET_WITHOUT_PLAN) {
			throw InvalidInputException("CBO budget exhausted without a feasible physical plan");
		}
		if (result.outcome == SearchOutcome::STAGE_TIMEOUT_WITHOUT_PLAN) {
			throw InvalidInputException("CBO stage time limit reached without a feasible physical plan");
		}
		if (result.outcome == SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN) {
			throw InvalidInputException("CBO stage work limit reached without a feasible physical plan");
		}
		throw InvalidInputException("CBO found no feasible physical plan");
	}
	info.selected_cost += result.best->cost.total;
	if (inspect) {
		inspect(memo, engine, *result.best);
	}
	const bool enable_filters = policy.enabled && !policy.disabled.count(OptimizerType::JOIN_FILTER_PUSHDOWN);
	const bool verify = Settings::Get<DebugVerifyColumnBindingsSetting>(context);
	cbo::PhysicalPlan artifact;
	artifact.root = NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, binder,
	                                                         purpose, enable_filters ? &native : nullptr, verify);
	if (collect_details) {
		struct SelectedOccurrence {
			reference<const cbo::PhysicalExpression> physical;
			reference<const CostContext> cost;
		};
		vector<SelectedOccurrence> pending {{*artifact.root, *result.best}};
		while (!pending.empty()) {
			budget.RecordMandatoryWork();
			const auto entry = pending.back();
			pending.pop_back();
			const auto &node = entry.physical.get();
			const auto &cost = entry.cost.get();
			const auto &binding = NativeBinding(node);
			D_ASSERT(node.layout || node.source_cost_context == cost.id.index);
			if (!node.layout && !cost.enforcer) {
				auto found = alternatives.find(cost.expression.index);
				if (found != alternatives.end()) {
					count_alternative(found->second, info.selected_aggregate_alternatives,
					                  info.selected_join_alternatives);
				}
			}
			info.implementations.push_back(binding.implementation);
			// Layout restoration wraps the selected occurrence without introducing a cost context.
			D_ASSERT(node.children.size() == (node.layout ? 1 : cost.children.size()));
			for (idx_t i = node.children.size(); i > 0; --i) {
				pending.push_back({*node.children[i - 1], node.layout ? cost : *cost.children[i - 1]});
			}
		}
	}
	CheckCurrent();
	info.mandatory_work = prior_mandatory + budget.GetMandatoryWorkCount();
	info.planning_time_ms += NativePlanningMilliseconds(start);
	if (profile_enabled) {
		try {
			logger.WriteLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG,
			                "CBO planning p0_ns=%llu p1_ns=%llu p2_ns=%llu p3_ns=%llu total_ms=%f work=%llu "
			                "groups=%llu expressions=%llu contexts=%llu",
			                profile_marks[0], profile_marks[1], profile_marks[2], profile_marks[3],
			                info.planning_time_ms, info.optional_work, info.groups, info.expressions, info.contexts);
			for (bool seed : {true, false}) {
				const auto &counts = seed ? task_profile.seeds : task_profile.implementations;
				logger.WriteLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG,
				                "CBO implementation seed=%llu rules=%llu members=%llu outputs=%llu peak_batch=%llu "
				                "peak_groups=%llu",
				                idx_t(seed), counts.rules, counts.members, counts.outputs, counts.peak_batch,
				                counts.peak_groups);
			}
			for (idx_t index = 0; index < SearchTaskProfile::TYPE_COUNT; ++index) {
				if (task_profile.calls[index]) {
					logger.WriteLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG,
					                "CBO tasks type=%llu calls=%llu total_ns=%llu", index, task_profile.calls[index],
					                task_profile.elapsed_ns[index]);
				}
			}
			for (idx_t index = 0; index < task_profile.transform_calls.size(); ++index) {
				if (task_profile.transform_calls[index]) {
					logger.WriteLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG,
					                "CBO rule id=%llu name=%s calls=%llu total_ns=%llu", index,
					                registry.GetRuleName(RuleId(index)), task_profile.transform_calls[index],
					                task_profile.transform_elapsed_ns[index]);
				}
			}
			for (idx_t index = 0; index < memo_profile.counters.size(); ++index) {
				const auto &counter = memo_profile.counters[index];
				logger.WriteLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG,
				                "CBO memo kind=%llu calls=%llu total_ns=%llu", index, counter.calls,
				                counter.elapsed_ns);
			}
			logger.WriteLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG,
			                "CBO memo scalar_cache_entry_bytes=%llu slots=%llu", memo_profile.scalar_cache_entry_bytes,
			                memo.GetExpressionCount());
		} catch (...) {
		}
	}
	return artifact;
}

void CostBasedOptimizer::BeginPlanning(const unique_ptr<LogicalOperator> &plan, CBOAdmission admission) {
	publications = cbo::PublicationSnapshot::Capture(context);
	info = CostBasedOptimizerInfo();
	collect_details = admission == CBOAdmission::DIRECT;
	validate_configuration = {};
	// Client admission covers all direct checks on the unchanged bound statement.
	if (!plan || (admission == CBOAdmission::DIRECT && !CanOptimizeStatement(context, *plan, 0, admission))) {
		throw NotImplementedException("CBO statement is outside the registered native capability domain");
	}
}

unique_ptr<PhysicalPlan> CostBasedOptimizer::Optimize(unique_ptr<LogicalOperator> plan) {
	return Optimize(std::move(plan), CBOAdmission::DIRECT);
}

unique_ptr<PhysicalPlan> CostBasedOptimizer::Optimize(unique_ptr<LogicalOperator> plan, CBOAdmission admission) {
	NativeCBORun run(running, failed, publications);
	BeginPlanning(plan, admission);
	auto selected = SelectStatement(std::move(plan), 0);
	const auto start = std::chrono::steady_clock::now();
	auto sealed = NativePlanSelection::Seal(context, std::move(selected));
	CheckCurrent();
	auto physical = CBOPlanTranslator::Translate(context, std::move(sealed));
	CheckCurrent();
	info.native_build_time_ms = NativePlanningMilliseconds(start);
	info.physical_built = true;
	return physical;
}
unique_ptr<LogicalOperator> CostBasedOptimizer::OptimizeLogicalForInspection(unique_ptr<LogicalOperator> plan) {
	NativeCBORun run(running, failed, publications);
	BeginPlanning(plan, CBOAdmission::DIRECT);
	auto selected = SelectStatement(std::move(plan), 0, {}, NativeSelectionPurpose::LOGICAL_INSPECTION);
	auto logical = NativePlanSelection::ConsumeLogicalTree(std::move(selected.root), [&]() { CheckCurrent(); });
	CheckCurrent();
	return logical;
}
cbo::PhysicalPlan CostBasedOptimizer::OptimizePhysicalSelectionForTesting(unique_ptr<LogicalOperator> plan,
                                                                          const SearchInspection &inspect) {
	NativeCBORun run(running, failed, publications);
	BeginPlanning(plan, CBOAdmission::DIRECT);
	auto selected = SelectStatement(std::move(plan), 0, inspect);
	CheckCurrent();
	return selected;
}

const CostBasedOptimizerInfo &CostBasedOptimizer::GetInfo() const {
	return info;
}
} // namespace duckdb
