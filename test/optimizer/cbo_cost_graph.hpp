#pragma once

#include "catch.hpp"
#include "duckdb/common/map.hpp"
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
	map<idx_t, double> admitted;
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
	for (auto &stage : engine.GetStageResults()) {
		auto &best = stage.result.best;
		if (best && best->key->statistics == winner.key->statistics &&
		    best->key->implementations == winner.key->implementations && !best->cost.deferred_admission) {
			REQUIRE(best->IsExecutable());
			graph.admitted.emplace(stage.stage.index, best->cost.total);
		}
	}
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

// A skipped input can also leave a more expensive seed on its group's frontier.
// Keep every quote whose inputs can compete, and every competitive frontier entry.
inline void RestrictCostGraph(CandidateCostGraph &graph) {
	map<idx_t, idx_t> ids, recipes;
	set<idx_t> competitive;
	idx_t retained = 0;
	for (idx_t i = 0; i < graph.records.size(); i++) {
		auto &edge = graph.records[i];
		const auto stage = graph.contexts.at(edge[0])[1];
		const auto bound = graph.admitted.find(stage);
		const auto &price = graph.prices[i];
		if (bound != graph.admitted.end() && price[2] > bound->second) {
			REQUIRE(price[0] >= price[2]);
			continue;
		}
		if (bound == graph.admitted.end() || price[0] <= bound->second) {
			competitive.insert(edge[1]);
		}
		// Canonicalize session IDs by first retained use, preserving sharing.
		ids.emplace(edge[1], retained);
		edge[4] = recipes.emplace(edge[4], recipes.size()).first->second;
		if (retained != i) {
			graph.records[retained] = std::move(edge);
			graph.outputs[retained] = std::move(graph.outputs[i]);
			graph.prices[retained] = std::move(graph.prices[i]);
		}
		retained++;
	}
	graph.records.resize(retained);
	graph.outputs.resize(retained);
	graph.prices.resize(retained);
	for (auto &edge : graph.records) {
		edge[1] = ids.at(edge[1]);
		// The last six fields describe feasibility and resource estimates.
		for (idx_t i = 8; i < edge.size() - 6; i++) {
			edge[i] = ids.at(edge[i]);
		}
	}
	for (auto &context : graph.contexts) {
		context[3] = competitive.count(context[3]) ? ids.at(context[3]) : DConstants::INVALID_INDEX;
		idx_t end = 4;
		for (idx_t i = 4; i < context.size(); i++) {
			if (competitive.count(context[i])) {
				context[end++] = ids.at(context[i]);
			}
		}
		context.resize(end);
	}
	REQUIRE(competitive.count(graph.winner.index));
	graph.winner = CostContextId(ids.at(graph.winner.index));
}

inline void CheckCostGraph(CandidateCostGraph actual, CandidateCostGraph reference) {
	REQUIRE(actual.admitted == reference.admitted);
	if (actual.records.size() != reference.records.size()) {
		RestrictCostGraph(actual);
		RestrictCostGraph(reference);
	}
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
	compare(actual.requests, reference.requests);
	compare(actual.environments, reference.environments);
	compare(actual.contexts, reference.contexts);
	compare(actual.records, reference.records);
	compare(actual.outputs, reference.outputs);
	compare(actual.prices, reference.prices);
	CHECK(actual.winner == reference.winner);
}

} // namespace duckdb
