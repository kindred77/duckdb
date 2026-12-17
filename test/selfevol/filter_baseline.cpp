#include "catch.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "test_helpers.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <random>

using namespace duckdb;

namespace {
using Row = std::array<int32_t, 6>;
using Clock = std::chrono::steady_clock;
enum class Mode { NATIVE, SHORT_CIRCUIT, EAGER, COPY_SHORT, COPY_EAGER };

int Pattern(const Row &row) {
	return (row[0] < row[1]) * 4 + (row[2] >= row[3]) * 2 + (row[4] == row[5]);
}

unique_ptr<Expression> MakePredicate(ClientContext &context) {
	vector<unique_ptr<Expression>> terms;
	for (auto type : {ExpressionType::COMPARE_LESSTHAN, ExpressionType::COMPARE_GREATERTHANOREQUALTO,
	                  ExpressionType::COMPARE_EQUAL}) {
		auto slot = terms.size() * 2;
		terms.push_back(BoundComparisonExpression::CreateOnColumns(context, type, LogicalType::INTEGER, slot,
		                                                           LogicalType::INTEGER, slot + 1));
	}
	return BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(terms));
}

template <bool EAGER, class Column>
idx_t SelectRows(const Column &a, const Column &b, const Column &c, const Column &d, const Column &e, const Column &f,
                 idx_t count, SelectionVector &out) {
	idx_t hits = 0;
	for (idx_t i = 0; i < count; i++) {
		if (EAGER) {
			bool keep = (a[i] < b[i]) & (c[i] >= d[i]) & (e[i] == f[i]);
			out.set_index(hits, i);
			hits += keep;
		} else if (a[i] < b[i] && c[i] >= d[i] && e[i] == f[i]) {
			out.set_index(hits++, i);
		}
	}
	return hits;
}

struct Input {
	VectorIterator<int32_t> values;
	explicit Input(Vector &column) : values(column.Values<int32_t>()) {
		if (values.CanHaveNull()) {
			throw InternalException("Expected all-valid benchmark input");
		}
	}
	int32_t operator[](idx_t row) const {
		return values[row].GetValue();
	}
};

struct Fixture {
	unique_ptr<Expression> predicate;
	ExpressionExecutor executor;
	SelectionVector sel;
	vector<int32_t> scratch;
	explicit Fixture(ClientContext &context)
	    : predicate(MakePredicate(context)), executor(context, *predicate), sel(STANDARD_VECTOR_SIZE),
	      scratch(6 * STANDARD_VECTOR_SIZE) {
	}

	idx_t Execute(DataChunk &chunk, Mode mode) {
		if (mode == Mode::NATIVE) {
			return executor.SelectExpression(chunk, sel);
		}
		auto &v = chunk.data;
		Input a(v[0]), b(v[1]), c(v[2]), d(v[3]), e(v[4]), f(v[5]);
		auto n = chunk.size();
		if (mode == Mode::SHORT_CIRCUIT) {
			return SelectRows<false>(a, b, c, d, e, f, n, sel);
		}
		if (mode == Mode::EAGER) {
			return SelectRows<true>(a, b, c, d, e, f, n, sel);
		}
		// Stage the same six columns for the proposed contiguous-input ABI.
		const Input *inputs[] = {&a, &b, &c, &d, &e, &f};
		int32_t *cols[6];
		for (idx_t k = 0; k < 6; k++) {
			cols[k] = scratch.data() + k * STANDARD_VECTOR_SIZE;
			for (idx_t i = 0; i < n; i++) {
				cols[k][i] = (*inputs[k])[i];
			}
		}
		if (mode == Mode::COPY_SHORT) {
			return SelectRows<false>(cols[0], cols[1], cols[2], cols[3], cols[4], cols[5], n, sel);
		}
		return SelectRows<true>(cols[0], cols[1], cols[2], cols[3], cols[4], cols[5], n, sel);
	}
};

void Measure(ClientContext &context, const string &order, idx_t domain) {
	Fixture fixture(context);
	std::mt19937 rng(42);
	vector<unique_ptr<DataChunk>> chunks;
	idx_t total = 0;
	for (idx_t block = 0; block < 129; block++) {
		vector<Row> rows(block == 128 ? 17 : STANDARD_VECTOR_SIZE);
		for (auto &row : rows) {
			for (auto &value : row) {
				value = static_cast<int32_t>(rng() % 1024);
			}
			row[4] %= static_cast<int32_t>(domain);
			row[5] %= static_cast<int32_t>(domain);
		}
		if (order == "grouped" || (order == "drift" && block >= 64)) {
			std::stable_sort(rows.begin(), rows.end(),
			                 [](const Row &x, const Row &y) { return Pattern(x) < Pattern(y); });
		} else if (order == "reverse") {
			std::reverse(rows.begin(), rows.end());
		}
		auto chunk = make_uniq<DataChunk>();
		chunk->Initialize(context, vector<LogicalType>(6, LogicalType::INTEGER));
		for (idx_t k = 0; k < 6; k++) {
			auto writer = FlatVector::Writer<int32_t>(chunk->data[k], rows.size());
			for (auto &row : rows) {
				writer.WriteValue(row[k]);
			}
		}
		chunk->CheckCardinality(rows.size());
		vector<idx_t> expected;
		for (idx_t i = 0; i < rows.size(); i++) {
			if (Pattern(rows[i]) == 7) {
				expected.push_back(i);
			}
		}
		for (auto mode : {Mode::NATIVE, Mode::SHORT_CIRCUIT, Mode::EAGER, Mode::COPY_SHORT, Mode::COPY_EAGER}) {
			REQUIRE(fixture.Execute(*chunk, mode) == expected.size());
			for (idx_t i = 0; i < expected.size(); i++) {
				if (fixture.sel.get_index(i) != expected[i]) {
					FAIL("Selection index mismatch");
				}
			}
		}
		total += expected.size();
		chunks.push_back(std::move(chunk));
	}
	const char *names[] = {"native", "short", "eager", "copy_short", "copy_eager"};
	// Warm up, then reverse each pass to balance run order.
	for (int pass = 0; pass <= 8; pass++) {
		for (int j = 0; j < 5; j++) {
			int arm = pass % 2 ? j : 4 - j;
			idx_t hits = 0;
			auto start = Clock::now();
			for (int repeat = 0; repeat < 8; repeat++) {
				for (auto &chunk : chunks) {
					hits += fixture.Execute(*chunk, static_cast<Mode>(arm));
				}
			}
			auto elapsed = std::chrono::duration<double, std::nano>(Clock::now() - start).count();
			REQUIRE(hits == 8 * total);
			if (pass) {
				std::printf("FILTER_SAMPLE,%s,%llu,%d,%s,%llu,%.5f\n", order.c_str(),
				            static_cast<unsigned long long>(domain), pass, names[arm],
				            static_cast<unsigned long long>(total),
				            elapsed / (8.0 * (128 * STANDARD_VECTOR_SIZE + 17)));
			}
		}
	}
}
} // namespace

TEST_CASE("Self evolution native filter baseline", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto setting = con.Query("SELECT current_setting('debug_enable_cbo')");
	REQUIRE_FALSE(setting->HasError());
	auto result = setting->Fetch();
	REQUIRE(result);
	REQUIRE_FALSE(result->data[0].Values<bool>()[0].GetValue());
	std::printf("FILTER_VECTOR_SIZE,%llu\n", static_cast<unsigned long long>(STANDARD_VECTOR_SIZE));
	for (auto order : {"random", "grouped", "reverse", "drift"}) {
		Measure(*con.context, order, 2);
	}
	Measure(*con.context, "random", 64);
	Measure(*con.context, "random", 1);
	std::fflush(stdout);
}
