#pragma once

#include "duckdb/planner/expression.hpp"

namespace duckdb {
class ClientContext;

//! Sound input predicates imply the filter when native normalization adds no restriction.
bool FilterSetImplies(ClientContext &context, const vector<unique_ptr<Expression>> &guaranteed,
                      const Expression &filter);

} // namespace duckdb
