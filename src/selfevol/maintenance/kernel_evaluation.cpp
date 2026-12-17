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
unique_ptr<Expression> EvaluationPredicate(ClientContext &context) {
	vector<unique_ptr<Expression>> terms;
	for (auto type : {ExpressionType::COMPARE_LESSTHAN, ExpressionType::COMPARE_GREATERTHANOREQUALTO,
	                  ExpressionType::COMPARE_EQUAL}) {
		auto slot = terms.size() * 2;
		terms.push_back(BoundComparisonExpression::CreateOnColumns(context, type, LogicalType::INTEGER, slot,
		                                                           LogicalType::INTEGER, slot + 1));
	}
	return BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(terms));
}

unique_ptr<CompiledFilter> EvaluateFilter(ClientContext &context, const HotFilter &hot, MaintenanceReport &report) {
	auto predicate = EvaluationPredicate(context);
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
