#include "duckdb.hpp"
#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"

#include <chrono>
#include <iostream>

using namespace duckdb;
using Clock = std::chrono::steady_clock;

static void Measure(ClientContext &context, const string &shape, idx_t width, idx_t slice, idx_t round) {
	vector<unique_ptr<Expression>> children;
	for (idx_t i = 0; i < width; i++) {
		const bool valid = (shape == "first" && !i) || (shape == "last" && i + 1 == width);
		children.push_back(
		    make_uniq<BoundConstantExpression>(valid ? Value::INTEGER(42) : Value(LogicalType::INTEGER)));
	}
	unique_ptr<Expression> expr = make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_COALESCE,
	                                                                 LogicalType::INTEGER, std::move(children));
	StatisticsPropagator::ExpressionProgress progress;
	idx_t work = 0, stages = 0;
	Clock::time_point last;
	struct Stop {};
	const auto start = Clock::now();
	for (;;) {
		idx_t used = 0;
		StatisticsPropagator propagator(context, [&]() {
			if (slice && used == slice) {
				throw Stop();
			}
			used++;
			if (++work == width + 1) {
				last = Clock::now();
			}
		});
		if (++stages > width + 1) {
			throw InternalException("COALESCE did not converge");
		}
		try {
			auto stats = propagator.PropagateExpressionStatistics(expr, {}, slice ? &progress : nullptr);
			const auto end = Clock::now();
			auto &value = expr->Cast<BoundConstantExpression>().GetValue();
			if (!stats || !propagator.HasRemovedExpressions() || work != width + 1 ||
			    (shape == "nulls" ? !value.IsNull() : value != Value::INTEGER(42))) {
				throw InternalException("Unexpected COALESCE result");
			}
			std::cout << shape << '\t' << width << '\t' << slice << '\t' << round << '\t' << stages << '\t' << work
			          << '\t' << std::chrono::duration_cast<std::chrono::nanoseconds>(end - last).count() << '\t'
			          << std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count() << '\n';
			return;
		} catch (const Stop &) {
		}
	}
}

int main() {
	DuckDB db(nullptr);
	Connection con(db);
	auto result = con.Query("SET threads=1");
	if (result->HasError()) {
		result->ThrowError();
	}
	std::cout << "shape\twidth\tslice\tround\tstages\twork\ttail_ns\ttotal_ns\n";
	for (idx_t width : {512, 2048, 8192}) {
		for (const string shape : {"first", "last", "nulls"}) {
			for (idx_t slice : {0, 64}) {
				for (idx_t round = 0; round < 3; round++) {
					Measure(*con.context, shape, width, slice, round);
				}
			}
		}
	}
}
