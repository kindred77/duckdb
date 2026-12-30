#include "duckdb/optimizer/cbo/engine/physical_search_session.hpp"
#include "candidate_preparation.hpp"
#include "selected_sources.hpp"

namespace duckdb {

PhysicalSearchSession::PhysicalSearchSession(ClientContext &context, const Memo &memo,
                                             NativeStatisticsProvider &statistics)
    : PhysicalSearchSession(context, memo, statistics, DefaultImplementationRules()) {
}

PhysicalSearchSession::PhysicalSearchSession(ClientContext &context, const Memo &memo,
                                             NativeStatisticsProvider &statistics, const NativeRuleRegistry &registry,
                                             optional_ptr<SearchTaskProfile> profile)
    : state(make_uniq<cbo::CandidatePreparation>(context, memo, statistics, registry)) {
	state->rules.profile = profile;
}
PhysicalSearchSession::~PhysicalSearchSession() {
}
idx_t PhysicalSearchSession::GetVersion() const {
	return state->query.GetVersion();
}
bool PhysicalSearchSession::CanBoundRootCost(const OptimizationContextKey &root) const {
	// Producers can refine requests or reuse a recursive index. Ordered requests can introduce enforcers.
	// Scan fusion only replaces a leaf, so it cannot erase an enclosing multi-input cost.
	return root.required.order.keys.empty() && state->query.registry.HasOnlyBuiltinTransforms() &&
	       !state->query.statistics.HasProducers();
}
StatisticsVersion PhysicalSearchSession::GetStatisticsVersion() const {
	return state->query.statistics.GetVersion();
}
vector<PropertyColumn> PhysicalSearchSession::GetOutputColumns(GroupId group, SearchBudget &budget) {
	NativeCandidateWork work {budget, true};
	return state->inputs.Columns(state->query.memo.ResolveGroup(group), work);
}
const NativeCandidateParameters &PhysicalSearchSession::GetParameters(const SearchCandidate &candidate) const {
	const auto &parameters =
	    state->recipes.ValidateParameters(NativeParameters(candidate.parameters), candidate.implementation);
	if (parameters.expression != candidate.expression || parameters.physical_operator != candidate.physical_operator) {
		throw InternalException("Native candidate belongs to different implementation parameters");
	}
	return parameters;
}

const NativeCandidateParameters &PhysicalSearchSession::GetParameters(const FinalizedCandidate &candidate) const {
	return state->recipes.ValidateParameters(NativeParameters(candidate.parameters), candidate.implementation);
}

const NativeCandidateParameters &PhysicalSearchSession::GetParameters(const CostContext &selected) const {
	return state->recipes.Parameters(selected);
}

vector<SearchCandidate> PhysicalSearchSession::GetSeedCandidates(GroupId group, const RequiredProperties &required,
                                                                 const SearchEnvironment &environment,
                                                                 SearchBudget &budget,
                                                                 optional_ptr<const cbo::PhysicalBinding> previous) {
	PhysicalOperatorId preferred;
	if (previous) {
		// Only the family is a hint. Bind and cost the implementation against the current Memo.
		auto prior = previous->TryGet<NativeCandidateParameters>();
		if (prior) {
			preferred = prior->physical_operator;
		}
	}
	return state->GetSeedCandidates(group, required, environment, budget, preferred);
}
bool PhysicalSearchSession::AppendImplementationTemplates(GroupExpressionId expression, SearchBudget &budget,
                                                          ImplementationTemplateCursor &cursor) {
	return state->rules.AppendImplementationTemplates(expression, budget, cursor);
}
SearchCandidateBatch PhysicalSearchSession::PrepareCandidate(GroupExpressionId physical_expression,
                                                             const RequiredProperties &required,
                                                             const SearchEnvironment &environment, SearchBudget &budget,
                                                             optional_ptr<RequestCursor> cursor) {
	auto origin = state->query.memo.GetPhysicalExpression(physical_expression).origin;
	auto group = state->query.memo.ResolveGroup(state->query.memo.GetExpressionGroup(origin));
	return state->Prepare(group, physical_expression, required, environment, budget, cursor);
}

SearchCandidateBatch PhysicalSearchSession::GetEnforcers(const CostContext &selected, SearchBudget &budget,
                                                         optional_ptr<RequestCursor> cursor) {
	auto group = selected.key->group;
	auto &required = selected.key->required;
	auto &environment = selected.key->environment;
	if (selected.properties.Satisfies(required, environment.topology)) {
		return {};
	}
	return state->Prepare(state->query.memo.ResolveGroup(group), GroupExpressionId(), required, environment, budget,
	                      cursor);
}
vector<vector<idx_t>> PhysicalSearchSession::GetUniqueSets(GroupId group, SearchBudget &budget) {
	state->query.GetVersion();
	state->query.statistics.GetVersion();
	NativeCandidateWork work {budget, true};
	return state->query.metadata.UniqueSets(group, work);
}

optional<vector<column_t>> PhysicalSearchSession::GetSingleValuePartitionColumns(const CostContext &input,
                                                                                 const vector<idx_t> &columns,
                                                                                 SearchBudget &budget) const {
	return state->query.metadata.PartitionColumns(input, columns, budget);
}

PhysicalSourceCapabilities PhysicalSearchSession::GetSourceCapabilities(const CostContext &input, SearchBudget &budget,
                                                                        bool initial) const {
	return cbo::DescribeSelectedSources(state->query, state->recipes, input, budget, initial);
}

} // namespace duckdb
