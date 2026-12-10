//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression_binder/select_bind_state.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/planner/bound_query_node.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/parser/expression_map.hpp"
#include "duckdb/parser/parsed_data/sample_options.hpp"
#include "duckdb/parser/group_by_node.hpp"

namespace duckdb {

class SelectAggregateBindingScope;

//! Bind state during a SelectNode
struct SelectBindState {
	// Mapping of (alias -> index) and a mapping of (Expression -> index) for the SELECT list
	identifier_map_t<idx_t> alias_map;
	parsed_expression_map_t<idx_t> projection_map;
	//! The original unparsed expressions. This is exported after binding, because the binding might change the
	//! expressions (e.g. when a * clause is present)
	vector<unique_ptr<ParsedExpression>> original_expressions;
	vector<unique_ptr<ParsedExpression>> unbound_groups;
	parsed_expression_map_t<ProjectionIndex> group_map;
	//! Searched forms of repeatable groups containing CASE. Exact group keys take precedence.
	parsed_expression_map_t<ProjectionIndex> searched_case_groups;
	identifier_map_t<ProjectionIndex> group_alias_map;
	//! Whether any group is an expression other than a plain column reference
	bool has_compound_groups = false;
	unordered_map<ProjectionIndex, ProjectionIndex> collated_groups;
	unordered_set<idx_t> used_group_aliases;

public:
	void RegisterCaseGroup(const ParsedExpression &parsed, const Expression &bound, ProjectionIndex index);
	static unique_ptr<ParsedExpression> SearchedCaseGroupKey(const ParsedExpression &expr);

	unique_ptr<ParsedExpression> BindAlias(idx_t index);
	optional_ptr<expression_map_t<ProjectionIndex>> GetVolatileAggregateMap();

	void SetExpressionIsVolatile(idx_t index);
	void SetExpressionHasSubquery(idx_t index);

	bool AliasHasSubquery(idx_t index) const;

	void AddExpandedColumn(idx_t expand_count);
	void AddRegularColumn();
	ProjectionIndex GetFinalIndex(idx_t index) const;

private:
	friend class SelectAggregateBindingScope;
	optional_idx aggregate_select_index;
	idx_t aggregate_occurrence = 0;
	//! Per-occurrence maps let alias expansion reuse its original aggregate evaluation.
	unordered_map<idx_t, vector<expression_map_t<ProjectionIndex>>> volatile_alias_aggregates;
	//! The set of referenced aliases
	unordered_set<idx_t> referenced_aliases;
	//! The set of expressions that is volatile
	unordered_set<idx_t> volatile_expressions;
	//! The set of expressions that contains a subquery
	unordered_set<idx_t> subquery_expressions;
	//! Column indices after expansion of Expanded expressions (e.g. UNNEST(STRUCT) clauses)
	vector<ProjectionIndex> expanded_column_indices;
};

class SelectAggregateBindingScope {
public:
	SelectAggregateBindingScope(SelectBindState &state, idx_t select_index);
	~SelectAggregateBindingScope();
	SelectAggregateBindingScope(const SelectAggregateBindingScope &) = delete;
	SelectAggregateBindingScope &operator=(const SelectAggregateBindingScope &) = delete;

private:
	SelectBindState &state;
	optional_idx previous_index;
	idx_t previous_occurrence;
};

} // namespace duckdb
