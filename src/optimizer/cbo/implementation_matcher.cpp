#include "implementation_matcher.hpp"
#include "duckdb/optimizer/cbo/operators/published.hpp"

namespace duckdb {
namespace cbo {

bool ImplementationMatcher::MatchesInputs(const cbo::ImplementationRule &rule, GroupExpressionId expression,
                                          NativeCandidateWork &work) const {
	const auto &children = query.memo.GetChildGroups(expression);
	if (!rule.first_input || children.empty()) {
		return true;
	}
	const auto &op = query.memo.GetOperatorSnapshot(expression).GetOperator();
	auto group = query.memo.ResolveGroup(children[0]);
	if (!rule.any_member) {
		return rule.first_input(
		    op, query.memo.GetOperatorSnapshot(query.memo.GetRepresentativeExpressionId(group)).GetOperator());
	}
	if (cached_version != query.GetMemoVersion()) {
		group_matches.clear();
		cached_version = query.GetMemoVersion();
	}
	auto &check = group_matches[rule.family.index][expression.index];
	if (check.supported.has_value()) {
		return *check.supported;
	}
	while (auto member = work.NextMember(query.memo, group, check.next)) {
		if (rule.first_input(op, query.memo.GetOperatorSnapshot(*member).GetOperator())) {
			check.supported = true;
			return true;
		}
	}
	check.supported = false;
	return false;
}

vector<NativePhysicalImplementation> ImplementationMatcher::Implementations(GroupExpressionId expression,
                                                                            NativeCandidateWork &work) const {
	const auto &op = query.memo.GetOperatorSnapshot(expression).GetOperator();
	const auto &children = query.memo.GetChildGroups(expression);
	vector<NativePhysicalImplementation> implementations;
	for (auto entry :
	     query.registry.ImplementationCandidates(query.memo.GetOperatorSnapshot(expression).GetOperator().type)) {
		const auto &rule = entry.get();
		if (rule.publication) {
			continue;
		}
		auto kind = *rule.native;
		if (rule.family == NativeFamily(kind) && query.registry.Compatible(rule, query.memo, expression) &&
		    rule.Matches(op, children.size()) && MatchesInputs(rule, expression, work) &&
		    (!rule.eligible || rule.eligible(query.metadata, expression, work))) {
			implementations.push_back(kind);
		}
	}
	return implementations;
}

optional<ImplementationTemplate>
ImplementationMatcher::Publish(const shared_ptr<const cbo::PhysicalPublication> &snapshot_rule, idx_t version_index,
                               GroupExpressionId expression, NativeCandidateWork &work) {
	const auto &rule = *snapshot_rule;
	if (!rule.versions[version_index].model) {
		return nullopt;
	}
	vector<GroupExpressionId> path;
	vector<shared_ptr<const NativeOperatorSnapshot>> semantics;
	vector<reference<const LogicalOperator>> operators;
	auto current = expression;
	for (auto type : rule.pattern) {
		auto snapshot = query.memo.GetOperatorSnapshotOwner(current);
		const auto &logical = snapshot->GetOperator();
		const auto &inputs = query.memo.GetChildGroups(current);
		if (logical.type != type || inputs.size() != rule.Inputs().size() || logical.HasLocalSideEffects() ||
		    query.memo.GetExpressionGroup(current) != query.memo.ResolveGroup(query.memo.GetExpressionGroup(current))) {
			return nullopt;
		}
		for (auto input : inputs) {
			if (input != query.memo.ResolveGroup(input)) {
				return nullopt;
			}
		}
		const auto &scalar = snapshot->GetScalarProperties([&]() { work.Step(); });
		if (!scalar.supported_bindings || !scalar.can_push_order || scalar.has_expression_barrier ||
		    scalar.requires_ordered_execution) {
			return nullopt;
		}
		// This ABI accepts transparent interior layouts only.
		if (!path.empty() && (snapshot->GetOutputBindings() != snapshot->GetChildOutputBindings()[0] ||
		                      semantics.back()->GetChildOutputBindings()[0] != snapshot->GetOutputBindings() ||
		                      logical.types != snapshot->GetChildOutputTypes()[0])) {
			return nullopt;
		}
		path.push_back(current);
		semantics.push_back(snapshot);
		operators.emplace_back(logical);
		if (path.size() < rule.pattern.size()) {
			current = query.memo.GetRepresentativeExpressionId(inputs.at(0));
		}
	}
	if (!rule.supports(operators)) {
		return nullopt;
	}
	auto op = rule.Instantiate({snapshot_rule, version_index, std::move(path), std::move(semantics)});
	if (!op || op->snapshot != snapshot_rule || &op->version != &rule.versions.at(version_index)) {
		throw InternalException("Publication changed its selected snapshot or version");
	}
	ImplementationTemplate result;
	result.children = op->Inputs(query.memo, expression);
	result.physical.op = op;
	result.physical.origin = expression;
	result.physical.implementation = rule.family;
	result.physical.implementation_version = query.GetVersion();
	return result;
}

bool ImplementationMatcher::AppendImplementationTemplates(GroupExpressionId expression, SearchBudget &budget,
                                                          ImplementationTemplateCursor &cursor) {
	idx_t position = 0;
	NativeCandidateWork work {budget, false};
	try {
		const auto version = query.GetVersion();
		for (auto implementation : Implementations(expression, work)) {
			for (auto entry : query.registry.ImplementationCandidates(
			         query.memo.GetOperatorSnapshot(expression).GetOperator().type)) {
				const auto &rule = entry.get();
				if (rule.publication || *rule.native != implementation) {
					continue;
				}
				if (position++ < cursor.expressions.size()) {
					continue;
				}
				work.Step();
				auto alternative = rule.Apply(query.memo, expression);
				auto &physical = alternative.physical;
				physical.implementation_version = version;
				cursor.expressions.push_back(std::move(alternative));
			}
		}
		idx_t published = 0;
		for (auto entry : query.registry.ImplementationCandidates(
		         query.memo.GetOperatorSnapshot(expression).GetOperator().type, cursor.stage)) {
			const auto &rule = entry.get();
			if (!rule.publication || !query.registry.Compatible(rule, query.memo, expression) ||
			    !rule.Matches(query.memo.GetOperatorSnapshot(expression).GetOperator(),
			                  query.memo.GetChildGroups(expression).size())) {
				continue;
			}
			for (idx_t index = 0; index < rule.publication->versions.size(); index++) {
				if (published++ < cursor.next_input) {
					continue;
				}
				auto alternative = Publish(rule.publication, index, expression, work);
				work.Step();
				if (alternative) {
					cursor.expressions.push_back(std::move(*alternative));
				}
				cursor.next_input++;
			}
		}
	} catch (const NativeCandidateBudgetExhausted &) {
		return false;
	}
	return true;
}

} // namespace cbo
} // namespace duckdb
