#pragma once
#include "../engine/search_snapshot.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"

namespace duckdb {
namespace cbo {

struct ImplementationMatcher {
	explicit ImplementationMatcher(SearchSnapshot &query) : query(query) {
	}
	optional_ptr<SearchTaskProfile> profile;
	bool MatchesInputs(const cbo::ImplementationRule &rule, GroupExpressionId expression, NativeCandidateWork &work);
	using SeedVisitor = std::function<bool(const vector<ImplementationTemplate> &)>;
	void VisitSeeds(GroupExpressionId expression, NativeCandidateWork &work, const SeedVisitor &visit,
	                PhysicalOperatorId preferred = PhysicalOperatorId());
	bool AppendImplementationTemplates(GroupExpressionId expression, SearchBudget &budget,
	                                   ImplementationTemplateCursor &cursor);

private:
	struct Traversal;
	bool Eligible(const ImplementationRule &rule, GroupExpressionId expression, NativeCandidateWork &work);
	bool MatchPublication(const ImplementationRule &rule, Traversal &progress, NativeCandidateWork &work);
	bool AppendBindings(const ImplementationRule &rule, Traversal &progress, NativeCandidateWork &work,
	                    ImplementationTemplateCursor &cursor);
	SearchSnapshot &query;
	SearchSnapshot::MemoVersion cached_version;
	struct GroupMatch {
		idx_t next = 0;
		optional<bool> supported;
	};
	unordered_map<idx_t, GroupMatch> staged_inputs;
	void RecordOutput(const NativeCandidateWork &work, idx_t pending);
};

} // namespace cbo
} // namespace duckdb
