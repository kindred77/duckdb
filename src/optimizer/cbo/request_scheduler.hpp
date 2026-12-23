#pragma once
#include "implementation_matcher.hpp"
#include "order_enforcer.hpp"
#include "expression_request.hpp"
#include "published_request.hpp"

namespace duckdb {
namespace cbo {

struct RequestScheduler {
	SearchSnapshot &query;
	InputRequirements &inputs;
	ImplementationMatcher &rules;
	ExpressionRequest &expressions;
	OrderEnforcer &enforcer;
	PublishedRequest &published;
	SearchCandidateBatch Prepare(GroupId group, GroupExpressionId physical_expression,
	                             const RequiredProperties &required, const SearchEnvironment &environment,
	                             SearchBudget &budget, optional_ptr<RequestCursor> cursor);

private:
	struct Preparation final : RequestCursor::State {
		GroupId group;
		idx_t version;
		GroupExpressionId physical;
		RequiredProperties required;
		SearchEnvironment environment;
		optional_ptr<SearchBudget> budget;
		idx_t validated = 0;
		RequestProgress request;
		EnforcementProgress enforcement;
	};
};

} // namespace cbo
} // namespace duckdb
