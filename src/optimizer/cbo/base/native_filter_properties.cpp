#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/list.hpp"
#include "duckdb/optimizer/cbo/base/native_filter_properties.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_adapter.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/optimizer/filter_implication.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/shared_expression_equality.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

namespace duckdb {

struct NativeFilterProperties::DependencyBuild {
	struct Frame {
		GroupId input;
		GroupId canonical;
		vector<idx_t> key;
		optional<MemoSlotMapping> slots;
		idx_t next_slot = 0;
		idx_t position = 0;
		optional<GroupExpressionId> expression;
		idx_t next_child = 0;
		bool child_read = false;
	};
	Memo::SlotMappingProgress mapping;
	vector<Frame> pending;
	unordered_set<idx_t> visiting;
};

struct NativeFilterProperties::SafetyBuild {
	struct Frame {
		GroupId group;
		optional<GroupExpressionId> expression;
		idx_t position = 0;
		idx_t child = 0;
		idx_t literal_row = 0;
		bool local_safe = false;
		bool complete = true;

		void RejectExpression() {
			expression.reset();
			child = 0;
			literal_row = 0;
			local_safe = false;
		}
	};
	vector<Frame> pending;
	unordered_set<idx_t> visiting;

	void Enter(GroupId group) {
		visiting.insert(group.index);
		pending.push_back({group, nullopt});
	}
};

struct NativeFilterProperties::FilterSearch {
	struct Frame {
		explicit Frame(GroupId group_p, unique_ptr<Expression> predicate_p = nullptr)
		    : group(group_p), predicate(std::move(predicate_p)) {
		}

		GroupId group;
		unique_ptr<Expression> predicate;
		bool entered = false;
		idx_t position = 0;
		optional<GroupExpressionId> expression;
		idx_t condition = 0;
		vector<unique_ptr<Expression>> conditions;

		void Advance() {
			expression.reset();
			condition = 0;
			conditions.clear();
		}
	};
	Memo::SlotMappingProgress mapping;
	bool hint = false;
	vector<Frame> pending;
};

struct NativeFilterProperties::GuaranteeBuild {
	using Filters = vector<unique_ptr<Expression>>;
	struct Frame {
		Frame(GroupId group_p, unique_ptr<Expression> column_p) : group(group_p), column(std::move(column_p)) {
		}
		GroupId group;
		unique_ptr<Expression> column;
		bool charged = false;
		optional_idx slot;
		bool cached = false;
		idx_t position = 0;
		optional<GroupExpressionId> expression;
		bool handle_charged = false;
		vector<Filters> inputs;
		optional<Filters> filters;
		idx_t next = 0;
		idx_t compared = 0;
		Filters inferred;
	};
	explicit GuaranteeBuild(GroupId group) : root(group, nullptr) {
	}

	Frame root;
	// Native callbacks borrow their parent's frame while collecting a new input.
	list<Frame> pending;
	Memo::SlotMappingProgress mapping;

	Frame &Current() {
		return pending.empty() ? root : pending.back();
	}

	void FinishInput() {
		auto filters = std::move(pending.back().inferred);
		pending.pop_back();
		Current().inputs.push_back(std::move(filters));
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
	handles.erase(group.index);
	dependency_ids.erase(group.index);
	dependency_builds.erase(group.index);
	safe.erase(group.index);
	safety_builds.erase(group.index);
	filter_searches.erase(group.index);
	guarantees.erase(group.index);
	guarantee_builds.erase(group.index);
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
		DependencyBuild::Frame frame {input,
		                              canonical,
		                              {input.index, properties.group_identity, canonical.index,
		                               memo.GetLogicalMembersVersion(canonical).group_identity},
		                              nullopt,
		                              0,
		                              0,
		                              nullopt};
		pending.push_back(std::move(frame));
		return true;
	};
	if (pending.empty() && !append(group)) {
		return false;
	}
	while (!pending.empty()) {
		auto &frame = pending.back();
		if (!frame.slots) {
			frame.slots =
			    memo.TryGetSlotMapping(frame.input, frame.canonical, build.mapping, budget, SearchWork::CONTEXT);
			if (!frame.slots) {
				return false;
			}
			frame.key.push_back(frame.slots->IsIdentity() ? DConstants::INVALID_INDEX : frame.slots->GetColumnCount());
		}
		if (!frame.slots->IsIdentity()) {
			for (; frame.next_slot < frame.slots->GetColumnCount(); frame.next_slot++) {
				if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
					return false;
				}
				frame.key.push_back(frame.slots->GetTarget(frame.next_slot));
			}
		}
		if (!frame.expression) {
			frame.expression =
			    memo.NextLogicalGroupExpression(frame.canonical, frame.position, budget, SearchWork::CONTEXT);
			if (budget.IsExhausted()) {
				return false;
			}
			if (frame.expression) {
				// The arity delimits each member's ordered child and dependency pairs.
				frame.key.push_back(frame.expression->index);
				frame.key.push_back(memo.GetLogicalExpressionIdentity(*frame.expression));
				frame.key.push_back(memo.GetChildGroups(*frame.expression).size());
			}
		}
		if (frame.expression) {
			const auto &children = memo.GetChildGroups(*frame.expression);
			if (frame.next_child == children.size()) {
				frame.expression.reset();
				frame.next_child = 0;
				continue;
			}
			if (!frame.child_read && !budget.TryConsumeWork(SearchWork::CONTEXT)) {
				return false;
			}
			auto child = children[frame.next_child];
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
			frame.key.push_back(child.index);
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
		scratch.Enter(group);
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
		if (!frame.expression) {
			frame.expression =
			    memo.NextLogicalGroupExpression(frame.group, frame.position, budget, SearchWork::GENERATE);
			if (budget.IsExhausted()) {
				return nullopt;
			}
		}
		const bool candidate = frame.expression.has_value();
		if (candidate) {
			auto expression = *frame.expression;
			const auto &children = memo.GetChildGroups(expression);
			if (!frame.local_safe) {
				const auto &snapshot = memo.GetOperatorSnapshot(expression);
				const auto &op = snapshot.GetOperator();
				const bool reader = op.type == LogicalOperatorType::LOGICAL_CTE_REF && children.empty() &&
				                    !op.Cast<LogicalCTERef>().correlated_columns &&
				                    !memo.GetAuxiliarySource(expression).IsValid();
				// The IN rewriter preserves literals as a VALUES build behind an opaque group.
				bool literals =
				    op.type == LogicalOperatorType::LOGICAL_EXPRESSION_GET && children.size() == 1 &&
				    memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(children[0])).GetOperator().type ==
				        LogicalOperatorType::LOGICAL_DUMMY_SCAN;
				if (literals) {
					const auto &rows = op.Cast<LogicalExpressionGet>().expressions;
					for (; frame.literal_row < rows.size(); frame.literal_row++) {
						if (!step()) {
							return nullopt;
						}
						const auto &row = rows[frame.literal_row];
						if (row.size() != 1 || row.front()->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
							literals = false;
							break;
						}
					}
				}
				if ((!reader && !literals && !pattern.CanMatchRoot(op.type, children.size())) ||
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
					build.Enter(child);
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

optional_ptr<const MemoOutputLayout> NativeFilterProperties::GetOutputLayout(GroupId group,
                                                                             Memo::SlotMappingProgress &progress) {
	auto &entry = handles[group.index];
	// The layout borrows Memo storage. Reacquire it even if an unrelated revision preserved the group facts.
	if (!entry.layout || entry.layout_revision != memo.GetRevision()) {
		struct Incomplete {};
		auto step = [&]() {
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				throw Incomplete();
			}
		};
		try {
			entry.layout = memo.GetOutputLayout(group, step, progress);
		} catch (const Incomplete &) {
			return nullptr;
		}
		entry.layout_revision = memo.GetRevision();
	}
	return *entry.layout;
}

optional_ptr<MemoExpressionHandle>
NativeFilterProperties::GetExpressionHandle(GroupId group, GroupExpressionId expression, optional_ptr<bool> charged) {
	if (charged && !*charged) {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			return nullptr;
		}
		*charged = true;
	}
	CheckGroup(group);
	auto &entry = handles[group.index].expressions[expression.index];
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
		if (!frame.entered) {
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				return nullopt;
			}
			if (pending.size() > memo.GetMaximumDepth()) {
				pending.pop_back();
				continue;
			}
			frame.entered = true;
		}
		if (!frame.expression) {
			frame.expression = memo.NextLogicalGroupExpression(group, frame.position, budget, SearchWork::GENERATE);
			if (budget.IsExhausted()) {
				return nullopt;
			}
			if (!frame.expression) {
				pending.pop_back();
				continue;
			}
		}
		auto handle = GetExpressionHandle(group, *frame.expression);
		if (!handle) {
			return nullopt;
		}
		auto layout = GetOutputLayout(group, search.mapping);
		if (!layout) {
			return nullopt;
		}
		auto &bindings = memo.GetOriginalOutputBindings(group);
		auto mapped = frame.predicate ? frame.predicate->Copy() : filter.Copy();
		bool compatible = true;
		ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
		    mapped, [&](BoundColumnRefExpression &column, unique_ptr<Expression> &value) {
			    if (!compatible) {
				    return;
			    }
			    auto match = handles.at(group.index).outputs.Find(bindings, column.Binding(), budget);
			    if (column.Depth() || !match.IsValid()) {
				    compatible = false;
				    return;
			    }
			    auto slot = match.GetIndex();
			    const auto &type = layout->GetType(slot);
			    if (column.GetReturnType() != type ||
			        (hint && !column.GetReturnType().EqualsIncludingCollation(type))) {
				    compatible = false;
				    return;
			    }
			    value = column.WithBinding(handle->GetOutputBindings()[slot]);
		    });
		if (budget.IsExhausted()) {
			return nullopt;
		}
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
	CheckGroup(group);
	unique_ptr<GuaranteeBuild> saved;
	auto requests = guarantee_builds.find(group.index);
	if (requests != guarantee_builds.end()) {
		auto found = requests->second.find(column.Binding());
		if (found != requests->second.end() &&
		    SharedExpressionEquality {nullptr}(*found->second->root.column, column)) {
			saved = std::move(found->second);
			requests->second.erase(found);
			if (requests->second.empty()) {
				guarantee_builds.erase(requests);
			}
		}
	}
	GuaranteeBuild local(group);
	auto &build = saved ? *saved : local;
	if (saved) {
		budget.CheckInterrupt();
	}
	auto suspend = [&]() {
		if (!saved) {
			// Only a suspended request outlives the caller's column.
			local.root.column = column.Copy();
			saved = make_uniq<GuaranteeBuild>(std::move(local));
		}
		guarantee_builds[group.index][column.Binding()] = std::move(saved);
	};
	try {
		// Finish the interrupted input before re-entering the native collector on its parent.
		while (true) {
			if (!Collect(build, column)) {
				if (budget.IsExhausted() && budget.HasLocalLimit()) {
					suspend();
				}
				return false;
			}
			if (build.pending.empty()) {
				break;
			}
			build.FinishInput();
		}
	} catch (const SearchBudget::WorkLimitReached &) {
		suspend();
		throw;
	}
	for (auto &filter : build.root.inferred) {
		result.push_back(std::move(filter));
	}
	return true;
}

bool NativeFilterProperties::Collect(GuaranteeBuild &build, const BoundColumnRefExpression &root_column) {
	auto &frame = build.Current();
	auto group = frame.group;
	const auto &column = frame.column ? frame.column->Cast<BoundColumnRefExpression>() : root_column;
	auto step = [&]() {
		return budget.TryConsumeWork(SearchWork::GENERATE);
	};
	if (!frame.slot.IsValid()) {
		if (!frame.charged) {
			if (!step() || build.pending.size() >= memo.GetMaximumDepth()) {
				return false;
			}
			frame.charged = true;
		}
		CheckGroup(group);
		auto &bindings = memo.GetOriginalOutputBindings(group);
		auto match = handles[group.index].outputs.Find(bindings, column.Binding(), budget);
		if (budget.IsExhausted()) {
			return false;
		}
		if (!match.IsValid() || column.Depth()) {
			throw InternalException("Native filter property requested an invalid group column");
		}
		auto slot = match.GetIndex();
		auto layout = GetOutputLayout(group, build.mapping);
		if (!layout) {
			return false;
		}
		const auto &type = layout->GetType(slot);
		if (!column.GetReturnType().EqualsIncludingCollation(type)) {
			if (column.GetReturnType() == type) {
				return true;
			}
			throw InternalException("Native filter property requested an incompatible group column type");
		}
		frame.slot = slot;
		auto cached = guarantees.find(group.index);
		frame.cached = cached != guarantees.end() && cached->second.count(slot);
	}
	const auto slot = frame.slot.GetIndex();
	if (frame.cached) {
		const auto &filters = guarantees.at(group.index).at(slot);
		while (frame.inferred.size() < filters.size()) {
			if (!step()) {
				return false;
			}
			frame.inferred.push_back(filters[frame.inferred.size()]->Copy());
		}
		return true;
	}
	while (true) {
		if (!frame.expression) {
			frame.expression = memo.NextLogicalGroupExpression(group, frame.position, budget, SearchWork::GENERATE);
			if (budget.IsExhausted()) {
				return false;
			}
			if (!frame.expression) {
				break;
			}
		}
		if (!frame.filters) {
			auto handle = GetExpressionHandle(group, *frame.expression, frame.handle_charged);
			if (!handle) {
				return false;
			}
			auto mapped = column.WithBinding(handle->GetOutputBindings()[slot]);
			GuaranteeBuild::Filters filters;
			bool complete = true;
			idx_t input_index = 0;
			FilterPushdown::CollectGuaranteedFilters(
			    handle->GetOperator(), handle->GetChildBindings().size(),
			    [&](idx_t child, const ColumnBinding &binding) {
				    if (!complete) {
					    return false;
				    }
				    const auto present = handle->HasChildBinding(child, binding);
				    complete = !budget.IsExhausted();
				    return present;
			    },
			    [&](idx_t child, const BoundColumnRefExpression &key, vector<unique_ptr<Expression>> &values) {
				    if (!complete) {
					    return;
				    }
				    auto input = handle->MapChildColumn(child, key, false);
				    if (!input) {
					    complete = false;
					    return;
				    }
				    // Frozen operators issue input requests in the same order on retry.
				    if (input_index == frame.inputs.size()) {
					    build.pending.emplace_back(handle->GetChildGroup(child), input->Copy());
					    if (!Collect(build, root_column)) {
						    complete = false;
						    return;
					    }
					    build.FinishInput();
				    }
				    for (auto &value : frame.inputs[input_index++]) {
					    values.push_back(ExpressionIterator::ReplaceExpression(*value, *input, key));
				    }
			    },
			    mapped->Cast<BoundColumnRefExpression>(), filters);
			if (!complete) {
				return false;
			}
			frame.inputs.clear();
			for (auto &filter : filters) {
				filter = ExpressionIterator::ReplaceExpression(*filter, *mapped, column);
			}
			frame.filters = std::move(filters);
		}
		for (; frame.next < frame.filters->size(); frame.next++) {
			auto &value = (*frame.filters)[frame.next];
			for (; frame.compared < frame.inferred.size(); frame.compared++) {
				if (!step()) {
					return false;
				}
				if (frame.inferred[frame.compared]->Equals(*value)) {
					break;
				}
			}
			if (frame.compared == frame.inferred.size()) {
				frame.inferred.push_back(std::move(value));
			}
			frame.compared = 0;
		}
		frame.filters.reset();
		frame.next = 0;
		frame.expression.reset();
		frame.handle_charged = false;
	}
	if (memo.GetVersion() != version) {
		throw InternalException("Memo changed during native filter property derivation");
	}
	GuaranteeBuild::Filters cached;
	for (auto &value : frame.inferred) {
		cached.push_back(value->Copy());
	}
	guarantees[group.index].emplace(slot, std::move(cached));
	return true;
}

} // namespace duckdb
