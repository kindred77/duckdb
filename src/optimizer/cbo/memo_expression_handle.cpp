#include "duckdb/optimizer/cbo/memo_expression_handle.hpp"
#include "duckdb/optimizer/cbo/search_scheduler.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"

namespace duckdb {

MemoExpressionHandle::MemoExpressionHandle(const Memo &memo_p, GroupId group_p, GroupExpressionId expression_p,
                                           SearchBudget &budget_p)
    : memo(memo_p), group(group_p), expression(expression_p), budget(budget_p),
      properties(memo.GetLogicalPropertiesVersion(group)) {
}

optional<MemoExpressionHandle> MemoExpressionHandle::Attach(const Memo &memo, GroupId group,
                                                            GroupExpressionId expression, SearchBudget &budget,
                                                            optional_ptr<InputProgress> progress) {
	if (!memo.IsLogicalExpression(expression) ||
	    memo.ResolveGroup(group) != memo.ResolveGroup(memo.GetExpressionGroup(expression))) {
		throw InternalException("Memo property handle requires a logical member of the requested group");
	}
	MemoExpressionHandle result(memo, group, expression, budget);
	struct Incomplete {};
	auto work = [&]() {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			throw Incomplete();
		}
	};
	try {
		work();
		auto &snapshot = memo.GetOperatorSnapshot(expression);
		auto &children = memo.GetChildGroups(expression);
		auto &expected = snapshot.GetChildOutputTypes();
		if (progress && (progress->revision != memo.GetRevision() || progress->expression != expression ||
		                 progress->group != group)) {
			*progress = InputProgress();
			progress->revision = memo.GetRevision();
			progress->expression = expression;
			progress->group = group;
		}
		optional<MemoSlotMapping> local;
		auto &mapping = progress ? progress->mapping : local;
		auto get_mapping = [&](GroupId from, GroupId to) -> const MemoSlotMapping & {
			if (!mapping) {
				mapping = memo.GetSlotMapping(from, to, work, progress ? &progress->walk : nullptr);
			}
			return *mapping;
		};
		idx_t first_child = 0, first_column = 0;
		auto &child = progress ? progress->child : first_child;
		auto &column = progress ? progress->column : first_column;
		for (; child < children.size(); child++) {
			work();
			const auto canonical = memo.ResolveGroup(children[child]);
			const auto &slots = get_mapping(children[child], canonical);
			auto layout = memo.GetOutputLayout(canonical, work);
			if (layout.GetColumnCount() != expected[child].size()) {
				throw InternalException("Memo property child output type or position changed");
			}
			for (; column < layout.GetColumnCount(); column++) {
				work();
				if (!layout.GetType(slots.GetTarget(column)).EqualsIncludingCollation(expected[child][column])) {
					throw InternalException("Memo property child output type or position changed");
				}
			}
			mapping = nullopt;
			column = 0;
		}
		const auto &output_mapping = get_mapping(group, memo.GetExpressionGroup(expression));
		if (!output_mapping.IsIdentity()) {
			auto &bindings = snapshot.GetOutputBindings();
			shared_ptr<vector<ColumnBinding>> temporary;
			auto &outputs = progress ? progress->reordered : temporary;
			if (!outputs) {
				outputs = make_shared_ptr<vector<ColumnBinding>>();
				outputs->reserve(output_mapping.GetColumnCount());
			}
			while (outputs->size() < output_mapping.GetColumnCount()) {
				work();
				outputs->push_back(bindings.at(output_mapping.GetTarget(outputs->size())));
			}
			result.outputs = outputs;
		}
	} catch (const Incomplete &) {
		return nullopt;
	}
	result.CheckCurrent();
	return result;
}

void MemoExpressionHandle::CheckCurrent() const {
	if (!(properties == memo.GetLogicalPropertiesVersion(group))) {
		throw InternalException("Memo changed during attached property derivation");
	}
}

const LogicalOperator &MemoExpressionHandle::GetOperator() const {
	CheckCurrent();
	return memo.GetOperatorSnapshot(expression).GetOperator();
}

const vector<ColumnBinding> &MemoExpressionHandle::GetOutputBindings() const {
	CheckCurrent();
	// Only reordered layouts own a separate binding vector.
	return outputs ? *outputs : memo.GetOperatorSnapshot(expression).GetOutputBindings();
}

const vector<vector<ColumnBinding>> &MemoExpressionHandle::GetChildBindings() const {
	CheckCurrent();
	return memo.GetOperatorSnapshot(expression).GetChildOutputBindings();
}

GroupId MemoExpressionHandle::GetChildGroup(idx_t child) const {
	CheckCurrent();
	return memo.GetChildGroups(expression).at(child);
}

optional<CommonSubExpressionAnalysis>
MemoExpressionHandle::AnalyzeCommonSubExpressions(optional_ptr<InputProgress> progress) const {
	const auto &op = GetOperator();
	const auto &inputs = GetChildBindings();
	if (inputs.size() != 1) {
		return CommonSubExpressionAnalysis();
	}
	struct Incomplete {};
	const auto checkpoint = [&]() {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			throw Incomplete();
		}
	};
	try {
		auto result = CommonSubExpressionOptimizer::Analyze(op, inputs[0], memo.GetMaximumDepth(), checkpoint,
		                                                    progress ? &progress->index : nullptr);
		CheckCurrent();
		return result;
	} catch (const Incomplete &) {
		return nullopt;
	}
}

unique_ptr<Expression> MemoExpressionHandle::MapChildColumn(idx_t child, const BoundColumnRefExpression &column,
                                                            bool exact_collation) const {
	CheckCurrent();
	auto &snapshot = memo.GetOperatorSnapshot(expression);
	auto &bindings = snapshot.GetChildOutputBindings().at(child);
	auto &types = snapshot.GetChildOutputTypes().at(child);
	for (idx_t slot = 0; slot < bindings.size(); slot++) {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			return nullptr;
		}
		if (!column.Depth() && bindings[slot] == column.Binding() && types[slot] == column.GetReturnType() &&
		    (!exact_collation || types[slot].EqualsIncludingCollation(column.GetReturnType()))) {
			return column.WithBinding(memo.GetOriginalOutputBindings(GetChildGroup(child)).at(slot));
		}
	}
	return nullptr;
}

} // namespace duckdb
