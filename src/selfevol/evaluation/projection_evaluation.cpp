#include "duckdb/selfevol/compiler/compiled_projection.hpp"
#include "duckdb/selfevol/program/projection_program.hpp"
#include "duckdb/selfevol/evaluation/projection_reference.hpp"
#include "duckdb/selfevol/lowering/projection_lowering.hpp"
#include "duckdb/selfevol/evaluation/kernel_evaluation.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/main/client_context.hpp"
#include <chrono>
#include <cmath>

namespace duckdb {
namespace selfevol {
void ReuseForecast::SetWindow(idx_t executions, uint64_t eligible_ns, std::optional<idx_t> limit) {
	layouts = {};
	observed_executions = executions;
	reuses = MinValue<idx_t>(executions, limit.value_or(executions));
	native_per_query_ns = executions ? double(eligible_ns) / double(executions) : 0;
	saved_per_query_ns = 0;
}

std::optional<double> MaintenanceReport::LayoutSavings(idx_t flat_rows, idx_t dictionary_rows) const {
	const idx_t requested[] = {flat_rows, dictionary_rows};
	double savings = 0;
	for (idx_t i = 0; i < forecast.layouts.size(); i++) {
		if (!requested[i]) {
			continue;
		}
		auto &sample = forecast.layouts[i];
		if (!forecast.observed_executions || !sample.native_ns || requested[i] > sample.rows ||
		    double(requested[i]) * forecast.observed_executions > double(sample.rows) * forecast.reuses) {
			return std::nullopt;
		}
		double fraction = 1;
		for (idx_t variant = 2 * i; variant < 2 * i + 2; variant++) {
			auto &calibration = diagnostic.calibration[variant];
			if (calibration.native_ns <= 0 || calibration.fixed_ns <= 0) {
				return std::nullopt;
			}
			fraction = MinValue<double>(fraction, 1 - calibration.fixed_ns / calibration.native_ns);
		}
		savings += double(sample.native_ns) * (double(requested[i]) / sample.rows) * fraction;
	}
	return savings;
}

double MaintenanceReport::EstimateProjection(double worst_fraction) {
	conservative_ns = forecast.Estimate(worst_fraction);
	if (!forecast.observed_executions || !forecast.reuses) {
		return conservative_ns;
	}
	auto &flat = forecast.layouts[0];
	auto &dict = forecast.layouts[1];
	auto total = double(flat.native_ns) + double(dict.native_ns);
	if (total <= 0 || std::abs(total - forecast.native_per_query_ns * forecast.observed_executions) > 0.5) {
		return conservative_ns;
	}
	auto scale = [&](idx_t rows) {
		if (forecast.reuses == forecast.observed_executions) {
			return rows;
		}
		double projected = double(rows) * forecast.reuses / forecast.observed_executions;
		return projected >= double(NumericLimits<idx_t>::Maximum()) ? idx_t(0) : idx_t(projected);
	};
	auto a = scale(flat.rows), b = scale(dict.rows);
	if ((flat.native_ns && !a) || (dict.native_ns && !b)) {
		return conservative_ns;
	}
	auto weighted = LayoutSavings(a, b);
	if (!weighted || *weighted > forecast.MaximumSavings()) {
		return conservative_ns;
	}
	forecast.saved_per_query_ns = *weighted / forecast.reuses;
	return *weighted;
}
double ReuseForecast::MaximumSavings() const {
	return native_per_query_ns * double(reuses);
}

double ReuseForecast::Estimate(double fraction) {
	saved_per_query_ns = native_per_query_ns * fraction;
	return saved_per_query_ns * double(reuses);
}

double ReuseForecast::GuardSavings(double gross_ns, double peer_ns_per_row, idx_t eligible_rows, double cost_ns) {
	// Weight a peer median as one extra observation. Independent evidence can veto but never promote.
	if (!observed_executions || !reuses || !eligible_rows || !std::isfinite(peer_ns_per_row) ||
	    !std::isfinite(gross_ns) || !std::isfinite(cost_ns)) {
		saved_per_query_ns = 0;
		return 0;
	}
	const auto peer = peer_ns_per_row * double(eligible_rows) * double(reuses) / double(observed_executions);
	if (!std::isfinite(peer)) {
		saved_per_query_ns = 0;
		return 0;
	}
	auto guarded = MinValue<double>(gross_ns, gross_ns + (peer - gross_ns) / (double(observed_executions) + 1));
	if (peer <= cost_ns) {
		guarded = MinValue<double>(guarded, cost_ns);
	}
	saved_per_query_ns = guarded / double(reuses);
	return guarded;
}

std::optional<idx_t> ReuseForecast::RequiredReuses(uint64_t cost_ns) const {
	if (!(saved_per_query_ns > 0)) {
		return std::nullopt;
	}
	auto threshold = double(cost_ns) / saved_per_query_ns;
	if (threshold >= double(NumericLimits<idx_t>::Maximum())) {
		return std::nullopt;
	}
	// Exactly matching the cost does not pass admission.
	return static_cast<idx_t>(threshold) + 1;
}

namespace {
void MakeProjectionBatch(DataChunk &input, bool nullable, bool indexed) {
	const auto count = STANDARD_VECTOR_SIZE;
	input.Reset();
	if (input.ColumnCount() == 1 && input.data[0].GetType() == LogicalType::VARCHAR) {
		auto size = indexed ? idx_t(8) : idx_t(count);
		{
			auto writer = FlatVector::Writer<string_t>(input.data[0], size);
			for (idx_t j = 0; j < size; j++) {
				if (nullable && j % 7 == 0) {
					writer.WriteNull();
				} else {
					writer.WriteStringRef(j % 4 == 0 ? string_t("amber") : string_t("blue"));
				}
			}
		}
		if (indexed) {
			SelectionVector sel(count);
			for (idx_t j = 0; j < count; j++) {
				sel.set_index(j, (j * 31) % size);
			}
			input.data[0].Slice(sel, count);
		}
		input.CheckCardinality(count);
		return;
	}
	if (input.ColumnCount() == 3 && input.data[2].GetType() == LogicalType::HUGEINT) {
		auto x = FlatVector::Writer<int64_t>(input.data[0], count);
		auto n = FlatVector::Writer<int64_t>(input.data[1], count);
		auto total = FlatVector::Writer<hugeint_t>(input.data[2], count);
		for (idx_t i = 0; i < count; i++) {
			if (nullable && i % 11 == 0) {
				x.WriteNull();
			} else {
				x.WriteValue(static_cast<int64_t>(i) - 1024);
			}
			if (nullable && i % 17 == 0) {
				n.WriteNull();
			} else {
				n.WriteValue(static_cast<int64_t>(i % 97));
			}
			if (nullable && i % 19 == 0) {
				total.WriteNull();
			} else {
				total.WriteValue(hugeint_t(static_cast<int64_t>(i * 7 % 4093) - 2000));
			}
		}
	} else if (input.ColumnCount() == 1 && input.data[0].GetType() == LogicalType::DOUBLE) {
		auto writer = FlatVector::Writer<double>(input.data[0], count);
		for (idx_t i = 0; i < count; i++) {
			if (nullable && i % 13 == 0) {
				writer.WriteNull();
			} else {
				writer.WriteValue(i == 1   ? std::numeric_limits<double>::quiet_NaN()
				                  : i == 2 ? std::numeric_limits<double>::infinity()
				                           : double(i * 257 % count) - 1023.5);
			}
		}
	} else if (input.data[0].GetType() == LogicalType::INTEGER) {
		if (input.ColumnCount() == 2) {
			auto right = FlatVector::Writer<double>(input.data[1], count);
			for (idx_t j = 0; j < count; j++) {
				if (nullable && j % 19 == 0) {
					right.WriteNull();
				} else {
					right.WriteValue(j == 3 ? std::numeric_limits<double>::quiet_NaN() : double(j) / 11);
				}
			}
		}
		auto writer = FlatVector::Writer<int32_t>(input.data[0], count);
		for (idx_t i = 0; i < count; i++) {
			if (nullable && i % 13 == 0) {
				writer.WriteNull();
			} else {
				writer.WriteValue(i == 1 ? INT32_MIN : i == 2 ? INT32_MAX : static_cast<int32_t>(i) - 1024);
			}
		}
	} else if (input.data[0].GetType() == LogicalType::DATE) {
		if (input.ColumnCount() == 2) {
			auto right = FlatVector::Writer<date_t>(input.data[1], count);
			for (idx_t i = 0; i < count; i++) {
				if (nullable && i % 13 == 0) {
					right.WriteNull();
				} else {
					right.WriteValue(i == 1 ? date_t::ninfinity() : date_t(static_cast<int32_t>(i) - 4096));
				}
			}
		}

		auto writer = FlatVector::Writer<date_t>(input.data[0], count);
		for (idx_t i = 0; i < count; i++) {
			if (nullable && i % 17 == 0) {
				writer.WriteNull();
			} else {
				writer.WriteValue(i == 1 ? date_t::infinity() : date_t(static_cast<int32_t>(i * 97 % 40000) - 20000));
			}
		}
	} else if (input.ColumnCount() == 1 && input.data[0].GetType() == LogicalType::BIGINT) {
		auto writer = FlatVector::Writer<int64_t>(input.data[0], count);
		for (idx_t i = 0; i < count; i++) {
			if (nullable && i % 13 == 0) {
				writer.WriteNull();
			} else {
				writer.WriteValue(i == 1   ? INT64_MIN
				                  : i == 2 ? INT64_MAX
				                           : static_cast<int64_t>(i * 257 % count) - 1024);
			}
		}
	} else {
		auto left = FlatVector::Writer<int64_t>(input.data[0], count);
		auto right = FlatVector::Writer<double>(input.data[1], count);
		for (idx_t i = 0; i < count; i++) {
			if (nullable && i % 13 == 0) {
				left.WriteNull();
			} else {
				left.WriteValue(static_cast<int64_t>(i) - 1024);
			}
			if (nullable && i % 17 == 0) {
				right.WriteNull();
			} else {
				right.WriteValue(static_cast<double>(i) / 7);
			}
		}
	}
	input.CheckCardinality(count);
	if (indexed) {
		SelectionVector sel(count);
		for (idx_t i = 0; i < count; i++) {
			sel.set_index(i, (i * 31) % (count / 2));
		}
		input.data[0].Slice(sel, count);
		if (input.ColumnCount() >= 2) {
			SelectionVector right(count);
			for (idx_t i = 0; i < count; i++) {
				right.set_index(i, (i * 17 + 3) % count);
			}
			input.data[1].Slice(right, count);
			if (input.ColumnCount() == 3) {
				input.data[2].Slice(sel, count);
			}
		}
	}
}
} // namespace

shared_ptr<const ProjectionKernel> EvaluateProjection(ClientContext &context, const HotFilter &hot,
                                                      MaintenanceReport &report,
                                                      const shared_ptr<JitPageBudget> &pages) {
	using Clock = std::chrono::steady_clock;
	auto start = Clock::now();
	unique_ptr<Expression> expr, second;
	vector<Value> constants;
	context.RunFunctionInTransaction([&] {
		if (ProjectionPrograms::Classify(hot.graph) == ProjectionKind::PAIRED_BANDS) {
			auto refs = ProjectionReference::ReferenceBands();
			expr = std::move(refs[0]);
			second = std::move(refs[1]);
		} else {
			expr = ProjectionReference::ReferenceExpression(context, hot.graph);
		}
		if (expr && hot.graph.GetRegion().constant_count) {
			vector<unique_ptr<Expression>> expressions;
			expressions.push_back(expr->Copy());
			if (second) {
				expressions.push_back(second->Copy());
			}
			auto binding = ProjectionLowering::Describe(context, expressions);
			if (!binding || !binding->Graph().Matches(hot.graph)) {
				expr.reset();
				return;
			}
			constants = std::move(binding->constants);
		}
	});
	if (!expr) {
		report.status = MaintenanceStatus::UNSUPPORTED;
		return nullptr;
	}
	// Even eliminating all measured work cannot repay preparation already spent.
	if (uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count()) >=
	    report.forecast.MaximumSavings()) {
		report.status = MaintenanceStatus::UNPROFITABLE;
		return nullptr;
	}
	auto compile_start = Clock::now();
	auto code = CompileProjection(hot.graph, pages);
	auto evaluation_start = Clock::now();
	report.compilation_ns =
	    std::chrono::duration_cast<std::chrono::nanoseconds>(evaluation_start - compile_start).count();
	ExpressionExecutor native(context, *expr);
	unique_ptr<ExpressionExecutor> other;
	if (second) {
		other = make_uniq<ExpressionExecutor>(context, *second);
	}
	KernelContract contract(hot.graph);

	vector<idx_t> slots;
	for (idx_t i = 0; i < contract.columns.size(); i++) {
		slots.push_back(i);
	}
	DataChunk input;
	input.Initialize(context, contract.columns);
	double fraction = 1;
	for (idx_t variant = 0; variant < report.diagnostic.calibration.size(); variant++) {
		auto validation_start = Clock::now();
		MakeProjectionBatch(input, variant & 1, variant & 2);
		Vector expected(contract.values.front()), actual(contract.values.front());
		unique_ptr<Vector> expected2, actual2;
		if (second) {
			expected2 = make_uniq<Vector>(contract.values.at(1));
			actual2 = make_uniq<Vector>(contract.values.at(1));
			other->ExecuteExpression(input, *expected2);
		}
		Vector flat(contract.values.front(), 0);
		flat.Reference(actual);
		native.ExecuteExpression(input, expected);
		auto project = [&] {
			if (actual.GetVectorType() != VectorType::FLAT_VECTOR) {
				actual.Reference(flat);
			}
			if (second) {
				return code->TryProjectBatch(input, slots, constants, {actual, *actual2});
			}
			return code->TryProjectBatch(input, slots, constants, {actual});
		};
		bool valid = constants.empty() ? code->Measure(input, slots, actual, report.diagnostic) : project();
		if (!valid || actual.size() != expected.size() || (second && actual2->size() != expected2->size())) {
			report.status = MaintenanceStatus::INVALID;
			return nullptr;
		}
		for (idx_t i = 0; i < expected.size(); i++) {
			if (second && !Value::NotDistinctFrom(expected2->GetValue(i), actual2->GetValue(i))) {
				report.status = MaintenanceStatus::INVALID;
				return nullptr;
			}
			auto lhs = expected.GetValue(i);
			auto rhs = actual.GetValue(i);
			if (lhs.IsNull() != rhs.IsNull() || (!lhs.IsNull() && lhs != rhs)) {
				report.status = MaintenanceStatus::INVALID;
				return nullptr;
			}
		}
		report.validation_rows += input.size();
		auto calibration_start = Clock::now();
		report.validation_ns +=
		    std::chrono::duration_cast<std::chrono::nanoseconds>(calibration_start - validation_start).count();
		double times[2] = {};
		for (idx_t arm : {0, 1, 1, 0}) {
			auto before = Clock::now();
			for (idx_t repeat = 0; repeat < 16; repeat++) {
				if (!arm) {
					native.ExecuteExpression(input, expected);
					if (second) {
						other->ExecuteExpression(input, *expected2);
					}
				} else if (!(constants.empty() ? code->TryProject(input, slots, actual) : project())) {
					report.status = MaintenanceStatus::INVALID;
					return nullptr;
				}
			}
			times[arm] += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - before).count();
		}
		report.calibration_ns +=
		    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - calibration_start).count();
		report.diagnostic.calibration[variant] = {times[0], times[1]};
		report.native_ns += times[0];
		report.fixed_ns += times[1];
		fraction = MinValue<double>(fraction, times[0] > 0 ? 1 - times[1] / times[0] : 0);
	}
	report.evaluation_ns =
	    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - evaluation_start).count();
	report.savings_ns = report.EstimateProjection(fraction);
	return code;
}
} // namespace selfevol
} // namespace duckdb
