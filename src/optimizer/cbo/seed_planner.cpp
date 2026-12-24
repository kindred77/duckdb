#include "seed_planner.hpp"
#include "duckdb/optimizer/cbo/source_requests.hpp"

namespace duckdb {
namespace cbo {

class SourceInputs final : public InputPolicy {
public:
	SourceInputs(shared_ptr<const InputPolicy> original, SourceRequests::Refine refine)
	    : original(std::move(original)), refine(std::move(refine)) {
	}
	ChildOptimizationRequest Request(idx_t slot, const OptimizationContextKey &key,
	                                 const vector<shared_ptr<const CostContext>> &selected) const override {
		auto request = original->Request(slot, key, selected);
		refine(slot, key.required, request.required);
		return request;
	}

private:
	shared_ptr<const InputPolicy> original;
	SourceRequests::Refine refine;
};
vector<SearchCandidate> SeedPlanner::SourceSeedCandidates(GroupId group, const RequiredProperties &required,
                                                          const SearchEnvironment &environment,
                                                          NativeCandidateWork &work) {
	vector<SearchCandidate> result;
	if (!inputs.SupportsRequest(group, required, environment, work)) {
		return result;
	}
	idx_t descriptors = 0;
	idx_t position = 0;
	while (auto member = work.NextMember(query.memo, group, position)) {
		const auto expression = *member;
		for (auto implementation : rules.Implementations(expression, work)) {
			auto candidate = expressions.Build(expression, implementation, required, environment, work);
			if (!candidate) {
				continue;
			}
			work.Step();
			cbo::SourceRequests requests {expression,
			                              required,
			                              environment,
			                              work,
			                              query.metadata,
			                              query.preserve_insertion_order,
			                              descriptors,
			                              MaxValue<idx_t>(candidate->children.size(), 1),
			                              {}};
			candidate->op->EnumerateSources(requests);
			unordered_map<idx_t, optional<SearchCandidate>> alternatives;
			unordered_map<idx_t, idx_t> request_ids;
			for (auto &variant : requests.alternatives) {
				reference<SearchCandidate> base = *candidate;
				if (variant.family.IsValid() && variant.family != candidate->physical_operator) {
					auto entry = alternatives.emplace(variant.family.index, nullopt);
					if (entry.second) {
						entry.first->second =
						    expressions.Build(expression, implementation, required, environment, work, variant.family);
					}
					auto &alternative = entry.first->second;
					if (!alternative) {
						continue;
					}
					base = *alternative;
				}
				auto choice = base.get();
				if (variant.refine) {
					choice.inputs = make_shared_ptr<SourceInputs>(choice.inputs, std::move(variant.refine));
				}
				choice.optimization_request = ++request_ids[choice.physical_operator.index];
				result.push_back(std::move(choice));
			}
		}
	}
	auto sort = enforcer.Sort(group, required, environment, work);
	if (sort) {
		if (descriptors >= 100000) {
			throw InvalidInputException("Native source request alternatives exceed their limit");
		}
		result.push_back(std::move(*sort));
	}
	return result;
}

optional<SearchCandidate> SeedPlanner::GetSeedCandidate(GroupId group, const RequiredProperties &required,
                                                        const SearchEnvironment &environment, SearchBudget &budget) {
	NativeCandidateWork work {budget, true};
	group = query.memo.ResolveGroup(group);
	if (!inputs.SupportsRequest(group, required, environment, work)) {
		return nullopt;
	}
	if (HasSourceRequest(required)) {
		auto candidates = SourceSeedCandidates(group, required, environment, work);
		return candidates.empty() ? nullopt : optional<SearchCandidate>(std::move(candidates[0]));
	}
	auto expression = query.memo.GetRepresentativeExpressionId(group);
	for (auto implementation : rules.Implementations(expression, work)) {
		auto candidate = expressions.Build(expression, implementation, required, environment, work);
		if (candidate && (candidate->op->HasContextualOrder() || required.order.keys.empty() ||
		                  candidate->properties->Derive(required, {}).Satisfies(required, environment.topology))) {
			return candidate;
		}
	}
	return enforcer.Sort(group, required, environment, work);
}
vector<SearchCandidate> SeedPlanner::GetSeedCandidates(GroupId group, const RequiredProperties &required,
                                                       const SearchEnvironment &environment, SearchBudget &budget) {
	vector<SearchCandidate> result;
	if (HasSourceRequest(required)) {
		NativeCandidateWork work {budget, true};
		return SourceSeedCandidates(query.memo.ResolveGroup(group), required, environment, work);
	}
	auto first = GetSeedCandidate(group, required, environment, budget);
	if (!first) {
		return result;
	}
	const auto first_family = first->physical_operator;
	if (first->op->HasContextualOrder()) {
		result.push_back(std::move(*first));
		NativeCandidateWork work {budget, true};
		auto sort = enforcer.Sort(group, required, environment, work);
		if (sort) {
			result.push_back(std::move(*sort));
		}
		return result;
	}
	const bool needs_alternatives = first->cost.memory_check_deferred || first->op->RequiresAlternativeSeed();
	result.push_back(std::move(*first));
	if (!needs_alternatives) {
		return result;
	}
	NativeCandidateWork work {budget, true};
	group = query.memo.ResolveGroup(group);
	auto expression = query.memo.GetRepresentativeExpressionId(group);
	for (auto implementation : rules.Implementations(expression, work)) {
		work.Step();
		auto append = [&](PhysicalOperatorId family) {
			if (family == first_family) {
				return;
			}
			auto candidate = expressions.Build(expression, implementation, required, environment, work, family);
			if (candidate && (required.order.keys.empty() ||
			                  candidate->properties->Derive(required, {}).Satisfies(required, environment.topology))) {
				result.push_back(std::move(*candidate));
			}
		};
		const auto primary = NativeFamily(implementation);
		for (auto entry :
		     query.registry.ImplementationCandidates(query.memo.GetOperatorSnapshot(expression).GetOperator().type)) {
			const auto &rule = entry.get();
			if (!rule.publication && *rule.native == implementation) {
				if (rule.family != primary) {
					append(rule.family);
				}
				for (auto id : rule.additional_families) {
					append(id);
				}
			}
		}
		append(primary);
	}
	return result;
}

} // namespace cbo
} // namespace duckdb
