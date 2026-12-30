#include "candidate_preparation.hpp"
#include "duckdb/optimizer/cbo/engine/source_requests.hpp"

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
vector<SearchCandidate> CandidatePreparation::SourceSeedCandidates(GroupId group, const RequiredProperties &required,
                                                                   const SearchEnvironment &environment,
                                                                   NativeCandidateWork &work) {
	vector<SearchCandidate> result;
	idx_t descriptors = 0;
	idx_t position = 0;
	while (auto member = work.NextMember(query.memo, group, position)) {
		const auto expression = *member;
		rules.VisitSeeds(expression, work, [&](const vector<ImplementationTemplate> &batch) {
			for (const auto &entry : batch) {
				if (entry.physical.op->IsSeedVariant()) {
					continue;
				}
				auto candidate = Build(entry.physical, entry.children, required, environment, work);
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
							for (const auto &other : batch) {
								if (other.physical.implementation == variant.family) {
									entry.first->second =
									    Build(other.physical, other.children, required, environment, work);
									if (entry.first->second) {
										break;
									}
								}
							}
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
			return false;
		});
	}
	auto sort = Sort(group, required, environment, work);
	if (sort) {
		if (descriptors >= 100000) {
			throw InvalidInputException("Native source request alternatives exceed their limit");
		}
		result.push_back(std::move(*sort));
	}
	return result;
}

vector<SearchCandidate> CandidatePreparation::GetSeedCandidates(GroupId group, const RequiredProperties &required,
                                                                const SearchEnvironment &environment,
                                                                SearchBudget &budget, PhysicalOperatorId preferred) {
	if (preferred.IsValid()) {
		return BuildSeeds(group, required, environment, budget, preferred);
	}
	// Different producer bindings can require the same seed. Price each copy in its own context.
	auto slot = seeds.try_emplace(group.index);
	if (slot.second) {
		return BuildSeeds(group, required, environment, budget);
	}
	auto &cached = slot.first->second;
	const auto version = query.GetVersion();
	const auto statistics = query.statistics.GetVersion();
	if (cached && cached->Matches(version, statistics, required, environment, 0)) {
		budget.RecordMandatoryWork();
		return cached->candidates;
	}
	const auto registrations = recipes.RegistrationCount();
	auto result = BuildSeeds(group, required, environment, budget);
	// Skipping a fresh registration would change implementation IDs and tie breaking.
	if (registrations == recipes.RegistrationCount() && result.size() <= 1) {
		cached = make_uniq<PreparedTemplate>(PreparedTemplate {version, statistics, required, environment, result, 0});
	}
	return result;
}

vector<SearchCandidate> CandidatePreparation::BuildSeeds(GroupId group, const RequiredProperties &required,
                                                         const SearchEnvironment &environment, SearchBudget &budget,
                                                         PhysicalOperatorId preferred) {
	NativeCandidateWork work {budget, true};
	group = query.memo.ResolveGroup(group);
	if (!inputs.SupportsRequest(group, required, environment, work)) {
		return {};
	}
	if (HasSourceRequest(required)) {
		return SourceSeedCandidates(group, required, environment, work);
	}
	vector<SearchCandidate> result;
	const auto expression = query.memo.GetRepresentativeExpressionId(group);
	auto visit = [&](const vector<ImplementationTemplate> &batch) {
		const auto append = [&](const ImplementationTemplate &entry) {
			auto candidate = Build(entry.physical, entry.children, required, environment, work);
			if (!candidate ||
			    (!candidate->op->HasContextualOrder() && !required.order.keys.empty() &&
			     !candidate->properties->Derive(required, {}).Satisfies(required, environment.topology))) {
				return false;
			}
			const bool first = result.empty();
			const bool stop =
			    first && (candidate->op->HasContextualOrder() ||
			              (!candidate->cost.memory_check_deferred && !candidate->op->RequiresAlternativeSeed()));
			result.push_back(std::move(*candidate));
			return stop;
		};
		const bool secondary = !result.empty();
		// Preserve variant-first priority for later fallback families.
		for (const bool variant : {secondary, !secondary}) {
			if (variant && result.empty()) {
				continue;
			}
			for (const auto &entry : batch) {
				if (entry.physical.op->IsSeedVariant() == variant && append(entry)) {
					return true;
				}
			}
		}
		return false;
	};
	rules.VisitSeeds(expression, work, visit, preferred);
	if (result.empty() || result.front().op->HasContextualOrder()) {
		auto sort = Sort(group, required, environment, work);
		if (sort) {
			result.push_back(std::move(*sort));
		}
	}
	return result;
}

} // namespace cbo
} // namespace duckdb
