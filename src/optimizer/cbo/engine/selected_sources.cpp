#include "selected_sources.hpp"
#include "../base/source_properties.hpp"
#include "duckdb/optimizer/cbo/engine/source_requests.hpp"

namespace duckdb {
namespace cbo {

PhysicalSourceCapabilities DescribeSelectedSources(SearchSnapshot &query, const RecipeCatalog &recipes,
                                                   const CostContext &input, SearchBudget &budget, bool initial) {
	NativeCandidateWork work {budget, initial};
	const auto implementation_version = query.GetVersion();
	const auto statistics_version = query.statistics.GetVersion();
	idx_t nodes = 0;
	std::function<PhysicalSourceCapabilities(const CostContext &, idx_t)> describe;
	describe = [&](const CostContext &selected, idx_t depth) -> PhysicalSourceCapabilities {
		work.Step();
		if (depth >= 1000 || ++nodes > 100000) {
			throw InvalidInputException("Selected native source graph exceeds its limit");
		}
		if (selected.key->implementations != implementation_version ||
		    !(selected.key->statistics == statistics_version)) {
			throw InternalException("Stale native source selection");
		}
		auto &recipe = recipes.Parameters(selected);
		const auto expected_children =
		    selected.enforcer ? idx_t(1) : query.memo.GetChildGroups(selected.physical_expression).size();
		if (selected.children.size() != expected_children || selected.expression != recipe.expression) {
			throw InternalException("Selected native source graph has a different recipe or arity");
		}
		vector<PhysicalSourceCapabilities> children;
		for (auto &child : selected.children) {
			if (!child) {
				throw InternalException("Selected native source graph has a missing child");
			}
			children.push_back(describe(*child, depth + 1));
		}
		const auto &physical = query.memo.GetPhysicalExpression(selected.physical_expression);
		if (!physical.op || physical.op->family != recipe.physical_operator || physical.enforcer != selected.enforcer ||
		    physical.origin != recipe.expression) {
			throw InternalException("Changed selected source definition");
		}
		if (physical.op->HasContextualOrder()) {
			auto cte = query.metadata.CTEBinding(selected);
			if (!cte) {
				throw InvalidInputException("Native CTE source capabilities require a selected producer");
			}
			if (query.statistics.IsRecursiveCTEReference(recipe.expression)) {
				return {OrderPreservationType::INSERTION_ORDER, false};
			}
			return cbo::CTESourceCapabilities(describe(*cte->producer, depth + 1), cte->execution_policy,
			                                  query.preserve_insertion_order, query.native_threads);
		}
		return physical.op->SelectedSources(recipe.parameters, children, work);
	};
	auto result = describe(input, 0);
	if (query.GetVersion() != implementation_version || !(query.statistics.GetVersion() == statistics_version)) {
		throw InternalException("Stale native source metadata");
	}
	return result;
}

} // namespace cbo
} // namespace duckdb
