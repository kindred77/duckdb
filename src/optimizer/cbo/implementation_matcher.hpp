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
	vector<NativePhysicalImplementation> Implementations(GroupExpressionId expression, NativeCandidateWork &work) const;
	optional<ImplementationTemplate> Publish(const shared_ptr<const cbo::PhysicalPublication> &snapshot_rule,
	                                         idx_t version_index, GroupExpressionId expression,
	                                         NativeCandidateWork &work);
	bool AppendImplementationTemplates(GroupExpressionId expression, SearchBudget &budget,
	                                   ImplementationTemplateCursor &cursor);

private:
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
