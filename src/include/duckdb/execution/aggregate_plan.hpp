#pragma once

#include "duckdb/common/enums/tuple_data_layout_enums.hpp"
#include "duckdb/parser/expression_map.hpp"
#include "duckdb/parser/group_by_node.hpp"
#include "duckdb/planner/expression/shared_expression_equality.hpp"

namespace duckdb {

class ClientContext;
struct AggregateProjection {
	vector<unique_ptr<Expression>> expressions;
	vector<LogicalType> types;
};
AggregateProjection PrepareAggregateProjection(ClientContext &context, vector<unique_ptr<Expression>> &aggregates,
                                               vector<unique_ptr<Expression>> &groups,
                                               optional_ptr<vector<GroupingSet>> grouping_sets, bool extract_filters);

struct AggregateObject;

//! Aggregate states that use a different implementation in this grouping set.
struct GroupingSetBindings {
	vector<pair<idx_t, shared_ptr<const AggregateObject>>> states;
	void Apply(vector<AggregateObject> &objects) const;
};
class BoundAggregateExpression;

//! Build the native layout descriptor with the unaligned state size from this binding.
AggregateObject MakeAggregateObject(BoundAggregateExpression &aggregate, idx_t state_size);

//! Assigns stable slots within one aggregate projection or filter set.
class AggregateExpressionSlots {
public:
	explicit AggregateExpressionSlots(optional_ptr<const std::function<void()>> checkpoint = nullptr)
	    : columns(0, ExpressionHashFunction<Expression> {}, SharedExpressionEquality {checkpoint}) {
	}

	idx_t Bind(const Expression &expression, idx_t next_slot) {
		return columns.try_emplace(expression, next_slot).first->second;
	}

	idx_t BindProjection(const Expression &expression, bool share, idx_t next_slot) {
		return share && !expression.IsVolatile() ? Bind(expression, next_slot) : next_slot;
	}

private:
	unordered_map<const_reference<Expression>, idx_t, ExpressionHashFunction<Expression>, SharedExpressionEquality>
	    columns;
};

inline bool ProjectAggregateFilter(const Expression &filter, bool extract_filters) {
	return extract_filters || filter.IsVolatile();
}

inline bool CanSkipRegularHashAggregateSink(bool has_aggregates, bool has_non_distinct, bool has_filters) {
	// A filter can discard the only occurrence of a group from the DISTINCT tables.
	return has_aggregates && !has_non_distinct && !has_filters;
}

//! Owns prepared grouping keys and aggregate functions without mutable execution state.
class NativeAggregateRecipe {
public:
	NativeAggregateRecipe(vector<unique_ptr<Expression>> expressions_p, vector<unique_ptr<Expression>> groups_p,
	                      bool order_dependent_p, TupleDataValidityType group_validity_p,
	                      shared_ptr<const vector<GroupingSetBindings>> bindings_p)
	    : expressions(std::move(expressions_p)), groups(std::move(groups_p)), order_dependent(order_dependent_p),
	      group_validity(group_validity_p), bindings(std::move(bindings_p)) {
	}
	const shared_ptr<const vector<GroupingSetBindings>> &Bindings() const {
		return bindings;
	}
	TupleDataValidityType GroupValidity() const {
		return group_validity;
	}
	bool IsOrderDependent() const {
		return order_dependent;
	}
	vector<unique_ptr<Expression>> Copy() const {
		return CopyList(expressions);
	}
	vector<unique_ptr<Expression>> CopyGroups() const {
		return CopyList(groups);
	}

private:
	static vector<unique_ptr<Expression>> CopyList(const vector<unique_ptr<Expression>> &expressions) {
		vector<unique_ptr<Expression>> result;
		result.reserve(expressions.size());
		for (auto &expression : expressions) {
			result.push_back(expression->Copy());
		}
		return result;
	}

	vector<unique_ptr<Expression>> expressions;
	vector<unique_ptr<Expression>> groups;
	bool order_dependent;
	TupleDataValidityType group_validity;
	shared_ptr<const vector<GroupingSetBindings>> bindings;
};
} // namespace duckdb
