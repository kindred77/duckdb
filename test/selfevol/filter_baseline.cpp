#include "catch.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"
#ifdef SELFEVOL_TEST_LLVM
#include "duckdb/selfevol/compiler/compiled_filter.hpp"
#endif
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/selfevol/runtime/int32_column_view.hpp"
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
enum class Mode {
	NATIVE,
	SHORT_CIRCUIT,
	EAGER,
	COPY_SHORT,
	COPY_EAGER,
	BORROW_SHORT,
	BORROW_EAGER,
	LLVM_SHORT,
	LLVM_EAGER
};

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
#ifdef SELFEVOL_TEST_LLVM
	unique_ptr<selfevol::CompiledFilter> compiled;
#endif
	unique_ptr<Expression> predicate;
	ExpressionExecutor executor;
	SelectionVector sel;
	vector<int32_t> scratch;
	explicit Fixture(ClientContext &context)
	    : predicate(MakePredicate(context)), executor(context, *predicate), sel(STANDARD_VECTOR_SIZE),
	      scratch(6 * STANDARD_VECTOR_SIZE) {
#ifdef SELFEVOL_TEST_LLVM
		auto program = selfevol::FilterBinding::Lower(*predicate);
		REQUIRE(program.has_value());
		auto start = Clock::now();
		compiled = make_uniq<selfevol::CompiledFilter>(std::move(*program));
		std::printf("LLVM_COMPILE_MS,%.4f\n", std::chrono::duration<double, std::milli>(Clock::now() - start).count());
#endif
	}

	idx_t Execute(DataChunk &chunk, Mode mode) {
		if (mode == Mode::NATIVE) {
			return executor.SelectExpression(chunk, sel);
		}
#ifdef SELFEVOL_TEST_LLVM
		if (mode == Mode::LLVM_SHORT || mode == Mode::LLVM_EAGER) {
			return compiled->TrySelect(chunk, sel, mode == Mode::LLVM_EAGER).value();
		}
#endif
		auto &v = chunk.data;
		if (mode == Mode::BORROW_SHORT || mode == Mode::BORROW_EAGER) {
			const int32_t *cols[6];
			for (idx_t k = 0; k < 6; k++) {
				auto view = selfevol::Int32ColumnView::TryBorrow(v[k], chunk.size());
				if (!view) {
					throw InternalException("Unexpected non-contiguous benchmark column");
				}
				cols[k] = view->data;
			}
			if (mode == Mode::BORROW_SHORT) {
				return SelectRows<false>(cols[0], cols[1], cols[2], cols[3], cols[4], cols[5], chunk.size(), sel);
			}
			return SelectRows<true>(cols[0], cols[1], cols[2], cols[3], cols[4], cols[5], chunk.size(), sel);
		}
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

#ifdef SELFEVOL_TEST_LLVM
void CheckBoundaries(ClientContext &context) {
	vector<unique_ptr<Expression>> terms;
	for (auto op : {ExpressionType::COMPARE_GREATERTHAN, ExpressionType::COMPARE_LESSTHANOREQUALTO}) {
		auto limit = op == ExpressionType::COMPARE_GREATERTHAN ? -1 : 1;
		terms.push_back(BoundComparisonExpression::Create(op,
		                                                  make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0),
		                                                  make_uniq<BoundConstantExpression>(Value::INTEGER(limit))));
	}
	REQUIRE_FALSE(selfevol::FilterBinding::Lower(*terms.front()).has_value());
	auto expr = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(terms));
	auto program = selfevol::FilterBinding::Lower(*expr);
	REQUIRE(program.has_value());
	REQUIRE(program->Columns().size() == 1);
	selfevol::CompiledFilter compiled(std::move(*program));
	DataChunk chunk;
	chunk.Initialize(context, {LogicalType::INTEGER});
	SelectionVector output(6), small(1);
	REQUIRE(compiled.TrySelect(chunk, output, true).value() == 0);
	{
		auto writer = FlatVector::Writer<int32_t>(chunk.data[0], 6);
		for (int32_t value : {INT32_MIN, -1, 0, 1, 2, INT32_MAX}) {
			writer.WriteValue(value);
		}
	}
	chunk.CheckCardinality(6);
	REQUIRE_FALSE(compiled.TrySelect(chunk, small, false).has_value());
	for (bool eager : {true, false}) {
		REQUIRE(compiled.TrySelect(chunk, output, eager).value() == 2);
		REQUIRE(output.get_index(0) == 2);
		REQUIRE(output.get_index(1) == 3);
	}
	FlatVector::ValidityMutable(chunk.data[0]).SetInvalid(0);
	REQUIRE_FALSE(compiled.TrySelect(chunk, output, true).has_value());
}
#endif

void CheckProgram(ClientContext &context) {
	using namespace selfevol;
	auto lower = [](idx_t first, idx_t second, int32_t floor, ExpressionType comparison) {
		vector<unique_ptr<Expression>> terms;
		terms.push_back(BoundComparisonExpression::Create(
		    comparison, make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, first),
		    make_uniq<BoundConstantExpression>(Value::INTEGER(floor))));
		terms.push_back(BoundComparisonExpression::Create(
		    ExpressionType::COMPARE_LESSTHAN, make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, second),
		    make_uniq<BoundConstantExpression>(Value::INTEGER(10))));
		auto expr = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(terms));
		return FilterBinding::Lower(*expr);
	};
	auto first = lower(0, 0, 0, ExpressionType::COMPARE_GREATERTHAN);
	auto swapped = lower(1, 1, 4, ExpressionType::COMPARE_GREATERTHAN);
	auto different = lower(0, 1, 0, ExpressionType::COMPARE_GREATERTHAN);
	auto inclusive = lower(0, 0, 0, ExpressionType::COMPARE_GREATERTHANOREQUALTO);
	REQUIRE(first.has_value());
	REQUIRE(swapped.has_value());
	REQUIRE(different.has_value());
	REQUIRE(inclusive.has_value());
	REQUIRE(first->Graph().Matches(swapped->Graph()));
	REQUIRE(first->Graph().Fingerprint() == swapped->Graph().Fingerprint());
	REQUIRE_FALSE(first->Graph().Matches(different->Graph()));
	REQUIRE_FALSE(first->Graph().Matches(inclusive->Graph()));
	REQUIRE_FALSE(lower(0, 0, 0, ExpressionType::COMPARE_NOTEQUAL).has_value());
	auto &nodes = first->Graph().GetRegion().nodes;
	REQUIRE(nodes.size() == 7);
	REQUIRE(first->Graph().Values().size() == 6);
	REQUIRE(first->Graph().Values()[0].type == LogicalType::INTEGER);
	REQUIRE(first->Graph().Values()[2].type == LogicalType::BOOLEAN);
	auto valid = [](vector<Suboperator> graph) {
		ProgramBuilder builder;
		for (auto &node : graph) {
			builder.Append(std::move(node));
		}
		return std::move(builder).Finish(2).has_value();
	};
	REQUIRE(valid(nodes));
	auto corrupt = nodes;
	corrupt[2].inputs[0] = {2};
	REQUIRE_FALSE(valid(corrupt));
	corrupt = nodes;
	corrupt[4].inputs[0] = {2};
	REQUIRE_FALSE(valid(corrupt));
	corrupt = nodes;
	corrupt[5].inputs[1] = corrupt[5].inputs[0];
	REQUIRE_FALSE(valid(corrupt));
	corrupt = nodes;
	corrupt[0].slot = 1;
	REQUIRE_FALSE(valid(corrupt));
	corrupt = nodes;
	corrupt.back().inputs.clear();
	REQUIRE_FALSE(valid(corrupt));
#ifdef SELFEVOL_TEST_LLVM
	DataChunk input;
	input.Initialize(context, {LogicalType::INTEGER, LogicalType::INTEGER});
	{
		auto a = FlatVector::Writer<int32_t>(input.data[0], 3);
		auto b = FlatVector::Writer<int32_t>(input.data[1], 3);
		for (auto v : {3, 0, 8}) {
			a.WriteValue(v);
		}
		for (auto v : {4, 6, 12}) {
			b.WriteValue(v);
		}
	}
	input.CheckCardinality(3);
	SelectionVector selected(3);
	unique_ptr<CompiledFilter> rebound;
	{
		CompiledFilter original(*first);
		REQUIRE_FALSE(original.Rebind(*different));
		REQUIRE_FALSE(original.Rebind(*inclusive));
		rebound = original.Rebind(*swapped);
		REQUIRE(rebound);
		REQUIRE(original.TrySelect(input, selected, true).value() == 2);
		REQUIRE(selected.get_index(0) == 0);
		REQUIRE(selected.get_index(1) == 2);
	}
	// The original binding and its compiled handle may expire before this one.
	for (bool eager : {true, false}) {
		REQUIRE(rebound->TrySelect(input, selected, eager).value() == 1);
		REQUIRE(selected.get_index(0) == 1);
	}
#endif
}

void Measure(ClientContext &context, const string &order, idx_t domain) {
	Fixture fixture(context);
#ifdef SELFEVOL_TEST_LLVM
	constexpr int arms = 9;
#else
	constexpr int arms = 7;
#endif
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
		auto view = selfevol::Int32ColumnView::TryBorrow(chunk->data[0], rows.size());
		REQUIRE(view.has_value());
		REQUIRE(view->data == FlatVector::GetData<int32_t>(chunk->data[0]));
		vector<idx_t> expected;
		for (idx_t i = 0; i < rows.size(); i++) {
			if (Pattern(rows[i]) == 7) {
				expected.push_back(i);
			}
		}
		for (int arm = 0; arm < arms; arm++) {
			auto mode = static_cast<Mode>(arm);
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
	const char *names[] = {"native",       "short",        "eager",      "copy_short", "copy_eager",
	                       "borrow_short", "borrow_eager", "llvm_short", "llvm_eager"};
	// Warm up, then reverse each pass to balance run order.
	for (int pass = 0; pass <= 8; pass++) {
		for (int j = 0; j < arms; j++) {
			int arm = pass % 2 ? j : arms - 1 - j;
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
	CheckProgram(*con.context);
	using selfevol::Int32ColumnView;
	Vector flat(LogicalType::INTEGER);
	{
		auto writer = FlatVector::Writer<int32_t>(flat, 2);
		writer.WriteValue(1);
		writer.WriteValue(2);
	}
	REQUIRE_FALSE(Int32ColumnView::TryBorrow(flat, 0).has_value());
	REQUIRE_FALSE(Int32ColumnView::TryBorrow(flat, 3).has_value());
	Vector constant(Value::INTEGER(5), count_t(1));
	REQUIRE_FALSE(Int32ColumnView::TryBorrow(constant, 1).has_value());
	Vector wrong(LogicalType::BIGINT);
	REQUIRE_FALSE(Int32ColumnView::TryBorrow(wrong, 2).has_value());
	SelectionVector selection(2);
	selection.set_index(0, 1);
	selection.set_index(1, 1);
	Vector dict(flat, selection, 2);
	REQUIRE_FALSE(Int32ColumnView::TryBorrow(dict, 2).has_value());
	FlatVector::ValidityMutable(flat).SetInvalid(1);
	REQUIRE_FALSE(Int32ColumnView::TryBorrow(flat, 2).has_value());
	std::printf("FILTER_VECTOR_SIZE,%llu\n", static_cast<unsigned long long>(STANDARD_VECTOR_SIZE));
	for (auto order : {"random", "grouped", "reverse", "drift"}) {
		Measure(*con.context, order, 2);
	}
	Measure(*con.context, "random", 64);
	Measure(*con.context, "random", 1);
#ifdef SELFEVOL_TEST_LLVM
	CheckBoundaries(*con.context);
#endif
	std::fflush(stdout);
}
