#pragma once

#include "duckdb/common/typed_index.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/optimizer/cbo/native_operator_view.hpp"

namespace duckdb {

struct GroupId : public TypedIndex<GroupId> {
	using TypedIndex::TypedIndex;
};

struct GroupExpressionId : public TypedIndex<GroupExpressionId> {
	using TypedIndex::TypedIndex;
};

class Memo {
public:
	explicit Memo(idx_t maximum_depth = 1000);
	GroupId Import(unique_ptr<LogicalOperator> plan);
	GroupId Insert(unique_ptr<NativeOperatorSnapshot> snapshot, vector<GroupId> children);
	void Merge(GroupId left, GroupId right, vector<idx_t> right_to_left_slots = {});
	GroupId Canonical(GroupId group) const;
	vector<idx_t> OutputSlots(GroupId group) const;
	vector<ColumnBinding> OutputBindings(GroupId group) const;
	unique_ptr<LogicalOperator> Materialize(GroupId group) const;
	vector<GroupExpressionId> Expressions(GroupId group) const;
	idx_t GroupCount() const;
	idx_t ExpressionCount() const;
	idx_t Version() const;

private:
	struct Group {
		GroupId parent;
		vector<idx_t> parent_slots;
		vector<ColumnBinding> original_bindings;
		vector<LogicalType> types;
	};
	struct GroupExpression {
		GroupId group;
		unique_ptr<NativeOperatorSnapshot> snapshot;
		vector<GroupId> children;
		idx_t occurrence;
	};
	GroupId ImportInternal(unique_ptr<LogicalOperator> plan, idx_t depth);
	GroupId InsertInternal(unique_ptr<NativeOperatorSnapshot> snapshot, vector<GroupId> children);
	unique_ptr<LogicalOperator> Normalize(const GroupExpression &expression) const;
	hash_t Hash(const GroupExpression &expression) const;
	bool Equals(const GroupExpression &left, const GroupExpression &right) const;
	unique_ptr<LogicalOperator> Build(GroupId group, idx_t depth) const;
	void ValidateTree(const LogicalOperator &node, idx_t depth) const;
	void CheckDepth(idx_t depth) const;
	bool Reaches(GroupId from, GroupId target, vector<bool> &visited, idx_t depth) const;
	void Union(GroupId left, GroupId right, const vector<idx_t> &mapping);
	void RebuildIndex();
	vector<idx_t> Occurrences(GroupId group, idx_t depth) const;

private:
	vector<unique_ptr<Group>> groups;
	vector<unique_ptr<GroupExpression>> expressions;
	unordered_map<hash_t, vector<GroupExpressionId>> index;
	idx_t maximum_depth;
	idx_t version = 0;
};

} // namespace duckdb
