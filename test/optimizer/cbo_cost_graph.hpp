#pragma once

#include "catch.hpp"
#include "duckdb/common/set.hpp"
#include "duckdb/optimizer/cbo/search_engine.hpp"

namespace duckdb {

struct CandidateCostGraph {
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

inline CandidateCostGraph InspectCostGraph(const Memo &memo, const SearchEngine &engine, const CostContext &winner) {
	CandidateCostGraph graph;
	graph.winner = winner.id;
	REQUIRE(winner.IsExecutable());
	for (idx_t i = 0; i < memo.GetGroupCount(); i++) {
		const auto group = GroupId(i);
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
	set<idx_t> published, referenced {winner.id.index};
	for (idx_t i = 0; i < engine.GetContextCount(); i++) {
		CAPTURE(i);
		const auto &context = engine.GetOptimizationContext(OptimizationContextId(i));
		const auto &key = context.key;
		REQUIRE(key.statistics == winner.key.statistics);
		REQUIRE(key.implementations == winner.key.implementations);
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
			REQUIRE(record.key == key);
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
				REQUIRE(child->key.stage == key.stage);
				referenced.insert(child->id.index);
				edges.push_back(child->id.index);
				children.push_back(child->cost);
			}
			const auto &resources = key.environment.resources;
			auto price = model.Estimate(record.input, resources, children);
			auto stored = record.pruned ? model.GetLowerBound(record.input, resources, children) : price;
			REQUIRE(CostGraphPrice(record.cost) == CostGraphPrice(stored));
			REQUIRE(record.cost.feasible == stored.feasible);
			REQUIRE(record.cost.rejection == stored.rejection);
			REQUIRE(record.cost.total <= price.total);
			REQUIRE(record.properties.Satisfies(key.required, key.environment.topology));
			edges.insert(edges.end(),
			             {idx_t(price.feasible), idx_t(price.rejection), price.threads, idx_t(price.statistics_unknown),
			              idx_t(price.memory_is_estimate), idx_t(price.memory_check_deferred)});
			graph.records.push_back(std::move(edges));
			graph.outputs.push_back(record.properties);
			graph.prices.push_back(CostGraphPrice(price));
		}
	}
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
