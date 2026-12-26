#pragma once

#include "catch.hpp"
#include "duckdb/common/set.hpp"
#include "duckdb/optimizer/cbo/engine/search_engine.hpp"

namespace duckdb {

struct CandidateCostGraph {
	vector<vector<ColumnBinding>> bindings;
	vector<vector<PropertyColumn>> layouts;
	vector<vector<idx_t>> members;
	vector<vector<idx_t>> contexts;
	vector<RequiredProperties> requests;
	vector<SearchEnvironment> environments;
	vector<vector<idx_t>> records;
	vector<DerivedProperties> outputs;
	vector<vector<double>> prices;
	CostContextId winner;
};

inline vector<double> CostGraphPrice(const CostEstimate &cost) {
	vector<double> price {cost.total,
	                      cost.startup,
	                      cost.child_cost,
	                      cost.cpu_work,
	                      cost.read_bytes,
	                      cost.write_bytes,
	                      cost.spill_bytes,
	                      cost.peak_memory_bytes,
	                      cost.reclaimable_memory_bytes,
	                      cost.global_rows,
	                      cost.local_rows,
	                      cost.build_rows,
	                      cost.probe_rows,
	                      cost.groups,
	                      cost.group_state_bytes,
	                      cost.executions};
	if (cost.deferred_memory) {
		const auto &memory = *cost.deferred_memory;
		price.insert(price.end(), {memory.required_peak_bytes, memory.conditional_peak_bytes,
		                           memory.output_pipeline_bytes, memory.retained_bytes});
	}
	return price;
}

// Search the publication history independently of the frontier index and its current survivors.
inline double CheckPruningWitness(const OptimizationContext &context, const CostContext &record,
                                  const CostEstimate &full) {
	const auto &bound = record.cost;
	REQUIRE(record.pruned);
	REQUIRE(record.input.operation != CostOperation::CTE);
	REQUIRE_FALSE(bound.memory_check_deferred);
	REQUIRE_FALSE(bound.reclaimable_memory_bytes);
	REQUIRE(bound.total <= full.total);
	REQUIRE(bound.peak_memory_bytes <= full.peak_memory_bytes);
	auto same = [](const auto &a, const auto &b) {
		return a == b || (a && b && *a == *b);
	};
	for (const auto &prior : context.cost_contexts) {
		if (prior.get() == &record) {
			break;
		}
		const auto &cost = prior->cost;
		if (prior->IsExecutable() && cost.total < bound.total && cost.peak_memory_bytes <= bound.peak_memory_bytes &&
		    !cost.memory_check_deferred && !cost.reclaimable_memory_bytes &&
		    (!cost.memory_is_estimate || bound.memory_is_estimate) &&
		    prior->input.output.SameBatching(record.input.output) &&
		    GetFinalizeSource(prior->input.operation) == GetFinalizeSource(record.input.operation) &&
		    prior->properties == record.properties && same(prior->statistics, record.statistics) &&
		    same(prior->baseline_statistics, record.baseline_statistics)) {
			REQUIRE(prior->context == record.context);
			REQUIRE(*prior->key == *record.key);
			return cost.total;
		}
	}
	FAIL("Pruned candidate has no earlier executable witness");
	return 0;
}

inline CandidateCostGraph InspectCostGraph(const Memo &memo, const SearchEngine &engine, const CostContext &winner) {
	CandidateCostGraph graph;
	graph.winner = winner.id;
	REQUIRE(winner.IsExecutable());
	for (idx_t i = 0; i < memo.GetGroupCount(); i++) {
		const auto group = GroupId(i);
		const auto owner = memo.ResolveGroup(group);
		const auto layout = memo.GetOutputLayout(group);
		const auto canonical = memo.GetOutputLayout(owner);
		const auto forward = memo.GetSlotMapping(group, owner);
		const auto backward = memo.GetSlotMapping(owner, group);
		graph.bindings.push_back(memo.GetOriginalOutputBindings(group));
		graph.layouts.emplace_back();
		REQUIRE(layout.GetColumnCount() == canonical.GetColumnCount());
		REQUIRE(layout.GetColumnCount() == graph.bindings.back().size());
		for (idx_t slot = 0; slot < layout.GetColumnCount(); slot++) {
			const auto target = forward.GetTarget(slot);
			REQUIRE(backward.GetTarget(target) == slot);
			REQUIRE(layout.GetBinding(slot) == graph.bindings.back()[slot]);
			REQUIRE(layout.GetType(slot).EqualsIncludingCollation(canonical.GetType(target)));
			graph.layouts.back().push_back({target, layout.GetType(slot)});
		}
		for (auto id : memo.GetGroupExpressions(group)) {
			vector<idx_t> member {i, memo.ResolveGroup(group).index, id.index, idx_t(memo.IsLogicalExpression(id))};
			if (memo.IsLogicalExpression(id)) {
				member.push_back(idx_t(memo.GetOperatorSnapshot(id).GetOperator().type));
			} else {
				const auto &physical = memo.GetPhysicalExpression(id);
				member.insert(member.end(),
				              {physical.origin.index, physical.implementation.index, idx_t(physical.enforcer)});
			}
			for (auto child : memo.GetChildGroups(id)) {
				member.push_back(child.index);
			}
			graph.members.push_back(std::move(member));
		}
	}
	NativeCostModel model;
	idx_t skipped = 0;
	set<idx_t> published, referenced {winner.id.index};
	for (idx_t i = 0; i < engine.GetContextCount(); i++) {
		CAPTURE(i);
		const auto &context = engine.GetOptimizationContext(OptimizationContextId(i));
		const auto &key = *context.key;
		REQUIRE(key.statistics == winner.key->statistics);
		REQUIRE(key.implementations == winner.key->implementations);
		graph.requests.push_back(key.required);
		graph.environments.push_back(key.environment);
		vector<idx_t> state {key.group.index, key.stage.index, idx_t(context.state),
		                     context.best ? context.best->id.index : DConstants::INVALID_INDEX};
		if (context.best) {
			REQUIRE(context.best->context == OptimizationContextId(i));
			REQUIRE(context.best->IsExecutable());
			referenced.insert(context.best->id.index);
		}
		for (const auto &entry : context.frontier) {
			REQUIRE(entry->IsExecutable());
			REQUIRE(entry->context == OptimizationContextId(i));
			state.push_back(entry->id.index);
			referenced.insert(entry->id.index);
		}
		graph.contexts.push_back(std::move(state));
		for (const auto &entry : context.cost_contexts) {
			const auto &record = *entry;
			CAPTURE(record.id.index);
			REQUIRE(published.insert(record.id.index).second);
			REQUIRE(record.context == OptimizationContextId(i));
			REQUIRE(record.key == context.key);
			REQUIRE(record.state == CostContextState::COSTED);
			vector<idx_t> edges {i,
			                     record.id.index,
			                     record.expression.index,
			                     record.physical_expression.index,
			                     record.implementation.index,
			                     record.optimization_request,
			                     idx_t(record.enforcer),
			                     idx_t(record.input.operation)};
			vector<CostEstimate> children;
			for (const auto &child : record.children) {
				REQUIRE(child->IsExecutable());
				REQUIRE(child->key->stage == key.stage);
				referenced.insert(child->id.index);
				edges.push_back(child->id.index);
				children.push_back(child->cost);
			}
			const auto &resources = key.environment.resources;
			auto price = model.Estimate(record.input, resources, children);
			auto stored = record.pruned ? model.GetLowerBound(record.input, resources, children) : price;
			REQUIRE(CostGraphPrice(record.cost) == CostGraphPrice(stored));
			if (record.pruned) {
				CheckPruningWitness(context, record, price);
				skipped++;
			}
			REQUIRE(record.cost.feasible == stored.feasible);
			REQUIRE(record.cost.rejection == stored.rejection);
			REQUIRE(record.cost.total <= price.total);
			REQUIRE(record.properties.Satisfies(key.required, key.environment.topology));
			const auto &layout = graph.layouts.at(key.group.index);
			for (const auto &column : record.properties.columns) {
				REQUIRE(column.type.EqualsIncludingCollation(layout.at(column.slot).type));
			}
			edges.insert(edges.end(),
			             {idx_t(price.feasible), idx_t(price.rejection), price.threads, idx_t(price.statistics_unknown),
			              idx_t(price.memory_is_estimate), idx_t(price.memory_check_deferred)});
			graph.records.push_back(std::move(edges));
			graph.outputs.push_back(record.properties);
			graph.prices.push_back(CostGraphPrice(price));
		}
	}
	REQUIRE(skipped == engine.GetPrunedCandidateCount());
	for (auto id : referenced) {
		REQUIRE(published.count(id) == 1);
	}
	return graph;
}

inline void CheckCostGraph(const CandidateCostGraph &actual, const CandidateCostGraph &reference) {
	auto compare = [](const auto &left, const auto &right) {
		REQUIRE(left.size() == right.size());
		for (idx_t i = 0; i < left.size(); i++) {
			CAPTURE(i);
			REQUIRE(left[i] == right[i]);
		}
	};
	compare(actual.bindings, reference.bindings);
	compare(actual.layouts, reference.layouts);
	compare(actual.members, reference.members);
	compare(actual.contexts, reference.contexts);
	compare(actual.requests, reference.requests);
	compare(actual.environments, reference.environments);
	compare(actual.records, reference.records);
	compare(actual.outputs, reference.outputs);
	compare(actual.prices, reference.prices);
	CHECK(actual.winner == reference.winner);
}

} // namespace duckdb
