#pragma once
#include "search_snapshot.hpp"
#include "duckdb/optimizer/cbo/rule_registry.hpp"

namespace duckdb {
namespace cbo {

struct ImplementationMatcher {
	explicit ImplementationMatcher(SearchSnapshot &query) : query(query) {
	}
	bool MatchesInputs(const cbo::ImplementationRule &rule, GroupExpressionId expression,
	                   NativeCandidateWork &work) const;
	using SeedVisitor = std::function<bool(const vector<ImplementationTemplate> &)>;
	void VisitSeeds(GroupExpressionId expression, NativeCandidateWork &work, const SeedVisitor &visit);
	bool AppendImplementationTemplates(GroupExpressionId expression, SearchBudget &budget,
	                                   ImplementationTemplateCursor &cursor);

private:
	struct Traversal;
	bool Eligible(const ImplementationRule &rule, GroupExpressionId expression, NativeCandidateWork &work) const;
	bool MatchPublication(const ImplementationRule &rule, Traversal &progress, NativeCandidateWork &work);
	bool AppendBindings(const ImplementationRule &rule, Traversal &progress, NativeCandidateWork &work,
	                    ImplementationTemplateCursor &cursor);
	SearchSnapshot &query;
	mutable SearchSnapshot::MemoVersion cached_version;
	struct GroupMatch {
		idx_t next = 0;
		optional<bool> supported;
	};
	mutable unordered_map<idx_t, unordered_map<idx_t, GroupMatch>> group_matches;
};

} // namespace cbo
} // namespace duckdb
