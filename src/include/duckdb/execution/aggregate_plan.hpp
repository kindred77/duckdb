#pragma once

#include "duckdb/planner/expression.hpp"

namespace duckdb {

//! Owns prepared aggregate function metadata without mutable execution state.
class NativeAggregateRecipe {
public:
	explicit NativeAggregateRecipe(vector<unique_ptr<Expression>> expressions_p)
	    : expressions(std::move(expressions_p)) {
	}
	vector<unique_ptr<Expression>> Copy() const {
		vector<unique_ptr<Expression>> result;
		for (auto &expression : expressions) {
			result.push_back(expression->Copy());
		}
		return result;
	}

private:
	vector<unique_ptr<Expression>> expressions;
};
} // namespace duckdb
