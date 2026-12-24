#include "join_rules.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/operator/join/physical_nested_loop_join.hpp"
#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"

namespace duckdb {
namespace cbo {
using Impl = NativePhysicalImplementation;
using Logical = LogicalOperatorType;
static bool IsColumnJoinCondition(const JoinCondition &condition) {
	return condition.IsComparison() && condition.GetLHS().GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
	       condition.GetRHS().GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF;
}

static bool SupportsExpressionKey(const LogicalComparisonJoin &join, const JoinCondition &condition,
                                  NativePhysicalImplementation implementation) {
	if (!condition.IsComparison()) {
		return false;
	}
	if (join.join_type == JoinType::MARK) {
		// Keep the null-safe grouping prefix intact. Only the final scalar key contributes to UNKNOWN.
		if (join.conditions.size() != join.mark_types.size() + 1 || &condition != &join.conditions.back() ||
		    condition.GetLHS().GetReturnType().IsNested() || condition.GetRHS().GetReturnType().IsNested()) {
			return false;
		}
		if (!join.mark_types.empty() && condition.GetComparisonType() != ExpressionType::COMPARE_EQUAL) {
			return false;
		}
	}
	// Hash joins evaluate comparison keys on their own inputs. Admission separately requires an equality key.
	const bool hash = implementation == Impl::HASH_JOIN && join.join_type != JoinType::MARK;
	const bool asof = implementation == Impl::ASOF_JOIN || implementation == Impl::ASOF_LOOP_JOIN;
	switch (condition.GetComparisonType()) {
	case ExpressionType::COMPARE_EQUAL:
	case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
		if (!asof && implementation != Impl::HASH_JOIN && implementation != Impl::RECURSIVE_KEY_JOIN &&
		    !(implementation == Impl::DELIM_HASH_JOIN && join.join_type == JoinType::MARK &&
		      !join.mark_types.empty())) {
			return false;
		}
		break;
	case ExpressionType::COMPARE_NOTEQUAL:
	case ExpressionType::COMPARE_DISTINCT_FROM:
		if (!hash && (implementation != Impl::NESTED_LOOP_JOIN || join.conditions.size() != 1)) {
			return false;
		}
		break;
	case ExpressionType::COMPARE_LESSTHAN:
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
	case ExpressionType::COMPARE_GREATERTHAN:
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		// A reordered tail expression can be evaluated per matching pair instead of per input.
		if (!hash && !asof && implementation != Impl::NESTED_LOOP_JOIN &&
		    !(implementation == Impl::PIECEWISE_MERGE_JOIN && join.conditions.size() == 1) &&
		    !(implementation == Impl::IE_JOIN && join.conditions.size() == 2)) {
			return false;
		}
		break;
	default:
		return false;
	}
	auto &left = condition.GetLHS();
	auto &right = condition.GetRHS();
	// Binding has already applied collation functions to both sides. Check the resulting key types.
	if (left.GetReturnType() != right.GetReturnType() || ExpressionBarrier::Contains(left) ||
	    ExpressionBarrier::Contains(right)) {
		return false;
	}
	// Inner hash equality keys run on their original inputs. Reordering still requires non-throwing keys.
	if (hash && join.join_type == JoinType::INNER && condition.GetComparisonType() == ExpressionType::COMPARE_EQUAL) {
		return !left.IsVolatile() && !right.IsVolatile() && !left.HasSubquery() && !right.HasSubquery();
	}
	return !ExpressionBarrier::Required(left) && !ExpressionBarrier::Required(right);
}

const char *RejectBlockwise(const LogicalOperator &op, idx_t count) {
	if (count != 2 || (op.type != Logical::LOGICAL_ANY_JOIN && op.type != Logical::LOGICAL_COMPARISON_JOIN)) {
		return "Native physical implementation does not match logical operator";
	}
	const auto type = op.Cast<LogicalJoin>().join_type;
	if (type == JoinType::INVALID || type == JoinType::MARK || type == JoinType::SINGLE ||
	    type == JoinType::RIGHT_SEMI || type == JoinType::RIGHT_ANTI) {
		return "Unsupported native blockwise join type";
	}
	if (op.type == Logical::LOGICAL_ANY_JOIN) {
		const auto &condition = op.Cast<LogicalAnyJoin>().condition;
		if (!condition || condition->GetReturnType() != LogicalType::BOOLEAN) {
			return "Native ANY join requires a boolean condition";
		}
	}
	return op.type == Logical::LOGICAL_ANY_JOIN ? nullptr : RejectComparison(op, count, Impl::BLOCKWISE_NL_JOIN);
}
const char *RejectAsOf(const LogicalOperator &op, idx_t count, Impl implementation) {
	if (count != 2 || op.type != Logical::LOGICAL_ASOF_JOIN) {
		return "Native physical implementation does not match logical operator";
	}
	auto &join = op.Cast<LogicalComparisonJoin>();
	if (!join.duplicate_eliminated_columns.empty() || !join.mark_types.empty() ||
	    (join.join_type != JoinType::INNER && join.join_type != JoinType::LEFT && join.join_type != JoinType::RIGHT &&
	     join.join_type != JoinType::OUTER)) {
		return "Unsupported native ASOF shape";
	}
	if (implementation == Impl::ASOF_LOOP_JOIN && !SupportsAsOfLoopJoin(join)) {
		return "Unsupported inverse ASOF loop";
	}
	idx_t ranges = 0;
	for (auto &condition : join.conditions) {
		if (!condition.IsComparison() && implementation == Impl::ASOF_LOOP_JOIN &&
		    condition.GetJoinExpression().GetReturnType() == LogicalType::BOOLEAN) {
			continue;
		}
		if ((!IsColumnJoinCondition(condition) && !SupportsExpressionKey(join, condition, implementation)) ||
		    !condition.GetLHS().GetReturnType().EqualsIncludingCollation(condition.GetRHS().GetReturnType())) {
			return "ASOF requires safe comparison keys of matching types";
		}
		switch (condition.GetComparisonType()) {
		case ExpressionType::COMPARE_EQUAL:
		case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
			break;
		case ExpressionType::COMPARE_GREATERTHAN:
		case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		case ExpressionType::COMPARE_LESSTHAN:
		case ExpressionType::COMPARE_LESSTHANOREQUALTO:
			ranges++;
			break;
		default:
			return "Unsupported ASOF comparison";
		}
	}
	if (ranges != 1) {
		return "ASOF requires one range key";
	}
	return nullptr;
}
const char *RejectComparison(const LogicalOperator &op, idx_t count, Impl implementation) {
	const bool delim = implementation == Impl::DELIM_HASH_JOIN;
	if (count != 2 || op.type != (delim ? Logical::LOGICAL_DELIM_JOIN : Logical::LOGICAL_COMPARISON_JOIN)) {
		return "Native physical implementation does not match logical operator";
	}

	const bool hash = delim || implementation == Impl::HASH_JOIN;
	auto &join = op.Cast<LogicalComparisonJoin>();
	if (join.join_type == JoinType::INVALID || join.conditions.empty() ||
	    delim == join.duplicate_eliminated_columns.empty()) {
		return "Native comparison join has missing conditions or inconsistent Delim state";
	}
	for (auto &key : join.duplicate_eliminated_columns) {
		if (key->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return "Native Delim requires bound producer columns";
		}
	}
	for (auto &condition : join.conditions) {
		if (hash && join.join_type != JoinType::MARK && !condition.IsComparison() &&
		    condition.GetJoinExpression().GetReturnType() == LogicalType::BOOLEAN) {
			continue;
		}
		if (!IsColumnJoinCondition(condition) && !SupportsExpressionKey(join, condition, implementation)) {
			return "Unsupported native comparison join key";
		}
		if ((implementation == Impl::PIECEWISE_MERGE_JOIN || implementation == Impl::IE_JOIN) &&
		    !condition.GetLHS().GetReturnType().EqualsIncludingCollation(condition.GetRHS().GetReturnType())) {
			return "Native range join requires matching key types";
		}
	}
	if (join.join_type == JoinType::MARK && !join.mark_types.empty()) {
		if (!hash || join.mark_types.size() > join.conditions.size() ||
		    join.conditions.size() - join.mark_types.size() > 1) {
			return "Native MARK metadata requires hash keys with at most one quantified comparison";
		}
		for (idx_t i = 0; i < join.mark_types.size(); i++) {
			auto &condition = join.conditions[i];
			if (condition.GetComparisonType() != ExpressionType::COMPARE_NOT_DISTINCT_FROM ||
			    !condition.GetLHS().GetReturnType().EqualsIncludingCollation(join.mark_types[i]) ||
			    !condition.GetRHS().GetReturnType().EqualsIncludingCollation(join.mark_types[i])) {
				return "Native MARK metadata requires matching null-safe key types";
			}
		}
		if (join.conditions.size() > join.mark_types.size()) {
			auto &condition = join.conditions.back();
			if (!condition.GetLHS().GetReturnType().EqualsIncludingCollation(condition.GetRHS().GetReturnType())) {
				return "Native quantified MARK requires matching comparison types";
			}
			switch (condition.GetComparisonType()) {
			case ExpressionType::COMPARE_EQUAL:
			case ExpressionType::COMPARE_NOTEQUAL:
			case ExpressionType::COMPARE_LESSTHAN:
			case ExpressionType::COMPARE_LESSTHANOREQUALTO:
			case ExpressionType::COMPARE_GREATERTHAN:
			case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
				break;
			default:
				return "Unsupported native quantified MARK comparison";
			}
		}
	}
	idx_t range_count = 0;
	if (implementation == Impl::RECURSIVE_KEY_JOIN) {
		if (join.join_type != JoinType::INNER || !join.HasEquality(range_count)) {
			return "Recursive probe requires an inner equality join";
		}
		// The probe emits mapped columns, but residuals reference the full concatenated inputs.
		if (!join.left_projection_map.empty() || !join.right_projection_map.empty()) {
			for (auto &condition : join.conditions) {
				const auto comparison = condition.GetComparisonType();
				if (comparison != ExpressionType::COMPARE_EQUAL &&
				    comparison != ExpressionType::COMPARE_NOT_DISTINCT_FROM) {
					return "Projected recursive probe cannot apply residual predicates";
				}
			}
		}
	}
	if (hash && !join.HasEquality(range_count)) {
		return "Native physical hash join recipe requires equality";
	}
	if (implementation == Impl::IE_JOIN) {
		join.HasEquality(range_count);
		if (range_count < 2 || join.join_type == JoinType::SINGLE || join.join_type == JoinType::RIGHT_SEMI ||
		    join.join_type == JoinType::RIGHT_ANTI) {
			return "Native IEJoin requires two range keys and a supported join type";
		}
	}
	if (implementation == Impl::PIECEWISE_MERGE_JOIN) {
		if (join.join_type == JoinType::SINGLE || join.join_type == JoinType::RIGHT_ANTI ||
		    join.HasEquality(range_count) || !range_count ||
		    (join.conditions.size() > 1 &&
		     (join.join_type == JoinType::MARK || join.join_type == JoinType::SEMI ||
		      join.join_type == JoinType::ANTI || join.join_type == JoinType::RIGHT_SEMI))) {
			return "Unsupported native piecewise merge join";
		}
	}
	if (implementation == Impl::NESTED_LOOP_JOIN) {
		if (join.join_type == JoinType::SEMI || join.join_type == JoinType::ANTI || join.join_type == JoinType::MARK ||
		    join.join_type == JoinType::RIGHT_SEMI) {
			for (auto &condition : join.conditions) {
				auto type = condition.GetLHS().GetReturnType().InternalType();
				if (condition.GetComparisonType() == ExpressionType::COMPARE_NOT_DISTINCT_FROM &&
				    type != PhysicalType::STRUCT && type != PhysicalType::LIST && type != PhysicalType::ARRAY) {
					return "Native scalar nested loop mark kernel does not support null-safe equality";
				}
			}
		}
		if (join.join_type == JoinType::SINGLE || join.join_type == JoinType::RIGHT_ANTI ||
		    (join.join_type == JoinType::MARK && join.conditions.size() != 1) ||
		    !duckdb::PhysicalNestedLoopJoin::IsSupported(join.conditions, join.join_type)) {
			return "Unsupported native physical nested loop join recipe";
		}
	}
	return nullptr;
}
} // namespace cbo
} // namespace duckdb
