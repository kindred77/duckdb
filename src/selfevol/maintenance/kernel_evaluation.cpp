#include "duckdb/selfevol/maintenance/kernel_evaluation.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <random>

namespace duckdb {
namespace selfevol {
namespace {
// Three comparisons on six different columns. For independent binary
// columns one strict, one inclusive and one equality yield 3/32 hits.
bool HasValidationCorpus(const Program &graph) {
	const auto &region = graph.GetRegion();
	if (!graph.IsInt32Conjunction() || region.constant_count || region.column_count != 6) {
		return false;
	}
	idx_t strict = 0, inclusive = 0, equal = 0;
	for (auto &node : region.nodes) {
		if (node.kind != SuboperatorType::COMPARE) {
			continue;
		}
		switch (node.operation) {
		case ExpressionType::COMPARE_EQUAL:
			++equal;
			break;
		case ExpressionType::COMPARE_LESSTHAN:
		case ExpressionType::COMPARE_GREATERTHAN:
			++strict;
			break;
		case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
			++inclusive;
			break;
		default:
			return false;
		}
	}
	return strict == 1 && inclusive == 1 && equal == 1;
}

unique_ptr<Expression> EvaluationPredicate(ClientContext &context, const Program &graph) {
	const auto &nodes = graph.GetRegion().nodes;
	vector<unique_ptr<Expression>> terms;
	for (auto &node : nodes) {
		if (node.kind != SuboperatorType::COMPARE) {
			continue;
		}
		auto left = nodes[node.inputs[0].index].slot;
		auto right = nodes[node.inputs[1].index].slot;
		terms.push_back(BoundComparisonExpression::CreateOnColumns(context, node.operation, LogicalType::INTEGER, left,
		                                                           LogicalType::INTEGER, right));
	}
	return BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(terms));
}
} // namespace

const HotFilter *SelectHotFilter(const WorkloadProfile &profile, MaintenanceReport &report) {
	const HotFilter *best = nullptr;
	report.observed_graphs = profile.Entries().size();
	for (auto &entry : profile.Entries()) {
		auto &work = entry.work;
		if (entry.version || work.executions < 2 || !work.eligible_ns || !work.rows) {
			continue;
		}
		const auto selectivity = double(work.hits) / work.rows;
		if (selectivity < 0.08 || selectivity > 0.11 || !HasValidationCorpus(entry.graph)) {
			++report.rejected_graphs;
			continue;
		}
		if (!best || work.eligible_ns > best->work.eligible_ns) {
			best = &entry;
		}
	}
	return best;
}

unique_ptr<CompiledFilter> EvaluateFilter(ClientContext &context, const HotFilter &hot, MaintenanceReport &report) {
	if (!HasValidationCorpus(hot.graph)) {
		report.status = MaintenanceStatus::UNSUPPORTED;
		return nullptr;
	}
	auto predicate = EvaluationPredicate(context, hot.graph);
	auto binding = FilterBinding::Lower(*predicate);
	if (!binding || !binding->Graph().Matches(hot.graph)) {
		report.status = MaintenanceStatus::UNSUPPORTED;
		return nullptr;
	}
	auto code = make_uniq<CompiledFilter>(std::move(*binding), true);
	ExpressionExecutor native(context, *predicate);
	SelectionVector reference(STANDARD_VECTOR_SIZE), result(STANDARD_VECTOR_SIZE);
	report.status = MaintenanceStatus::INVALID;
	double min_gain = 1;
	// Independent seeds, each in random and grouped order. All cases must pass.
	for (auto seed : {42, 907}) {
		for (bool grouped : {false, true}) {
			std::mt19937 rng(seed);
			using Row = std::array<int32_t, 6>;
			vector<Row> rows(STANDARD_VECTOR_SIZE);
			for (auto &r : rows) {
				for (auto &v : r) {
					v = int32_t(rng() % 2);
				}
			}
			if (grouped) {
				std::sort(rows.begin(), rows.end());
			}
			DataChunk input;
			input.Initialize(context, vector<LogicalType>(6, LogicalType::INTEGER));
			for (idx_t col = 0; col < 6; col++) {
				auto writer = FlatVector::Writer<int32_t>(input.data[col], rows.size());
				for (auto &row : rows) {
					writer.WriteValue(row[col]);
				}
			}
			input.CheckCardinality(rows.size());
			auto hits = native.SelectExpression(input, reference);
			if (code->TrySelect(input, result, true) != hits) {
				return nullptr;
			}
			for (idx_t i = 0; i < hits; i++) {
				if (reference.get_index(i) != result.get_index(i)) {
					return nullptr;
				}
			}
			constexpr idx_t repeats = 32;
			auto time = [&](bool fixed) {
				auto start = std::chrono::steady_clock::now();
				for (idx_t i = 0; i < repeats; i++) {
					auto count = fixed ? code->TrySelect(input, result, true).value()
					                   : native.SelectExpression(input, reference);
					if (count != hits) {
						throw InternalException("Inconsistent filter output");
					}
				}
				return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
			};
			double base = time(false);
			double compiled = time(true);
			compiled += time(true);
			base += time(false);
			report.validation_rows += 2 * repeats * rows.size();
			report.native_ns += base;
			report.fixed_ns += compiled;
			min_gain = std::min(min_gain, base > 0 ? 1 - compiled / base : 0.);
			for (idx_t col = 0; col < 6; col++) {
				auto data = FlatVector::GetData<int32_t>(input.data[col]);
				for (idx_t i = 0; i < rows.size(); i++) {
					if (data[i] != rows[i][col]) {
						return nullptr;
					}
				}
			}
		}
	}
	report.savings_ns = hot.work.eligible_ns * min_gain;
	return code;
}
} // namespace selfevol
} // namespace duckdb
