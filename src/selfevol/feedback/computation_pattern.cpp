#include "duckdb/selfevol/feedback/computation_pattern.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include <algorithm>

namespace duckdb {
namespace selfevol {
namespace {
struct PatternBuilder {
	ComputationPattern result;
	std::array<idx_t, ComputationPattern::MAX_NODES> columns {};
	idx_t column_count = 0;

	void Visit(const Expression &expr, idx_t depth) {
		if (depth >= result.MAX_DEPTH || result.count == result.MAX_NODES) {
			result.truncated = true;
			return;
		}
		auto &node = result.nodes[result.count++];
		node = {expr.GetExpressionClass(), expr.GetExpressionType(), expr.GetReturnType().id(), 0, 0};
		switch (node.kind) {
		case ExpressionClass::BOUND_REF: {
			auto column = expr.Cast<BoundReferenceExpression>().Index();
			idx_t slot = 0;
			while (slot < column_count && columns[slot] != column) {
				slot++;
			}
			if (slot == column_count) {
				columns[column_count++] = column;
			}
			node.slot = static_cast<uint8_t>(slot);
			return;
		}
		case ExpressionClass::BOUND_CONSTANT:
			node.slot = expr.Cast<BoundConstantExpression>().GetValue().IsNull() ? 1 : 0;
			return;
		case ExpressionClass::BOUND_CONJUNCTION:
			Children(node, expr.Cast<BoundConjunctionExpression>().GetChildren(), depth);
			return;
		case ExpressionClass::BOUND_FUNCTION:
			if (BoundComparisonExpression::IsComparison(expr)) {
				Children(node, expr.Cast<BoundFunctionExpression>().GetChildren(), depth);
				return;
			}
			break;
		default:
			break;
		}
		result.opaque = true;
	}

	template <class T>
	void Children(PatternNode &node, const T &children, idx_t depth) {
		if (children.size() > result.MAX_NODES - result.count) {
			result.truncated = true;
			return;
		}
		node.children = static_cast<uint8_t>(children.size());
		for (auto &child : children) {
			Visit(*child, depth + 1);
			if (result.truncated) {
				return;
			}
		}
	}
};
} // namespace

ComputationPattern ComputationPattern::Describe(const Expression &expr) {
	PatternBuilder builder;
	builder.Visit(expr, 0);
	return builder.result;
}

bool ComputationPattern::Matches(const ComputationPattern &other) const {
	return count == other.count && opaque == other.opaque && truncated == other.truncated &&
	       rejection == other.rejection && std::equal(nodes.begin(), nodes.begin() + count, other.nodes.begin());
}

void PatternWork::Accumulate(const PatternWork &other) {
	work.Accumulate(other.work);
	timed_blocks += other.timed_blocks;
	timed_rows += other.timed_rows;
	sampled_ns += other.sampled_ns;
}

void PatternProfile::Merge(const ComputationPattern &pattern, idx_t version, const PatternWork &stats, bool query_end) {
	if (!stats.work.blocks) {
		return;
	}
	auto delta = stats;
	delta.work.executions = query_end ? 1 : 0;
	for (auto &entry : entries) {
		if (version == entry.version && pattern.Matches(entry.pattern)) {
			entry.stats.Accumulate(delta);
			return;
		}
	}
	if (entries.size() == CAPACITY) {
		// Overflow has no identity. Do not report worker or pattern counts as queries.
		delta.work.executions = 0;
		overflow.Accumulate(delta);
		return;
	}
	if (entries.empty()) {
		entries.reserve(CAPACITY);
	}
	entries.push_back({pattern, version, delta});
}

void PatternProfile::Publish(const PatternProfile &query) {
	for (auto &entry : query.entries) {
		Merge(entry.pattern, entry.version, entry.stats, true);
	}
	overflow.Accumulate(query.overflow);
}
} // namespace selfevol
} // namespace duckdb
