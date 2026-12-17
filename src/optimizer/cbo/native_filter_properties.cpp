#include "duckdb/common/types/hash.hpp"
#include "duckdb/optimizer/cbo/native_filter_properties.hpp"
#include "duckdb/optimizer/cbo/native_rule_adapter.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/optimizer/filter_implication.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/shared_expression_equality.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

namespace duckdb {

struct NativeFilterProperties::DependencyBuild {
	struct Frame {
		GroupId input;
		GroupId canonical;
		vector<idx_t> key;
		vector<idx_t> slots;
		optional<vector<GroupExpressionId>> expressions;
		vector<GroupId> children;
		idx_t next_slot = 0;
		idx_t next_expression = 0;
		idx_t next_child = 0;
		bool child_read = false;
	};
	vector<Frame> pending;
	unordered_set<idx_t> visiting;
};

struct NativeFilterProperties::SafetyBuild {
	struct Frame {
		GroupId group;
		vector<GroupExpressionId> expressions;
		idx_t next = 0;
		idx_t child = 0;
		bool charged = false;
		bool local_safe = false;
		bool complete = true;

		void RejectExpression() {
			next++;
			child = 0;
			charged = false;
			local_safe = false;
		}
	};
	vector<Frame> pending;
	unordered_set<idx_t> visiting;

	void Enter(const Memo &memo, GroupId group) {
		visiting.insert(group.index);
		pending.push_back({group, memo.GetLogicalGroupExpressions(group)});
	}
};

struct NativeFilterProperties::FilterSearch {
	struct Frame {
		explicit Frame(GroupId group_p, unique_ptr<Expression> predicate_p = nullptr)
		    : group(group_p), predicate(std::move(predicate_p)) {
		}

		GroupId group;
		unique_ptr<Expression> predicate;
		optional<vector<GroupExpressionId>> members;
		idx_t member = 0;
		bool charged = false;
		idx_t condition = 0;
		vector<unique_ptr<Expression>> conditions;

		void Advance() {
			member++;
			charged = false;
			condition = 0;
			conditions.clear();
		}
	};
	bool hint = false;
	vector<Frame> pending;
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
	handles.erase(group.index);
	dependency_ids.erase(group.index);
	dependency_builds.erase(group.index);
	safe.erase(group.index);
	safety_builds.erase(group.index);
	filter_searches.erase(group.index);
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
	unique_ptr<DependencyBuild> saved;
	auto pending = dependency_builds.find(group.index);
	if (pending != dependency_builds.end()) {
		saved = std::move(pending->second);
		dependency_builds.erase(pending);
	}
	if (saved) {
		budget.CheckInterrupt();
	} else if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
		return false;
	}
	auto found = dependency_ids.find(group.index);
	if (found == dependency_ids.end()) {
		DependencyBuild scratch;
		auto &build = saved ? *saved : scratch;
		if (!BuildDependencyKey(group, build)) {
			if (budget.HasLocalLimit()) {
				if (!saved) {
					saved = make_uniq<DependencyBuild>(std::move(scratch));
				}
				dependency_builds.emplace(group.index, std::move(saved));
			}
			return false;
		}
		found = dependency_ids.find(group.index);
	}
	key.insert(key.end(), {group.index, found->second});
	return true;
}

bool NativeFilterProperties::BuildDependencyKey(GroupId group, DependencyBuild &build) {
	auto &pending = build.pending;
	auto append = [&](GroupId input) {
		if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
			return false;
		}
		CheckGroup(input);
		auto canonical = memo.ResolveGroup(input);
		if (!build.visiting.insert(canonical.index).second) {
			throw InternalException("Cycle in native filter property dependencies");
		}
		const auto properties = memo.GetLogicalPropertiesVersion(input);
		DependencyBuild::Frame frame {input, canonical, {input.index, properties.group_identity, canonical.index},
		                              {},    nullopt,   {}};
		if (input == canonical) {
			frame.key.push_back(DConstants::INVALID_INDEX);
		} else {
			frame.slots = memo.GetGroupSlotMapping(input, canonical);
			frame.key.push_back(frame.slots.size());
		}
		pending.push_back(std::move(frame));
		return true;
	};
	if (pending.empty() && !append(group)) {
		return false;
	}
	while (!pending.empty()) {
		auto &frame = pending.back();
		for (; frame.next_slot < frame.slots.size(); frame.next_slot++) {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
				return false;
			}
			frame.key.push_back(frame.slots[frame.next_slot]);
		}
		if (!frame.expressions) {
			frame.expressions = memo.GetLogicalGroupExpressions(frame.canonical);
			frame.key.push_back(frame.expressions->size());
		}
		for (; frame.next_expression < frame.expressions->size(); frame.next_expression++) {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
				return false;
			}
			auto expression = (*frame.expressions)[frame.next_expression];
			frame.key.push_back(expression.index);
			auto &children = memo.GetChildGroups(expression);
			frame.key.push_back(children.size());
			for (auto child : children) {
				frame.key.push_back(child.index);
				frame.children.push_back(child);
			}
		}
		if (frame.next_child < frame.children.size()) {
			if (!frame.child_read && !budget.TryConsumeWork(SearchWork::CONTEXT)) {
				return false;
			}
			auto child = frame.children[frame.next_child];
			CheckGroup(child);
			auto found = dependency_ids.find(child.index);
			if (found == dependency_ids.end()) {
				frame.child_read = true;
				const auto parent = pending.size() - 1;
				if (!append(child)) {
					return false;
				}
				pending[parent].child_read = false;
				continue;
			}
			frame.key.push_back(found->second);
			frame.next_child++;
			frame.child_read = false;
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
		build.visiting.erase(frame.canonical.index);
		pending.pop_back();
	}
	return true;
}

bool NativeFilterProperties::IsRewriteSafe(GroupId group) {
	Refresh();
	group = memo.ResolveGroup(group);
	CheckGroup(group);
	SafetyBuild scratch;
	unique_ptr<SafetyBuild> saved;
	auto pending = safety_builds.find(group.index);
	if (pending != safety_builds.end()) {
		saved = std::move(pending->second);
		safety_builds.erase(pending);
	} else {
		if (!budget.TryConsumeWork(SearchWork::GENERATE) || !memo.GetMaximumDepth()) {
			return false;
		}
		auto found = safe.find(group.index);
		if (found != safe.end()) {
			return found->second;
		}
		scratch.Enter(memo, group);
	}
	auto suspend = [&]() {
		if (!saved) {
			saved = make_uniq<SafetyBuild>(std::move(scratch));
		}
		safety_builds.emplace(group.index, std::move(saved));
	};
	try {
		auto result = BuildRewriteSafety(saved ? *saved : scratch);
		if (result) {
			return *result;
		}
		if (budget.HasLocalLimit()) {
			suspend();
		}
		return false;
	} catch (const SearchBudget::WorkLimitReached &) {
		suspend();
		throw;
	}
}

optional<bool> NativeFilterProperties::BuildRewriteSafety(SafetyBuild &build) {
	auto &pending = build.pending;
	const auto pattern = MemoPattern::CreateFilterRegionPattern();
	auto step = [&]() {
		return budget.TryConsumeWork(SearchWork::GENERATE);
	};
	while (true) {
		auto &frame = pending.back();
		const bool candidate = frame.next < frame.expressions.size();
		if (candidate) {
			if (!frame.charged) {
				if (!step()) {
					return nullopt;
				}
				frame.charged = true;
			}
			auto expression = frame.expressions[frame.next];
			const auto &children = memo.GetChildGroups(expression);
			if (!frame.local_safe) {
				const auto &snapshot = memo.GetOperatorSnapshot(expression);
				if (!pattern.CanMatchRoot(snapshot.GetOperator().type, children.size()) ||
				    memo.GetPartitionedSource(expression).IsValid() || !snapshot.IsLocalRewriteSafe(step)) {
					if (budget.IsExhausted()) {
						return nullopt;
					}
					frame.RejectExpression();
					continue;
				}
				frame.local_safe = true;
			}
			if (frame.child < children.size()) {
				if (!step()) {
					return nullopt;
				}
				auto child = memo.ResolveGroup(children[frame.child]);
				if (pending.size() >= memo.GetMaximumDepth() || build.visiting.count(child.index)) {
					frame.complete = false;
					frame.RejectExpression();
					continue;
				}
				CheckGroup(child);
				auto known = safe.find(child.index);
				if (known == safe.end()) {
					build.Enter(memo, child);
				} else if (known->second) {
					frame.child++;
				} else {
					frame.RejectExpression();
				}
				continue;
			}
		}
		// One complete expression proves safety. A negative verdict needs every alternative.
		const bool proven = candidate || frame.complete;
		if (proven) {
			safe.emplace(frame.group.index, candidate);
			safety_builds.erase(frame.group.index);
		}
		build.visiting.erase(frame.group.index);
		pending.pop_back();
		if (pending.empty()) {
			return candidate;
		}
		if (candidate) {
			pending.back().child++;
		} else {
			pending.back().complete = pending.back().complete && proven;
			pending.back().RejectExpression();
		}
	}
}

optional_ptr<MemoExpressionHandle>
NativeFilterProperties::GetExpressionHandle(GroupId group, GroupExpressionId expression, optional_ptr<bool> charged) {
	if (!charged || !*charged) {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			return nullptr;
		}
		if (charged) {
			*charged = true;
		}
	}
	CheckGroup(group);
	auto &entry = handles[group.index][expression.index];
	if (!entry.handle) {
		if (!entry.progress) {
			entry.progress = make_uniq<MemoExpressionHandle::InputProgress>();
		}
		auto handle = MemoExpressionHandle::Attach(memo, group, expression, budget, *entry.progress);
		if (!handle) {
			return nullptr;
		}
		entry.handle = make_uniq<MemoExpressionHandle>(std::move(*handle));
		entry.progress.reset();
	}
	return *entry.handle;
}

bool NativeFilterProperties::HasAppliedOptionalFilter(GroupId group, const Expression &filter) {
	Refresh();
	if (!ExpressionFilter::IsOptionalExpression(filter) || !FilterCombiner::CanCopyFilter(filter)) {
		return false;
	}
	return FindInputFilter(group, filter, true);
}

bool NativeFilterProperties::IsFilterImplied(GroupId group, const Expression &filter) {
	Refresh();
	if (ExpressionFilter::IsOptionalExpression(filter) || !FilterCombiner::CanCopyFilter(filter)) {
		return false;
	}
	return FindInputFilter(group, filter, false);
}

bool NativeFilterProperties::FindInputFilter(GroupId group, const Expression &filter, bool hint) {
	CheckGroup(group);
	FilterSearch scratch;
	unique_ptr<FilterSearch> saved;
	auto found = filter_searches.find(group.index);
	if (found != filter_searches.end()) {
		auto &requests = found->second;
		for (auto it = requests.begin(); it != requests.end(); ++it) {
			if ((*it)->hint == hint && SharedExpressionEquality {nullptr}(*(*it)->pending.front().predicate, filter)) {
				saved = std::move(*it);
				requests.erase(it);
				break;
			}
		}
		if (requests.empty()) {
			filter_searches.erase(found);
		}
	}
	if (!saved) {
		scratch.hint = hint;
		scratch.pending.emplace_back(group);
	} else {
		budget.CheckInterrupt();
	}
	auto suspend = [&]() {
		if (!saved) {
			scratch.pending.front().predicate = filter.Copy();
			saved = make_uniq<FilterSearch>(std::move(scratch));
		}
		filter_searches[group.index].push_back(std::move(saved));
	};
	try {
		auto result = ResumeInputFilter(saved ? *saved : scratch, filter);
		if (result) {
			return *result;
		}
		if (budget.HasLocalLimit()) {
			suspend();
		}
		return false;
	} catch (const SearchBudget::WorkLimitReached &) {
		suspend();
		throw;
	}
}

optional<bool> NativeFilterProperties::ResumeInputFilter(FilterSearch &search, const Expression &filter) {
	auto &pending = search.pending;
	const auto hint = search.hint;
	while (!pending.empty()) {
		auto &frame = pending.back();
		auto group = frame.group;
		if (!frame.members) {
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				return nullopt;
			}
			if (pending.size() > memo.GetMaximumDepth()) {
				pending.pop_back();
				continue;
			}
			frame.members = memo.GetLogicalGroupExpressions(group);
		}
		if (frame.member == frame.members->size()) {
			pending.pop_back();
			continue;
		}
		auto handle = GetExpressionHandle(group, (*frame.members)[frame.member], frame.charged);
		if (!handle) {
			return nullopt;
		}
		auto &bindings = memo.GetOriginalOutputBindings(group);
		auto representative = memo.GetRepresentativeExpressionId(group);
		auto slots = memo.GetSlotMapping(group, memo.GetExpressionGroup(representative), {});
		auto &types = memo.GetOperatorSnapshot(representative).GetOperator().types;
		auto mapped = frame.predicate ? frame.predicate->Copy() : filter.Copy();
		bool compatible = true;
		ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
		    mapped, [&](BoundColumnRefExpression &column, unique_ptr<Expression> &value) {
			    idx_t slot = 0;
			    while (slot < bindings.size() && bindings[slot] != column.Binding()) {
				    slot++;
			    }
			    if (column.Depth() || slot == bindings.size() ||
			        column.GetReturnType() != types[slots.GetTarget(slot)] ||
			        (hint && !column.GetReturnType().EqualsIncludingCollation(types[slots.GetTarget(slot)]))) {
				    compatible = false;
				    return;
			    }
			    value = column.WithBinding(handle->GetOutputBindings()[slot]);
		    });
		if (!compatible) {
			frame.Advance();
			continue;
		}
		auto &op = handle->GetOperator();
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
				for (; frame.condition < join.conditions.size(); frame.condition++) {
					if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
						return nullopt;
					}
					auto predicate = JoinCondition::CreateExpression(join.conditions[frame.condition].Copy());
					if (FilterCombiner::CanCopyFilter(*predicate)) {
						frame.conditions.push_back(std::move(predicate));
					}
				}
				guaranteed = std::move(frame.conditions);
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
			ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
			    mapped, [&](BoundColumnRefExpression &column, unique_ptr<Expression> &value) {
				    auto input = handle->MapChildColumn(0, column, hint);
				    if (!input) {
					    compatible = false;
				    } else {
					    value = std::move(input);
				    }
			    });
			if (budget.IsExhausted()) {
				return nullopt;
			}
			if (compatible) {
				frame.Advance();
				pending.emplace_back(handle->GetChildGroup(0), std::move(mapped));
				continue;
			}
		}
		frame.Advance();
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
		auto handle = GetExpressionHandle(group, expression);
		if (!handle) {
			if (!budget.GetRemainingWork()) {
				return false;
			}
			continue;
		}
		auto mapped = column.WithBinding(handle->GetOutputBindings()[slot]);
		vector<unique_ptr<Expression>> filters;
		bool complete = true;
		auto &children = handle->GetChildBindings();
		FilterPushdown::CollectGuaranteedFilters(
		    handle->GetOperator(), children.size(),
		    [&](idx_t child, const ColumnBinding &binding) {
			    const auto present = handle->HasChildBinding(child, binding);
			    complete = complete && !budget.IsExhausted();
			    return present;
		    },
		    [&](idx_t child, const BoundColumnRefExpression &key, vector<unique_ptr<Expression>> &values) {
			    auto input = handle->MapChildColumn(child, key, false);
			    if (!input) {
				    complete = false;
				    return;
			    }
			    vector<unique_ptr<Expression>> supplied;
			    complete = Collect(handle->GetChildGroup(child), input->Cast<BoundColumnRefExpression>(), supplied,
			                       depth + 1) &&
			               complete;
			    for (auto &value : supplied) {
				    values.push_back(ExpressionIterator::ReplaceExpression(*value, *input, key));
			    }
		    },
		    mapped->Cast<BoundColumnRefExpression>(), filters);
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
