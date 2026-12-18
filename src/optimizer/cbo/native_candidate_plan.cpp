#include "duckdb/optimizer/partitioned_execution.hpp"
#include "duckdb/optimizer/group_by_top_key.hpp"
#include "duckdb/optimizer/common_subplan_optimizer.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/function/table/table_scan.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/rule_registry.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/optimizer/row_number_rewriter.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/optimizer/cbo/native_candidate_plan.hpp"
#include "duckdb/optimizer/cbo/memo_expression_handle.hpp"
#include "duckdb/optimizer/cbo/statistics_provider.hpp"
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

} // namespace

struct NativeCandidatePlan::SharedScanProgress {
	GroupId group;
	bool aggregated = false;
	vector<GroupId> path;
	MemoExpressionHandle::InputProgress input;
	idx_t output = 0;

	bool Advance(const Memo &memo, SearchBudget &budget) {
		auto checkpoint = [&]() {
			return budget.TryConsumeWork(SearchWork::GENERATE);
		};
		for (;;) {
			budget.CheckInterrupt();
			if (path.size() + 1 >= memo.GetMaximumDepth()) {
				return false;
			}
			const auto owner = memo.ResolveGroup(group);
			auto id = memo.GetRepresentativeExpressionId(owner);
			const auto type = memo.GetOperatorSnapshot(id).GetOperator().type;
			if (memo.ContainsCircularDependencies(id) ||
			    (owner != group && type != LogicalOperatorType::LOGICAL_PROJECTION &&
			     type != LogicalOperatorType::LOGICAL_FILTER)) {
				return false;
			}
			auto handle = MemoExpressionHandle::Attach(memo, owner, id, budget, input,
			                                           MemoExpressionHandle::CollationMismatch::REJECT);
			if (!handle || !CheckSharedOutputs(handle->GetOutputBindings(), memo.GetOriginalOutputBindings(owner),
			                                   output, checkpoint)) {
				return false;
			}
			auto &snapshot = memo.GetOperatorSnapshot(id);
			if (!snapshot.IsLocalRewriteSafe(checkpoint)) {
				return false;
			}
			try {
				auto &scalar = snapshot.GetScalarProperties([&]() {
					if (!checkpoint()) {
						throw NativeCandidateBudgetExhausted();
					}
				});
				if (!scalar.supported_bindings || !scalar.can_push_order) {
					return false;
				}
			} catch (const NativeCandidateBudgetExhausted &) {
				return false;
			}
			auto &op = handle->GetOperator();
			if (ClassifyLogicalOperatorLocalRepeatability(op) != LogicalOperatorRepeatability::REPEATABLE) {
				return false;
			}
			bool barrier = false;
			LogicalOperatorVisitor::EnumerateExpressions(
			    op, [&](const unique_ptr<Expression> *expr) { barrier |= ExpressionBarrier::Contains(**expr); });
			if (barrier) {
				return false;
			}
			auto &children = memo.GetChildGroups(id);
			if (op.type == LogicalOperatorType::LOGICAL_GET) {
				auto &get = op.Cast<LogicalGet>();
				if (!aggregated || !children.empty() || !TableScanFunction::SupportsBindDataCopy(get.function) ||
				    !get.bind_data || get.bind_info || get.at_clause || get.dynamic_filters ||
				    get.extra_info.sample_options || get.table_filters.HasFilters() || get.has_pushed_projection ||
				    !get.scan_partition_indices.empty() || !get.parameters.empty() || !get.named_parameters.empty() ||
				    get.source_ordinality != OrdinalityType::WITHOUT_ORDINALITY) {
					return false;
				}
				auto &bind = get.bind_data->Cast<TableScanBindData>();
				if (bind.is_index_scan || bind.is_create_index || bind.order_options || bind.partitions_to_scan ||
				    bind.index_template || !bind.table.IsDuckTable()) {
					return false;
				}
				path.push_back(group);
				return true;
			}
			if (children.size() != 1) {
				return false;
			}
			if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY && !aggregated) {
				if (op.Cast<LogicalAggregate>().preserve_input_order) {
					return false;
				}
				aggregated = true;
				for (auto &expr : op.expressions) {
					auto &agg = expr->Cast<BoundAggregateExpression>();
					if (agg.Function().GetOrderDependent() == AggregateOrderDependent::ORDER_DEPENDENT) {
						return false;
					}
				}
			} else if (op.type != LogicalOperatorType::LOGICAL_PROJECTION &&
			           op.type != LogicalOperatorType::LOGICAL_FILTER) {
				return false;
			}

			path.push_back(group);
			group = handle->GetChildGroup(0);
			output = 0;
		}
	}
};

struct NativeCandidatePlan::SharedProjectionProgress {
	struct BranchLayout {
		Memo::SlotMappingProgress walk;
		optional<MemoSlotMapping> mapping;

		bool Resolve(const Memo &memo, GroupId branch, const std::function<bool()> &checkpoint) {
			const auto owner = memo.ResolveGroup(branch);
			if (owner == branch || mapping) {
				return true;
			}
			struct Incomplete {};
			try {
				mapping = memo.GetSlotMapping(
				    branch, owner,
				    [&]() {
					    if (!checkpoint()) {
						    throw Incomplete();
					    }
				    },
				    walk);
			} catch (const Incomplete &) {
				return false;
			}
			return true;
		}
	};

	BranchLayout layout;
	vector<GroupId> projections;
	optional<SharedProjection> result;
	column_binding_map_t<idx_t> slots;
	vector<idx_t> outputs;
	idx_t composed = 0;
	bool started = false;
	idx_t output = 0;

	optional<SharedProjection> Resolve(const Memo &memo, GroupId branch, const std::function<bool()> &checkpoint,
	                                   optional_ptr<const vector<LogicalType>> expected = nullptr) {
		if (!result) {
			auto group = projections.empty()
			                 ? branch
			                 : memo.GetChildGroups(memo.GetRepresentativeExpressionId(projections.back()))[0];
			while (true) {
				if (!started) {
					if (!checkpoint() || projections.size() >= memo.GetMaximumDepth()) {
						return nullopt;
					}
					started = true;
				}
				auto id = memo.GetRepresentativeExpressionId(group);
				const auto &snapshot = memo.GetOperatorSnapshot(id);
				if (!CheckSharedOutputs(snapshot.GetOutputBindings(),
				                        memo.GetOriginalOutputBindings(memo.GetExpressionGroup(id)), output,
				                        checkpoint)) {
					return nullopt;
				}
				const auto type = snapshot.GetOperator().type;
				if (type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
					break;
				}
				const auto &children = memo.GetChildGroups(id);
				if (type != LogicalOperatorType::LOGICAL_PROJECTION || children.size() != 1) {
					return nullopt;
				}
				projections.push_back(group);
				group = children[0];
				started = false;
				output = 0;
			}
			if (projections.empty() || memo.ResolveGroup(group) != group ||
			    memo.GetOriginalOutputBindings(group).size() >= memo.GetOriginalOutputBindings(branch).size()) {
				return nullopt;
			}
			// Compose from the aggregate outward. Check even unused expressions before dropping a layer.
			result = SharedProjection {group, projections.size(), {}};
		}
		while (composed < projections.size()) {
			const auto layer = projections.size() - composed - 1;
			auto group = projections[layer];
			if (!layout.Resolve(memo, group, checkpoint)) {
				return nullopt;
			}
			const auto &snapshot = memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(group));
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
				auto parent = memo.GetRepresentativeExpressionId(projections[layer - 1]);
				declared = memo.GetOperatorSnapshot(parent).GetChildOutputTypes()[0];
			}
			if (declared && declared->size() != expressions.size()) {
				return nullopt;
			}
			while (outputs.size() < expressions.size()) {
				const auto index = layout.mapping ? layout.mapping->GetTarget(outputs.size()) : outputs.size();
				const auto &expression = expressions.at(index);
				if (!checkpoint() || expression->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
					return nullopt;
				}
				const auto &column = expression->Cast<BoundColumnRefExpression>();
				auto found = slots.find(column.Binding());
				if (column.Depth() || found == slots.end() ||
				    !column.GetReturnType().EqualsIncludingCollation(types[found->second]) ||
				    (declared && !column.GetReturnType().EqualsIncludingCollation((*declared)[outputs.size()]))) {
					return nullopt;
				}
				outputs.push_back(composed == 0 ? found->second : result->slots.at(found->second));
			}

			result->slots = std::move(outputs);
			outputs.clear();
			slots.clear();
			layout = BranchLayout();
			composed++;
		}
		return std::move(result);
	}
};

optional<NativeCandidatePlan::SharedProjection>
NativeCandidatePlan::ResolveSharedProjection(const Memo &memo, GroupId branch,
                                             const std::function<bool()> &checkpoint) {
	SharedProjectionProgress progress;
	return progress.Resolve(memo, branch, checkpoint);
}

struct NativeCandidatePlan::SharedAggregateGeneration {
	SharedAggregateGeneration(const Memo &memo, SharedAggregateLayout layout)
	    : revision(memo.GetRevision()), compact(layout == SharedAggregateLayout::AGGREGATE_OUTPUT) {
	}
	idx_t revision;
	bool compact;
	idx_t member_position = 0;
	bool checked = false;
	GroupPropertyVersion version {};
	SharedProjectionProgress projection;
	vector<SharedProjection> projections;
	SharedScanProgress scan;
	vector<vector<GroupId>> paths;
	unique_ptr<LogicalOperator> plan;
	GroupId producer_group;
	vector<vector<idx_t>> outputs = vector<vector<idx_t>>(2);
	SharedProjectionProgress::BranchLayout layout;
	vector<ProjectionIndex> filter_map;
	vector<unique_ptr<Expression>> expressions;
	vector<unique_ptr<Expression>> groups;
	unique_ptr<LogicalOperator> subtree;
	unique_ptr<SiblingOutputMatcher> matcher;
	vector<idx_t> right_slots;
	vector<Identifier> names;
	bool reordered = false;
	idx_t consumer = 0;
	idx_t position = 0;
	optional<NativeCandidatePlan> candidate;

	bool Prepare(const Memo &memo, GroupExpressionId source, SearchBudget &budget, Binder &binder) {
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
			if (op.type != LogicalOperatorType::LOGICAL_UNION || !op.Cast<LogicalSetOperation>().setop_all ||
			    branches.size() != 2 || branches[0] == branches[1] || memo.ResolveGroup(target) != target ||
			    memo.GetRepresentativeExpressionId(target) != source || !binder.context.HasActiveTransaction()) {
				return false;
			}

			version = memo.GetLogicalPropertiesVersion(target);
			while (auto member =
			           memo.NextLogicalGroupExpression(target, member_position, budget, SearchWork::GENERATE)) {
				auto origin = memo.GetExpressionOrigin(*member);
				if (origin && origin->source == source &&
				    memo.GetOperatorSnapshot(*member).GetOperator().type ==
				        LogicalOperatorType::LOGICAL_MATERIALIZED_CTE &&
				    (memo.GetChildGroups(*member)[0] != branches[0]) == compact) {
					return false;
				}
			}

			if (budget.IsExhausted()) {
				return false;
			}
			checked = true;
			scan.group = branches[0];
		}
		while (compact && projections.size() < branches.size()) {
			const auto &expected = memo.GetOperatorSnapshot(source).GetChildOutputTypes()[projections.size()];
			auto resolved = projection.Resolve(
			    memo, branches[projections.size()], [&]() { return budget.TryConsumeWork(SearchWork::GENERATE); },
			    expected);
			if (!resolved) {
				return false;
			}
			projections.push_back(std::move(*resolved));
			projection = SharedProjectionProgress();
		}
		while (paths.size() < branches.size()) {
			if (!scan.Advance(memo, budget)) {
				return false;
			}
			paths.push_back(std::move(scan.path));
			if (paths.size() < branches.size()) {
				scan = SharedScanProgress();
				scan.group = branches[paths.size()];
			}
		}
		if (!Match(memo, source, budget, binder) || !PrepareConsumers(budget)) {
			return false;
		}
		Capture(memo, source, binder);
		return true;
	}

	// Build the matcher input in each edge's declared coordinates. Parent expressions and filter maps
	// already reference those slots, including when an input projection has since been merged.
	bool BuildBranch(const Memo &memo, GroupExpressionId source, idx_t index, SearchBudget &budget) {
		auto checkpoint = [&]() {
			return budget.TryConsumeWork(SearchWork::GENERATE);
		};
		auto &path = paths[index];
		const auto skip = compact ? projections[index].depth : idx_t(0);
		while (path.size() > skip) {
			const auto group = path.back();
			if (!layout.Resolve(memo, group, checkpoint)) {
				return false;
			}
			const auto &snapshot = memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(group));
			const auto &op = snapshot.GetOperator();
			const auto &bindings = memo.GetOriginalOutputBindings(group);
			const auto parent = path.size() == 1 ? source : memo.GetRepresentativeExpressionId(path[path.size() - 2]);
			const auto &types = memo.GetOperatorSnapshot(parent).GetChildOutputTypes()[path.size() == 1 ? index : 0];
			const bool filter = op.type == LogicalOperatorType::LOGICAL_FILTER;
			if (layout.mapping) {
				if (bindings.size() != types.size() || bindings.size() != layout.mapping->GetColumnCount()) {
					return false;
				}
				if (filter) {
					// Predicates still read the child directly. Only the pass-through output slots move.
					const auto &map = op.Cast<LogicalFilter>().projection_map;
					while (filter_map.size() < bindings.size()) {
						const auto i = filter_map.size();
						const auto slot = layout.mapping->GetTarget(i);
						if (!checkpoint() || snapshot.GetOutputBindings().at(slot) != bindings[i] ||
						    !op.types.at(slot).EqualsIncludingCollation(types[i])) {
							return false;
						}
						filter_map.push_back(map.empty() ? ProjectionIndex(slot) : map.at(slot));
					}
				} else if (bindings.empty() || bindings.size() != op.expressions.size()) {
					return false;
				}
			}
			while (expressions.size() < op.expressions.size()) {
				if (!checkpoint()) {
					return false;
				}
				const auto i = expressions.size();
				const auto slot = layout.mapping && !filter ? layout.mapping->GetTarget(i) : i;
				if (layout.mapping && !filter &&
				    (bindings[i] != ColumnBinding(bindings[0].table_index, ProjectionIndex(i)) ||
				     !op.types.at(slot).EqualsIncludingCollation(types[i]))) {
					return false;
				}
				expressions.push_back(op.expressions.at(slot)->Copy());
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
			if (layout.mapping) {
				if (filter) {
					node->Cast<LogicalFilter>().projection_map = std::move(filter_map);
					filter_map.clear();
				} else {
					node->Cast<LogicalProjection>().table_index = bindings[0].table_index;
				}
				node->types = types;
				layout = SharedProjectionProgress::BranchLayout();
			}
			if (subtree) {
				node->children.push_back(std::move(subtree));
			}
			subtree = std::move(node);
			path.pop_back();
		}
		if (!subtree) {
			return false;
		}
		plan->children.push_back(std::move(subtree));
		if (compact) {
			outputs[index] = std::move(projections[index].slots);
		}
		return true;
	}

	bool Match(const Memo &memo, GroupExpressionId source, SearchBudget &budget, Binder &binder) {
		const auto &branches = memo.GetChildGroups(source);
		if (!plan) {
			auto get = [&](GroupId group) -> const LogicalGet & {
				return memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(group))
				    .GetOperator()
				    .Cast<LogicalGet>();
			};
			auto &left = get(paths[0].back());
			auto &right = get(paths[1].back());
			if (left.GetTable() != right.GetTable() || left.table_index == right.table_index) {
				return false;
			}
			if (paths[0].size() + paths[1].size() >= memo.GetMaximumNodes() ||
			    !budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			plan = memo.GetOperatorSnapshot(source).CopyOperatorWithoutChildren();
			if (plan->Cast<LogicalSetOperation>().correlated_column_count) {
				return false;
			}
			producer_group = compact ? projections[0].producer : branches[0];
		}
		auto &body = plan->Cast<LogicalSetOperation>();
		while (body.children.size() < branches.size()) {
			if (!BuildBranch(memo, source, body.children.size(), budget)) {
				return false;
			}
		}
		if (right_slots.empty()) {
			if (!matcher) {
				matcher = make_uniq<SiblingOutputMatcher>(binder.context, plan,
				                                          memo.GetOriginalOutputBindings(producer_group));
			}
			auto result = matcher->Resume([&]() { return budget.TryConsumeWork(SearchWork::GENERATE); });
			if (!result) {
				return false;
			}
			matcher.reset();
			right_slots = std::move(*result);
			if (right_slots.empty()) {
				return false;
			}
			budget.CheckInterrupt();
			if (!compact && body.children[0]->types.size() != body.column_count) {
				return false;
			}
		}
		return true;
	}

	const vector<idx_t> &ConsumerSlots(idx_t index) const {
		return !compact && reordered && index == 1 ? right_slots : outputs[index];
	}

	bool PrepareConsumers(SearchBudget &budget) {
		const auto &body = plan->Cast<LogicalSetOperation>();
		const auto &types = body.children[0]->types;
		while (names.size() < types.size()) {
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			auto i = names.size();
			reordered |= right_slots[i] != i;
			names.emplace_back("col" + to_string(i));
		}
		while (consumer < outputs.size()) {
			const auto &slots = ConsumerSlots(consumer);
			while (position < slots.size()) {
				if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				if (consumer == 1 && compact && reordered) {
					outputs[consumer][position] = right_slots.at(slots[position]);
				}
				position++;
			}
			position = 0;
			consumer++;
		}
		return true;
	}

	void Capture(const Memo &memo, GroupExpressionId source, Binder &binder) {
		auto &body = plan->Cast<LogicalSetOperation>();
		// Allocate binder indexes only once the full consumer layout is ready.
		if (!reordered) {
			right_slots.clear();
		}
		auto producer = std::move(body.children[0]);
		const auto &types = producer->types;
		auto index = binder.GenerateTableIndex();
		for (idx_t i = 0; i < body.children.size(); i++) {
			auto &child = body.children[i];
			child = make_uniq<LogicalCTERef>(binder.GenerateTableIndex(), index, types, names);
			const auto &slots = ConsumerSlots(i);
			if (!slots.empty()) {
				child = CommonSubplanOptimizer::ProjectCTERef(binder, std::move(child), slots);
			}
		}
		auto shared = make_uniq<LogicalMaterializedCTE>("shared", index, names.size(), std::move(producer),
		                                                std::move(plan), CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
		shared->ResolveOperatorTypes();
		auto root = NativeOperatorSnapshot::CaptureOperator(std::move(shared));
		auto query = NativeOperatorSnapshot::CaptureOperator(std::move(root.children[1]));
		NativeCandidatePlan result;
		vector<NativeCandidateInput> inputs;
		for (auto &child : query.children) {
			auto consumer = NativeOperatorSnapshot::CaptureOperator(std::move(child));
			vector<NativeCandidateInput> children;
			if (!consumer.children.empty()) {
				auto ref = NativeOperatorSnapshot::CaptureOperator(std::move(consumer.children[0]));
				children.push_back(
				    NativeCandidateInput::NewExpression(result.AddExpression(std::move(ref.snapshot), {})));
			}
			auto id = result.AddExpression(std::move(consumer.snapshot), std::move(children));
			inputs.push_back(NativeCandidateInput::NewExpression(id));
		}
		auto consumers = result.AddExpression(std::move(query.snapshot), std::move(inputs));
		result.AddExpression(std::move(root.snapshot), {NativeCandidateInput::ExistingGroup(producer_group),
		                                                NativeCandidateInput::NewExpression(consumers)});
		result.shared_aggregate = make_uniq<SharedAggregateCertificate>(SharedAggregateCertificate {
		    memo, source, memo.GetLogicalExpressionIdentity(source), version, std::move(right_slots)});

		candidate = std::move(result);
	}

	void Generate(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		if (Prepare(context.memo, binding.expression, context.budget, context.optimizer.binder)) {
			vector<idx_t> mapping;
			emit.TryEmitPreparedPlan(*candidate, mapping);
		}
	}
};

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
					    memo.GetTopKeySource(node.expression).IsValid()) {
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
			if (!candidate->top_key) {
				candidate->top_key = make_uniq<TopKeyCertificate>(
				    TopKeyCertificate {memo, binding.expression, memo.GetLogicalExpressionIdentity(binding.expression),
				                       binding.group, memo.GetLogicalMembersVersion(binding.group).group_identity,
				                       input, memo.GetLogicalMembersVersion(input).group_identity, pruner, mapping});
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
			auto scan = input.CopyOperatorWithoutChildren();
			if (!inputs.empty() || node.Cast<LogicalGet>().function.stability == FunctionStability::VOLATILE ||
			    ClassifyLogicalOperatorLocalRepeatability(*scan) != LogicalOperatorRepeatability::REPEATABLE) {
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
	if (top_key || row_number || shared_aggregate) {
		throw InvalidInputException("Cannot modify or expose operator expressions in a sealed %s candidate",
		                            top_key ? "TopKey" : (row_number ? "row-number" : "shared aggregate"));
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
