#include "duckdb/common/types/hash.hpp"
#include "duckdb/optimizer/cbo/native_filter_properties.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/optimizer/filter_implication.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

namespace duckdb {

struct NativeFilterProperties::ExpressionFragment {
	unique_ptr<LogicalOperator> plan;
	vector<ColumnBinding> outputs;
	vector<pair<optional_ptr<LogicalOperator>, GroupId>> inputs;
	idx_t memo_version = DConstants::INVALID_INDEX;

	unique_ptr<LogicalOperator> &GetPlan() {
		return plan;
	}
	const vector<ColumnBinding> &GetOutputBindings() const {
		return outputs;
	}
	optional<GroupId> GetInputGroup(const LogicalOperator &op) const {
		for (auto &entry : inputs) {
			if (entry.first.get() == &op) {
				return entry.second;
			}
		}
		return nullopt;
	}
};

NativeFilterProperties::NativeFilterProperties(Optimizer &optimizer_p, const Memo &memo_p, SearchBudget &budget_p)
    : optimizer(optimizer_p), memo(memo_p), budget(budget_p) {
}

NativeFilterProperties::~NativeFilterProperties() = default;

void NativeFilterProperties::Refresh() {
	version = memo.GetVersion();
}

void NativeFilterProperties::CheckGroup(GroupId group) {
	if (version != memo.GetVersion()) {
		throw InternalException("Memo changed during native filter property derivation");
	}
	auto current = memo.GetLogicalPropertiesVersion(group);
	auto found = property_versions.find(group.index);
	if (found != property_versions.end() && found->second == current) {
		return;
	}
	dependency_ids.erase(group.index);
	safe.erase(group.index);
	guarantees.erase(group.index);
	property_versions.insert_or_assign(group.index, current);
}

idx_t NativeFilterProperties::DependencyKeyHash::operator()(const vector<idx_t> &key) const {
	hash_t hash = 0;
	for (auto value : key) {
		hash = CombineHash(hash, value);
	}
	return hash;
}

bool NativeFilterProperties::AppendDependencyKey(GroupId group, vector<idx_t> &key) {
	Refresh();
	CheckGroup(group);
	if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
		return false;
	}
	auto found = dependency_ids.find(group.index);
	if (found == dependency_ids.end()) {
		if (!BuildDependencyKey(group)) {
			return false;
		}
		found = dependency_ids.find(group.index);
	}
	key.insert(key.end(), {group.index, found->second});
	return true;
}

bool NativeFilterProperties::BuildDependencyKey(GroupId group) {
	struct Frame {
		GroupId input;
		GroupId canonical;
		vector<idx_t> key;
		vector<GroupId> children;
		idx_t next_child = 0;
	};
	vector<Frame> pending;
	unordered_set<idx_t> visiting;
	auto append = [&](GroupId input) {
		if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
			return false;
		}
		CheckGroup(input);
		auto canonical = memo.ResolveGroup(input);
		if (!visiting.insert(canonical.index).second) {
			throw InternalException("Cycle in native filter property dependencies");
		}
		const auto properties = memo.GetLogicalPropertiesVersion(input);
		Frame frame {input, canonical, {input.index, properties.group_identity, canonical.index}, {}};
		if (input == canonical) {
			frame.key.push_back(DConstants::INVALID_INDEX);
		} else {
			auto slots = memo.GetGroupSlotMapping(input, canonical);
			frame.key.push_back(slots.size());
			for (auto slot : slots) {
				if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
					return false;
				}
				frame.key.push_back(slot);
			}
		}
		auto expressions = memo.GetLogicalGroupExpressions(canonical);
		frame.key.push_back(expressions.size());
		for (auto expression : expressions) {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
				return false;
			}
			frame.key.push_back(expression.index);
			auto &children = memo.GetChildGroups(expression);
			frame.key.push_back(children.size());
			for (auto child : children) {
				frame.key.push_back(child.index);
				frame.children.push_back(child);
			}
		}
		pending.push_back(std::move(frame));
		return true;
	};
	if (!append(group)) {
		return false;
	}
	while (!pending.empty()) {
		auto &frame = pending.back();
		if (frame.next_child < frame.children.size()) {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
				return false;
			}
			auto child = frame.children[frame.next_child];
			CheckGroup(child);
			auto found = dependency_ids.find(child.index);
			if (found == dependency_ids.end()) {
				if (!append(child)) {
					return false;
				}
				continue;
			}
			frame.key.push_back(found->second);
			frame.next_child++;
			continue;
		}
		auto found = dependency_keys.find(frame.key);
		idx_t id;
		if (found == dependency_keys.end()) {
			id = dependency_keys.size();
			dependency_keys.emplace(std::move(frame.key), id);
		} else {
			id = found->second;
		}
		dependency_ids.emplace(frame.input.index, id);
		visiting.erase(frame.canonical.index);
		pending.pop_back();
	}
	return true;
}

bool NativeFilterProperties::IsRewriteSafe(GroupId group) {
	Refresh();
	return IsRewriteSafe(group, 0);
}

bool NativeFilterProperties::IsRewriteSafe(GroupId group, idx_t depth) {
	if (!budget.TryConsumeWork(SearchWork::GENERATE) || depth >= memo.GetMaximumDepth()) {
		return false;
	}
	group = memo.ResolveGroup(group);
	CheckGroup(group);
	auto found = safe.find(group.index);
	if (found != safe.end()) {
		return found->second;
	}
	if (!visiting.insert(group.index).second) {
		return false;
	}
	struct VisitScope {
		VisitScope(unordered_set<idx_t> &visited_p, idx_t group_p) : visited(visited_p), group(group_p) {
		}
		~VisitScope() {
			visited.erase(group);
		}
		unordered_set<idx_t> &visited;
		idx_t group;
	} scope(visiting, group.index);
	bool result = false;
	for (auto expression : memo.GetLogicalGroupExpressions(group)) {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			result = false;
			break;
		}
		auto &op = memo.GetOperatorSnapshot(expression).GetOperator();
		bool candidate =
		    MemoPattern::CreateFilterRegionPattern().CanMatchRoot(op.type, memo.GetChildGroups(expression).size()) &&
		    !memo.GetPartitionedSource(expression).IsValid() && !op.HasVolatileExpressions() && !op.HasSideEffects();
		LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *value) {
			candidate = candidate && budget.TryConsumeWork(SearchWork::GENERATE) && !(*value)->HasParameter();
		});
		for (auto child : memo.GetChildGroups(expression)) {
			candidate = candidate && IsRewriteSafe(child, depth + 1);
		}
		if (candidate) {
			result = true;
			break;
		}
	}
	if (budget.GetRemainingWork()) {
		safe.emplace(group.index, result);
	}
	return result;
}

optional_ptr<NativeFilterProperties::ExpressionFragment>
NativeFilterProperties::GetExpressionFragment(GroupId group, GroupExpressionId expression) {
	if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
		return nullptr;
	}
	auto &members = fragments[group.index];
	auto found = members.find(expression.index);
	if (found != members.end()) {
		auto &fragment = *found->second;
		if (fragment.memo_version != version) {
			struct Incomplete {};
			bool compatible = true;
			try {
				auto work = [&]() {
					if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
						throw Incomplete();
					}
				};
				auto &children = memo.GetChildGroups(expression);
				auto &expected = memo.GetOperatorSnapshot(expression).GetChildOutputTypes();
				for (idx_t i = 0; i < children.size() && compatible; i++) {
					auto representative = memo.GetRepresentativeExpressionId(children[i]);
					auto owner = memo.GetExpressionGroup(representative);
					auto &types = memo.GetOperatorSnapshot(representative).GetOperator().types;
					vector<idx_t> slots;
					if (children[i] != owner) {
						slots = memo.GetGroupSlotMapping(children[i], owner, work);
					}
					compatible = (children[i] == owner ? types.size() : slots.size()) == expected[i].size();
					for (idx_t column = 0; column < expected[i].size() && compatible; column++) {
						work();
						auto slot = children[i] == owner ? column : slots[column];
						compatible = slot < types.size() && types[slot].EqualsIncludingCollation(expected[i][column]);
					}
				}
			} catch (const Incomplete &) {
				return nullptr;
			}
			if (!compatible) {
				members.erase(found);
			} else {
				fragment.memo_version = version;
				return fragment;
			}
		} else {
			return fragment;
		}
	}
	if (memo.GetChildGroups(expression).size() >= 64) {
		return nullptr;
	}
	MemoBinding binding {group, expression, version, {}};
	for (auto child : memo.GetChildGroups(expression)) {
		binding.children.push_back({child, GroupExpressionId(), version, {}});
	}
	auto copied = NativeRuleFragment::CopyBinding(memo, binding, budget, optimizer.binder);
	if (!copied) {
		return nullptr;
	}
	auto fragment = make_uniq<ExpressionFragment>();
	for (auto binding : copied->GetOutputBindings()) {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			return nullptr;
		}
		fragment->outputs.push_back(binding);
	}
	vector<reference<LogicalOperator>> pending {*copied->GetPlan()};
	while (!pending.empty()) {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			return nullptr;
		}
		auto &op = pending.back().get();
		pending.pop_back();
		auto input = copied->GetInputGroup(op);
		if (input) {
			fragment->inputs.emplace_back(op, *input);
		}
		for (auto &child : op.children) {
			pending.push_back(*child);
		}
	}
	fragment->plan = std::move(copied->GetPlan());
	fragment->memo_version = version;
	auto result = optional_ptr<ExpressionFragment>(*fragment);
	members.emplace(expression.index, std::move(fragment));
	return result;
}

bool NativeFilterProperties::HasAppliedOptionalFilter(GroupId group, const Expression &filter) {
	Refresh();
	if (!ExpressionFilter::IsOptionalExpression(filter) || !FilterCombiner::CanCopyFilter(filter)) {
		return false;
	}
	return FindInputFilter(group, filter, 0, true);
}

bool NativeFilterProperties::IsFilterImplied(GroupId group, const Expression &filter) {
	Refresh();
	if (ExpressionFilter::IsOptionalExpression(filter) || !FilterCombiner::CanCopyFilter(filter)) {
		return false;
	}
	return FindInputFilter(group, filter, 0, false);
}

bool NativeFilterProperties::FindInputFilter(GroupId group, const Expression &filter, idx_t depth, bool hint) {
	if (!budget.TryConsumeWork(SearchWork::GENERATE) || depth >= memo.GetMaximumDepth()) {
		return false;
	}
	auto &bindings = memo.GetOriginalOutputBindings(group);
	auto representative = memo.GetRepresentativeExpressionId(group);
	auto slots = memo.GetGroupSlotMapping(group, memo.GetExpressionGroup(representative));
	auto &types = memo.GetOperatorSnapshot(representative).GetOperator().types;
	for (auto expression : memo.GetLogicalGroupExpressions(group)) {
		auto fragment = GetExpressionFragment(group, expression);
		if (!fragment) {
			if (!budget.GetRemainingWork()) {
				return false;
			}
			continue;
		}
		auto mapped = filter.Copy();
		bool compatible = true;
		ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
		    mapped, [&](BoundColumnRefExpression &column, unique_ptr<Expression> &value) {
			    idx_t slot = 0;
			    while (slot < bindings.size() && bindings[slot] != column.Binding()) {
				    slot++;
			    }
			    if (column.Depth() || slot == bindings.size() || column.GetReturnType() != types[slots[slot]] ||
			        (hint && !column.GetReturnType().EqualsIncludingCollation(types[slots[slot]]))) {
				    compatible = false;
				    return;
			    }
			    value = column.WithBinding(fragment->GetOutputBindings()[slot]);
		    });
		if (!compatible) {
			continue;
		}
		auto &op = *fragment->GetPlan();
		vector<unique_ptr<Expression>> guaranteed;
		if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
			for (auto &value : op.expressions) {
				if (hint && value->Equals(*mapped)) {
					return true;
				}
				if (!hint && !ExpressionFilter::IsOptionalExpression(*value) && FilterCombiner::CanCopyFilter(*value)) {
					guaranteed.push_back(value->Copy());
				}
			}
		} else if (op.type == LogicalOperatorType::LOGICAL_GET) {
			auto &get = op.Cast<LogicalGet>();
			bool found = false;
			get.table_filters.VisitFilters([&](const TableFilter &value, array_ptr<const ProjectionIndex> columns) {
				if (value.filter_type == TableFilterType::EXPRESSION_FILTER) {
					auto actual = value.Cast<ExpressionFilter>().ToExpression(get, columns);
					found = found || (hint && actual->Equals(*mapped));
					if (!hint && !ExpressionFilter::IsOptionalFilter(value) && FilterCombiner::CanCopyFilter(*actual)) {
						guaranteed.push_back(std::move(actual));
					}
				}
			});
			if (found) {
				return true;
			}
		}
		if (!hint && op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			auto &join = op.Cast<LogicalComparisonJoin>();
			if (join.join_type == JoinType::INNER) {
				for (auto &condition : join.conditions) {
					if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
						return false;
					}
					auto predicate = JoinCondition::CreateExpression(condition.Copy());
					if (FilterCombiner::CanCopyFilter(*predicate)) {
						guaranteed.push_back(std::move(predicate));
					}
				}
			}
		}
		if (!hint && !guaranteed.empty() && FilterSetImplies(optimizer.context, guaranteed, *mapped)) {
			return true;
		}
		if (op.type == LogicalOperatorType::LOGICAL_FILTER || op.type == LogicalOperatorType::LOGICAL_PROJECTION) {
			if (op.type == LogicalOperatorType::LOGICAL_PROJECTION) {
				auto &projection = op.Cast<LogicalProjection>();
				ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
				    mapped, [&](BoundColumnRefExpression &column, unique_ptr<Expression> &value) {
					    if (column.Depth() || column.Binding().table_index != projection.table_index) {
						    compatible = false;
						    return;
					    }
					    auto &source = projection.GetExpression(column.Binding());
					    if (source.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
					        column.GetReturnType() != source.GetReturnType() ||
					        (hint && !column.GetReturnType().EqualsIncludingCollation(source.GetReturnType()))) {
						    compatible = false;
						    return;
					    }
					    value = column.WithBinding(source.Cast<BoundColumnRefExpression>().Binding());
				    });
			}
			auto child = fragment->GetInputGroup(*op.children[0]);
			if (compatible && child && FindInputFilter(*child, *mapped, depth + 1, hint)) {
				return true;
			}
		}
	}
	return false;
}

bool NativeFilterProperties::CollectGuaranteedFilters(GroupId group, const BoundColumnRefExpression &column,
                                                      vector<unique_ptr<Expression>> &result) {
	Refresh();
	vector<unique_ptr<Expression>> pending;
	if (!Collect(group, column, pending, 0)) {
		return false;
	}
	for (auto &filter : pending) {
		result.push_back(std::move(filter));
	}
	return true;
}

bool NativeFilterProperties::Collect(GroupId group, const BoundColumnRefExpression &column,
                                     vector<unique_ptr<Expression>> &result, idx_t depth) {
	if (!budget.TryConsumeWork(SearchWork::GENERATE) || depth >= memo.GetMaximumDepth()) {
		return false;
	}
	CheckGroup(group);
	auto &bindings = memo.GetOriginalOutputBindings(group);
	idx_t slot = 0;
	while (slot < bindings.size() && bindings[slot] != column.Binding()) {
		slot++;
	}
	if (slot == bindings.size() || column.Depth()) {
		throw InternalException("Native filter property requested an invalid group column");
	}
	auto representative = memo.GetRepresentativeExpressionId(group);
	auto slots = memo.GetGroupSlotMapping(group, memo.GetExpressionGroup(representative));
	auto &type = memo.GetOperatorSnapshot(representative).GetOperator().types[slots[slot]];
	if (!column.GetReturnType().EqualsIncludingCollation(type)) {
		if (column.GetReturnType() == type) {
			return true;
		}
		throw InternalException("Native filter property requested an incompatible group column type");
	}
	auto cached = guarantees.find(group.index);
	if (cached != guarantees.end()) {
		auto found = cached->second.find(slot);
		if (found != cached->second.end()) {
			for (auto &filter : found->second) {
				if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				result.push_back(filter->Copy());
			}
			return true;
		}
	}
	vector<unique_ptr<Expression>> inferred;
	for (auto expression : memo.GetLogicalGroupExpressions(group)) {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			return false;
		}
		auto fragment = GetExpressionFragment(group, expression);
		if (!fragment) {
			if (!budget.GetRemainingWork()) {
				return false;
			}
			continue;
		}
		auto mapped = column.WithBinding(fragment->GetOutputBindings()[slot]);
		vector<unique_ptr<Expression>> filters;
		bool complete = true;
		FilterPushdown::CollectGuaranteedFilters(
		    *fragment->GetPlan(), mapped->Cast<BoundColumnRefExpression>(), filters,
		    [&](LogicalOperator &op, const BoundColumnRefExpression &key, vector<unique_ptr<Expression>> &values) {
			    if (&op == fragment->GetPlan().get()) {
				    return false;
			    }
			    auto input = fragment->GetInputGroup(op);
			    if (!input) {
				    return false;
			    }
			    complete = Collect(*input, key, values, depth + 1) && complete;
			    return true;
		    });
		if (!complete) {
			return false;
		}
		for (auto &filter : filters) {
			auto value = ExpressionIterator::ReplaceExpression(*filter, *mapped, column);
			bool duplicate = false;
			for (auto &existing : inferred) {
				if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				duplicate = duplicate || existing->Equals(*value);
			}
			if (!duplicate) {
				inferred.push_back(std::move(value));
			}
		}
	}
	if (memo.GetVersion() != version) {
		throw InternalException("Memo changed during native filter property derivation");
	}
	if (!budget.GetRemainingWork()) {
		return false;
	}
	vector<unique_ptr<Expression>> saved;
	for (auto &value : inferred) {
		saved.push_back(value->Copy());
		result.push_back(std::move(value));
	}
	guarantees[group.index].emplace(slot, std::move(saved));
	return true;
}

} // namespace duckdb
