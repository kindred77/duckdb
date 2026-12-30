#include "input_requirements.hpp"

#include "../base/source_properties.hpp"
namespace duckdb {
namespace cbo {

MemoSlotMapping InputRequirements::Slots(GroupId from, GroupId to, NativeCandidateWork &work,
                                         optional_ptr<Memo::SlotMappingProgress> progress) const {
	return query.memo.GetSlotMapping(
	    from, to, [&]() { work.Step(); }, progress);
}

void InputRequirements::AppendColumns(GroupId group, NativeCandidateWork &work, vector<PropertyColumn> &result,
                                      optional_ptr<const MemoSlotMapping> slots) const {
	auto layout = query.memo.GetOutputLayout(group, [&]() { work.Step(); });
	result.reserve(layout.GetColumnCount());
	while (result.size() < layout.GetColumnCount()) {
		work.Step();
		auto slot = result.size();
		result.push_back({slot, layout.GetType(slots ? slots->GetTarget(slot) : slot)});
	}
}

vector<PropertyColumn> InputRequirements::Columns(GroupId group, NativeCandidateWork &work) const {
	vector<PropertyColumn> result;
	AppendColumns(group, work, result);
	return result;
}

class MappedStatistics final : public StatisticsDemand {
public:
	MappedStatistics(SearchSnapshot &query, SearchSnapshot::MemoVersion version, MemoOutputLayout layout,
	                 shared_ptr<const NativeChildStatisticsColumns> dependencies,
	                 optional<MemoSlotMapping> output_slots, idx_t children, GroupExpressionId expression)
	    : query(query), version(std::move(version)), layout(std::move(layout)), dependencies(std::move(dependencies)),
	      output_slots(std::move(output_slots)), children(children), expression(expression) {
	}
	void Apply(idx_t child, const OptimizationContextKey &parent, ChildOptimizationRequest &result) const override {
		if (version != query.GetMemoVersion() || child >= children) {
			throw InternalException("Stale or invalid native statistics child request");
		}
		const bool inherited = !result.inputs;
		if (inherited) {
			result.inputs = OptimizationInputs {
			    {}, parent.inputs.outer_statistics, parent.inputs.cte_statistics, parent.inputs.cte_plans};
		}
		auto &inputs = *result.inputs;
		// Only inherited bindings can be narrowed. A producer request owns its explicit scope.
		if (dependencies && inherited && !inputs.cte_plans.empty() &&
		    inputs.cte_plans.size() == inputs.cte_statistics.size()) {
			auto reader = query.statistics.GetSingleCTEReader(query.memo.GetChildGroups(expression).at(child));
			if (reader) {
				auto discard = [&](const auto &entry) {
					return entry.cte != *reader;
				};
				auto &plans = inputs.cte_plans;
				auto &stats = inputs.cte_statistics;
				plans.erase(std::remove_if(plans.begin(), plans.end(), discard), plans.end());
				stats.erase(std::remove_if(stats.begin(), stats.end(), discard), stats.end());
			}
		}
		auto &columns = inputs.relational.statistics_columns;
		if (dependencies) {
			const auto &local = dependencies->local[child];
			columns.insert(columns.end(), local.begin(), local.end());
		}
		for (auto &needed : parent.inputs.relational.statistics_columns) {
			if (needed.slot >= layout.GetColumnCount() ||
			    !needed.type.EqualsIncludingCollation(layout.GetType(needed.slot))) {
				throw InvalidInputException("Native statistics request changes an output slot or type");
			}
			if (dependencies) {
				const auto slot = output_slots ? output_slots->GetTarget(needed.slot) : needed.slot;
				for (auto &dependency : dependencies->forwarded[slot]) {
					if (dependency.first == child) {
						columns.push_back(dependency.second);
					}
				}
			} else {
				columns.push_back(needed);
			}
		}
		if (!dependencies) {
			for (auto &key : parent.required.order.keys) {
				columns.push_back({key.slot, layout.GetType(key.slot)});
			}
		}
		std::sort(columns.begin(), columns.end(),
		          [](const PropertyColumn &a, const PropertyColumn &b) { return a.slot < b.slot; });
		columns.erase(std::unique(columns.begin(), columns.end()), columns.end());
	}

private:
	SearchSnapshot &query;
	SearchSnapshot::MemoVersion version;
	MemoOutputLayout layout;
	shared_ptr<const NativeChildStatisticsColumns> dependencies;
	optional<MemoSlotMapping> output_slots;
	idx_t children;
	GroupExpressionId expression;
};
void InputRequirements::PrepareStatisticsRequests(SearchCandidate &candidate, NativeCandidateWork &work,
                                                  optional_ptr<Memo::SlotMappingProgress> progress) {
	if (candidate.children.empty()) {
		return;
	}
	const auto version = query.GetMemoVersion();
	const auto owner = query.memo.GetExpressionGroup(candidate.expression);
	const auto canonical = query.memo.ResolveGroup(owner);
	auto layout = query.memo.GetOutputLayout(canonical, [&]() { work.Step(); });
	shared_ptr<const NativeChildStatisticsColumns> dependencies;
	optional<MemoSlotMapping> output_slots;
	if (!candidate.enforcer) {
		dependencies =
		    query.memo.GetOperatorSnapshot(candidate.expression).GetChildStatisticsColumns([&]() { work.Step(); });
		D_ASSERT(dependencies->local.size() == candidate.children.size());
		if (owner != canonical) {
			output_slots = query.memo.GetSlotMapping(
			    canonical, owner, [&]() { work.Step(); }, progress);
		}
	}
	candidate.statistics_demand =
	    make_shared_ptr<MappedStatistics>(query, version, std::move(layout), std::move(dependencies),
	                                      std::move(output_slots), candidate.children.size(), candidate.expression);
}

void InputRequirements::PrepareOutputLayout(GroupExpressionId expression, InputLayout &layout,
                                            NativeCandidateWork &work) {
	auto canonical = query.memo.ResolveGroup(query.memo.GetExpressionGroup(expression));
	if (!layout.outputs) {
		layout.outputs = Slots(query.memo.GetExpressionGroup(expression), canonical, work, layout.walk);
	}

	AppendColumns(canonical, work, layout.columns);
}

void InputRequirements::PrepareChildRequests(const vector<GroupId> &children, InputLayout &layout,
                                             NativeCandidateWork &work) {
	// MakeKey canonicalizes requests once, using the physical expression's declared child groups.
	while (layout.child < children.size()) {
		if (layout.requests.size() == layout.child) {
			work.Step();
			layout.requests.emplace_back();
		}
		const auto child = children[layout.child];
		const auto root = query.memo.ResolveGroup(child);
		if (!layout.child_slots) {
			layout.child_slots = Slots(child, root, work, layout.walk);
		}
		// Requests use the declared child coordinates. Keep the last mapping for unary and CTE properties.
		AppendColumns(root, work, layout.requests.back().columns, *layout.child_slots);
		if (layout.child + 1 < children.size()) {
			layout.child_slots.reset();
		}
		layout.child++;
	}
}

bool InputRequirements::SupportsRequest(GroupId group, const RequiredProperties &required,
                                        const SearchEnvironment &environment, NativeCandidateWork &work,
                                        optional_ptr<idx_t> validated) const {
	work.budget.CheckInterrupt();
	if (!validated || !*validated) {
		required.Validate(environment.topology);
	}
	const auto properties = cbo::SingleHostProperties({});
	if (environment.topology.hosts != 1 || !properties.rewindability.Satisfies(required.rewindability) ||
	    !properties.distribution.Satisfies(required.distribution)) {
		return false;
	}
	const auto layout = query.memo.GetOutputLayout(group, [&] { work.Step(); });
	idx_t local = 0;
	auto &position = validated ? *validated : local;
	for (; position < required.columns.size(); position++) {
		auto &column = required.columns[position];
		work.Step();
		if (column.slot >= layout.GetColumnCount() ||
		    !column.type.EqualsIncludingCollation(layout.GetType(column.slot))) {
			return false;
		}
	}
	return true;
}

} // namespace cbo
} // namespace duckdb
