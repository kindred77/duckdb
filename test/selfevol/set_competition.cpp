#include "catch.hpp"
#include "yihudb_fixture.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/selfevol/feedback/filter_observation.hpp"
#include "duckdb/selfevol/maintenance/set_cost.hpp"
#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/selfevol/kernel/input/smallint_set_input.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <array>
#include <mutex>

using namespace duckdb;
using namespace duckdb::selfevol;

namespace {
using Timer = std::chrono::steady_clock;
double Elapsed(Timer::time_point start) {
	return std::chrono::duration<double, std::nano>(Timer::now() - start).count();
}
unique_ptr<Expression> PredicateFor(const vector<int16_t> &keys) {
	vector<unique_ptr<Expression>> terms;
	for (auto key : keys) {
		terms.push_back(BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL,
		                                                  make_uniq<BoundReferenceExpression>(LogicalType::SMALLINT, 0),
		                                                  make_uniq<BoundConstantExpression>(Value::SMALLINT(key))));
	}
	return BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR, std::move(terms));
}
vector<int16_t> Keys(idx_t arity) {
	vector<int16_t> keys;
	for (idx_t i = 0; i < arity; i++) {
		keys.push_back(static_cast<int16_t>(int(i) - 1));
	}
	return keys;
}
int Mode(std::optional<SetVariant> variant) {
	return variant ? 1 + int(*variant) : 0;
}

struct Calibration {
	ClientContext &context;
	unique_ptr<Expression> expr;
	ExpressionExecutor native;
	FilterBinding binding;
	SetCostModel model;
	vector<unique_ptr<CompiledFilter>> code;
	Calibration(ClientContext &ctx, idx_t arity)
	    : context(ctx), expr(PredicateFor(Keys(arity))), native(ctx, *expr),
	      binding(FilterBinding::Lower(*expr).value()), model(binding.Graph()) {
		for (auto v : {SetVariant::LINEAR, SetVariant::BITMAP, SetVariant::DICTIONARY_LOOKUP}) {
			auto start = Timer::now();
			code.push_back(make_uniq<CompiledFilter>(binding, true, v));
			std::printf("VAR_BUILD,%llu,%d,%.0f\n", (unsigned long long)arity, Mode(v), Elapsed(start));
		}
	}

	std::array<double, 4> Measure(idx_t rows, idx_t entries, idx_t shift, std::optional<bool> dense = {}) {
		DataChunk input;
		input.Initialize(context, {LogicalType::SMALLINT});
		auto &col = input.data[0];
		auto size = entries ? entries : rows;
		{
			auto writer = FlatVector::Writer<int16_t>(col, size);
			for (idx_t j = 0; j < size; j++) {
				int32_t value = dense.value_or(j % 2 != 0) ? int(j % binding.Constants().size()) - 1 : -int(j) - 10;
				writer.WriteValue(static_cast<int16_t>(value));
			}
		}
		if (entries) {
			if (!dense) {
				FlatVector::ValidityMutable(col).SetInvalid(entries - 1);
			}
			SelectionVector ids(rows);
			for (idx_t j = 0; j < rows; j++) {
				ids.set_index(j, (j * 37 + shift) % entries);
			}
			Vector dict(col, ids, rows);
			col.Reference(dict);
		}
		input.CheckCardinality(rows);
		SelectionVector expected(rows), output(rows);
		auto hits = native.SelectExpression(input, expected);
		idx_t arms = entries ? 4 : 3;
		for (idx_t arm = 1; arm <= code.size(); arm++) {
			auto selected = code[arm - 1]->TrySelect(input, output, true);
			if (arm >= arms) {
				REQUIRE_FALSE(selected.has_value());
				continue;
			}
			REQUIRE(selected == hits);
			for (idx_t j = 0; j < hits; j++) {
				REQUIRE(expected.get_index(j) == output.get_index(j));
			}
		}
		std::array<vector<double>, 4> samples;
		constexpr int repeats = 32;
		for (idx_t pass = 0; pass < arms * 2; pass++) {
			for (idx_t pos = 0; pos < arms; pos++) {
				auto arm = (pass / 2 + (pass % 2 ? arms - 1 - pos : pos)) % arms;
				auto start = Timer::now();
				idx_t total = 0;
				for (int j = 0; j < repeats; j++) {
					total += arm ? code[arm - 1]->TrySelect(input, output, true).value()
					             : native.SelectExpression(input, output);
				}
				auto elapsed = Elapsed(start);
				REQUIRE(total == hits * repeats);
				samples[arm].push_back(elapsed / repeats);
			}
		}
		std::array<double, 4> result {};
		for (idx_t j = 0; j < arms; j++) {
			auto &v = samples[j];
			std::sort(v.begin(), v.end());
			result[j] = (v[arms - 1] + v[arms]) / 2;
		}
		return result;
	}

	void Train() {
		auto a = Measure(SetCostModel::SHORT_ROWS, 0, 0, false);
		auto b = Measure(STANDARD_VECTOR_SIZE, 0, 0, false);
		auto c = Measure(SetCostModel::SHORT_ROWS, SetCostModel::SMALL_DICT, 0, false);
		auto d = Measure(STANDARD_VECTOR_SIZE, SetCostModel::SMALL_DICT, 0, false);
		auto e = Measure(STANDARD_VECTOR_SIZE, SetCostModel::LARGE_DICT, 0, false);
		auto high_a = Measure(SetCostModel::SHORT_ROWS, 0, 0, true);
		auto high_b = Measure(STANDARD_VECTOR_SIZE, 0, 0, true);
		auto high_c = Measure(SetCostModel::SHORT_ROWS, SetCostModel::SMALL_DICT, 0, true);
		auto high_d = Measure(STANDARD_VECTOR_SIZE, SetCostModel::SMALL_DICT, 0, true);
		auto high_e = Measure(STANDARD_VECTOR_SIZE, SetCostModel::LARGE_DICT, 0, true);
		for (idx_t arm = 0; arm <= code.size(); arm++) {
			std::optional<SetVariant> strategy;
			if (arm) {
				strategy = code[arm - 1]->Variant();
			}
			model.Calibrate(strategy, {a[arm], b[arm], c[arm], d[arm], e[arm]},
			                SetCostModel::Samples {high_a[arm], high_b[arm], high_c[arm], high_d[arm], high_e[arm]});
			std::printf("VAR_TRAIN,%llu,%llu,%.2f,%.2f,%.2f,%.2f,%.2f\n",
			            (unsigned long long)binding.Constants().size(), (unsigned long long)arm, a[arm], b[arm], c[arm],
			            d[arm], e[arm]);
		}
	}
	void Check(idx_t rows, idx_t entries) {
		SetWork work {rows, 1, entries};
		auto predicted = model.Rank(binding, entries ? SetWork {} : work, entries ? work : SetWork {});
		REQUIRE(predicted.size() == (entries ? 4 : 3));
		auto measured = Measure(rows, entries, 3);
		for (auto &item : predicted) {
			auto mode = Mode(item.variant);
			std::printf("VAR_CHECK,%llu,%llu,%llu,%d,%.2f,%.2f\n", (unsigned long long)binding.Constants().size(),
			            (unsigned long long)rows, (unsigned long long)entries, mode, item.ns, measured[mode]);
		}
	}
};
} // namespace

TEST_CASE("Self evolution local count competition", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	auto expr = PredicateFor({-1, 0});
	ExpressionExecutor native(ctx, *expr);
	auto binding = FilterBinding::Lower(*expr);
	REQUIRE(binding);
	struct CountKernel final : FilterKernel {
		explicit CountKernel(FilterBinding binding) : code(std::move(binding), true) {
		}
		CompiledFilter code;
		idx_t Id() const override {
			return 1;
		}
		const char *Implementation() const override {
			return "count";
		}
		std::optional<idx_t> TrySelect(const DataChunk &in, SelectionVector &out) const override {
			return code.TrySelect(in, out, true);
		}
		std::optional<idx_t> TryCount(const DataChunk &in, std::optional<idx_t> hint) const override {
			return code.TryCount(in, nullptr, hint);
		}
	};
	CountKernel kernel(*binding);
	CountDispatch dispatch(*expr);
	SelectionVector scratch(STANDARD_VECTOR_SIZE);
	for (idx_t n : {63, 2048}) {
		for (idx_t entries : {0, 1, 9, 72}) {
			for (bool nullable : {false, true}) {
				for (bool dense : {false, true}) {
					DataChunk input;
					input.Initialize(ctx, {LogicalType::SMALLINT});
					auto &v = input.data[0];
					if (entries == 1) {
						v.Reference(nullable ? Value(LogicalType::SMALLINT) : Value::SMALLINT(dense ? 0 : 9),
						            count_t(n));
					} else {
						auto size = entries ? entries : n;
						{
							auto writer = FlatVector::Writer<int16_t>(v, size);
							for (idx_t j = 0; j < size; j++) {
								if (nullable && j % 7 == 0) {
									writer.WriteNull();
								} else {
									writer.WriteValue((j % 8 == 0) == dense ? 4 : -1);
								}
							}
						}
						if (entries) {
							SelectionVector ids(n);
							for (idx_t j = 0; j < n; j++) {
								ids.set_index(j, j % entries);
							}
							v.Slice(ids, n);
						}
					}
					input.CheckCardinality(n);
					auto expected = native.SelectExpression(input, scratch);
					for (idx_t j = 0; j < 12; j++) {
						REQUIRE(dispatch.Execute(input, native, scratch, kernel) == expected);
					}
				}
			}
		}
	}
	REQUIRE(dispatch.samples <= 64);
	REQUIRE(dispatch.calls[0] + dispatch.calls[1] + dispatch.calls[2] + dispatch.samples == 384);
	std::printf("COUNT_COMPETITION,%llu,%llu,%llu,%llu\n", (unsigned long long)dispatch.samples,
	            (unsigned long long)dispatch.calls[0], (unsigned long long)dispatch.calls[1],
	            (unsigned long long)dispatch.calls[2]);
}
TEST_CASE("Self evolution set cost calibration", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	for (idx_t n : {2, 3, 8, 16, 32}) {
		Calibration cal(*con.context, n);
		cal.Train();
		for (idx_t rows : {128, 1024, 2048}) {
			for (idx_t entries : {0, 6, 96}) {
				cal.Check(rows, entries);
			}
		}
	}
	std::fflush(stdout);
}

TEST_CASE("Self evolution set capacity", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto target = FilterBinding::Lower(*PredicateFor({0, 2, 4})).value();
	CompiledFilter compiled(target, true, SetVariant::LINEAR);
	DataChunk input;
	input.Initialize(*con.context, {LogicalType::SMALLINT});
	{
		auto writer = FlatVector::Writer<int16_t>(input.data[0], 7);
		writer.WriteNull();
		for (int16_t v = -1; v <= 4; v++) {
			writer.WriteValue(v);
		}
	}
	input.CheckCardinality(7);
	SelectionVector indices(7);
	for (idx_t j = 0; j < 7; j++) {
		indices.set_index(j, (j * 3) % 7);
	}
	DataChunk dict;
	dict.InitializeEmpty({LogicalType::SMALLINT});
	dict.Slice(input, indices, 7);
	for (auto &keys : vector<vector<int16_t>> {{0, 4}, {1, 3}, {-1, -1}}) {
		auto expr = PredicateFor(keys);
		ExpressionExecutor native(*con.context, *expr);
		auto binding = FilterBinding::Lower(*expr).value();
		REQUIRE_FALSE(compiled.Rebind(binding));
		REQUIRE_FALSE(target.PadSmallSet(binding.Graph()));
		REQUIRE(binding.PadSmallSet(target.Graph()));
		auto code = compiled.Rebind(std::move(binding));
		REQUIRE(code);
		SelectionVector expected(7), result(7);
		REQUIRE_FALSE(code->TrySelect(input, result, true).has_value());
		auto n = native.SelectExpression(dict, expected);
		REQUIRE(code->TrySelect(dict, result, true) == n);
		for (idx_t j = 0; j < n; j++) {
			REQUIRE(result.get_index(j) == expected.get_index(j));
		}
	}
	auto text = FilterBinding::LowerScan(*FilterBinding::ContainsPredicate("abc"));
	REQUIRE(text);
	REQUIRE_FALSE(text->PadSmallSet(target.Graph()));
	REQUIRE_FALSE(target.PadSmallSet(text->Graph()));
}

TEST_CASE("Self evolution set strategy guards", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	Calibration cal(*con.context, 2);
	auto bind = [](const vector<int16_t> &keys) {
		return FilterBinding::Lower(*PredicateFor(keys)).value();
	};
	auto wide = bind({-32768, 32767});
	auto &bitmap = cal.code[1];
	REQUIRE_FALSE(bitmap->Rebind(wide));
	REQUIRE_THROWS(CompiledFilter(wide, true, SetVariant::BITMAP));
	REQUIRE_FALSE(bitmap->Rebind(bind({-1, 63})));
	auto rebound = bitmap->Rebind(bind({-32768, -32705}));
	REQUIRE(rebound);
	DataChunk input;
	input.Initialize(*con.context, {LogicalType::SMALLINT});
	{
		auto writer = FlatVector::Writer<int16_t>(input.data[0], 6);
		for (auto v : {-32768, -32705, -32704, 32767, 0, -1}) {
			writer.WriteValue(static_cast<int16_t>(v));
		}
	}
	input.CheckCardinality(6);
	SelectionVector output(6);
	REQUIRE(rebound->TrySelect(input, output, true) == 2);
	REQUIRE(output.get_index(0) == 0);
	REQUIRE(output.get_index(1) == 1);
	REQUIRE(bitmap->TrySelect(input, output, true) == 2);
	REQUIRE(output.get_index(0) == 4);
	REQUIRE(output.get_index(1) == 5);
	auto duplicate = bitmap->Rebind(bind({-1, -1}));
	REQUIRE(duplicate->TrySelect(input, output, true) == 1);
	REQUIRE(output.get_index(0) == 5);
	REQUIRE_FALSE(cal.code[2]->TrySelect(input, output, true).has_value());
	auto &model = cal.model;
	model.Calibrate(std::nullopt, {80, 800, 100, 900, 930});
	model.Calibrate(SetVariant::LINEAR, {50, 400, 80, 500, 520});
	model.Calibrate(SetVariant::BITMAP, {40, 300, 70, 400, 420});
	model.Calibrate(SetVariant::DICTIONARY_LOOKUP, {0, 0, 60, 200, 1200});
	REQUIRE_THROWS(model.Calibrate(SetVariant::LINEAR, {1, 1, 1, 1, 1}));
	REQUIRE(model.Rank(cal.binding, {2048, 1, 0}, {}).front().variant == SetVariant::BITMAP);
	REQUIRE(model.Rank(wide, {2048, 1, 0}, {}).front().variant == SetVariant::LINEAR);
	REQUIRE(model.Rank(cal.binding, {}, {2048, 1, 6}).front().variant == SetVariant::DICTIONARY_LOOKUP);
	REQUIRE(model.Rank(cal.binding, {}, {2048, 1, 128}).front().variant == SetVariant::BITMAP);
	REQUIRE(model.Rank(cal.binding, {64, 1, 0}, {2048, 1, 6}).size() == 3);
	REQUIRE(model.Rank(bind({1, 2, 3}), {64, 1, 0}, {}).empty());
	REQUIRE_THROWS(model.Rank(cal.binding, {}, {2048, 1, 257}));
	SetCostModel selectivity(cal.binding.Graph());
	selectivity.Calibrate(std::nullopt, {20, 100, 30, 110, 200});
	selectivity.Calibrate(SetVariant::LINEAR, {10, 50, 20, 60, 100}, SetCostModel::Samples {30, 150, 40, 160, 300});
	REQUIRE(selectivity.Rank(cal.binding, {2048, 1, 0}, {}, 10).front().variant == SetVariant::LINEAR);
	REQUIRE_FALSE(selectivity.Rank(cal.binding, {2048, 1, 0}, {}, 2000).front().variant);
	REQUIRE_THROWS(selectivity.Rank(cal.binding, {2048, 1, 0}, {}, 2049));
	REQUIRE(cal.code[0]->TryCount(input, &selectivity, 0) == 2);
	REQUIRE_FALSE(cal.code[0]->TryCount(input, &selectivity, 6));
	REQUIRE_FALSE(cal.code[0]->TryCount(input, &selectivity, 7));
	auto competing = selectivity;
	competing.CalibrateGeneric({30, 120, 5, 30, 150}, {30, 120, 5, 30, 150});
	using Path = SetCostModel::Path;
	REQUIRE(competing.SelectCount(cal.binding, 2048, 0, 0) == Path::LLVM);
	REQUIRE(competing.SelectCount(cal.binding, 2048, 0, 2048) == Path::NATIVE);
	REQUIRE(competing.SelectCount(cal.binding, 2048, 32, 0) == Path::GENERIC);
	REQUIRE(competing.SelectCount(cal.binding, 2048, 8, 0) == Path::GENERIC);
	REQUIRE(competing.SelectCount(cal.binding, 2048, 128, 0) == Path::LLVM);
	REQUIRE(competing.SelectCount(cal.binding, 2048, 257, 12) == Path::NATIVE);
	REQUIRE_THROWS(competing.CalibrateGeneric({30, 120, 5, 30, 150}, {30, 120, 5, 30, 150}));
	for (idx_t size : {32, 33}) {
		DataChunk probes;
		probes.Initialize(*con.context, {LogicalType::SMALLINT});
		auto &col = probes.data[0];
		{
			auto writer = FlatVector::Writer<int16_t>(col, size);
			writer.WriteNull();
			for (idx_t j = 1; j < size; j++) {
				writer.WriteValue(j == 31 ? -1 : 123);
			}
		}
		SelectionVector ids(2048), hits(2048);
		for (idx_t j = 0; j < 2048; j++) {
			ids.set_index(j, j % size);
		}
		Vector dict(col, ids, 2048);
		col.Reference(dict);
		probes.CheckCardinality(2048);
		auto expected = cal.code[0]->TrySelect(probes, hits, true);
		REQUIRE(expected == 2048 / size);
		REQUIRE(cal.code[0]->TryCount(probes) == expected);
		REQUIRE(cal.code[0]->GenericCount(probes) == expected);
		bool used = false;
		REQUIRE(cal.code[0]->TryCount(probes, &competing, 0, &used) == expected);
		REQUIRE(used);
	}
	for (idx_t n : {1, 64, 747, 2048}) {
		for (idx_t size : {0, 5, 32, 33, 128, 256}) {
			SetWork flat, dict;
			if (size) {
				dict = {n, 1, size};
			} else {
				flat = {n, 1, 0};
			}
			for (auto hits : {idx_t(0), n / 3, n}) {
				REQUIRE(selectivity.PreferLinearCount(cal.binding, n, size, hits) ==
				        (selectivity.Rank(cal.binding, flat, dict, hits).front().variant == SetVariant::LINEAR));
			}
		}
	}
	std::fflush(stdout);
}

namespace {
// The observation run records only layout counts. Never use holdout timings for training.
struct ShapeWindow {
	std::mutex lock;
	std::optional<FilterBinding> binding;
	SetWork flat, dict;
	idx_t rejected = 0;
};
class LayoutProbe final : public FilterKernel {
public:
	LayoutProbe(ShapeWindow &window_p, idx_t col_p) : window(window_p), col(col_p) {
	}
	idx_t Id() const override {
		return 1;
	}
	const char *Implementation() const override {
		return "layout probe";
	}
	std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &) const override {
		SmallIntSetInput view;
		bool ok = col < input.ColumnCount() && view.Bind(input.data[col], input.size());
		std::lock_guard<std::mutex> guard(window.lock);
		if (!ok) {
			window.rejected += input.size();
		} else {
			auto &work = view.indices ? window.dict : window.flat;
			work.rows += input.size();
			work.batches++;
			if (view.indices) {
				work.entries += DictionaryVector::Child(input.data[col]).size();
			}
		}
		return std::nullopt;
	}

private:
	ShapeWindow &window;
	idx_t col;
};
class FixedSet final : public FilterKernel {
public:
	explicit FixedSet(unique_ptr<CompiledFilter> code_p) : code(std::move(code_p)) {
	}
	idx_t Id() const override {
		return Mode(code->Variant());
	}
	const char *Implementation() const override {
		switch (code->Variant()) {
		case SetVariant::LINEAR:
			return "LLVM linear";
		case SetVariant::BITMAP:
			return "LLVM bitmap";
		default:
			return "LLVM dictionary lookup";
		}
	}
	std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output) const override {
		return code->TrySelect(input, output, true);
	}

private:
	unique_ptr<CompiledFilter> code;
};
int64_t ScalarCount(unique_ptr<QueryResult> result) {
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->ColumnCount() == 1);
	auto chunk = result->Fetch();
	REQUIRE(chunk);
	REQUIRE(chunk->size() == 1);
	auto n = chunk->GetValue(0, 0).GetValue<int64_t>();
	REQUIRE_FALSE(result->Fetch());
	return n;
}
} // namespace

TEST_CASE("Self evolution YihuDB set competition", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	auto &ctx = *con.context;
	// Freeze calibration before reading any test query. Same graph, new bindings.
	Calibration cal(ctx, 2);
	auto train_start = Timer::now();
	cal.Train();
	std::printf("VAR_CALIBRATION,%.0f\n", Elapsed(train_start));
	for (string key : {"Q269", "Q274"}) {
		std::ifstream file(string(root) + "/test/queries_full/" + key + ".sql");
		REQUIRE(file.good());
		std::stringstream buffer;
		buffer << file.rdbuf();
		auto sql = buffer.str();
		auto base_start = Timer::now();
		auto expected = ScalarCount(con.Query(sql));
		auto base_elapsed = Elapsed(base_start);
		ShapeWindow shape;
		FilterExperiment::Enable(ctx, [&]() {
			return [&](const Expression &expr) -> unique_ptr<FilterKernel> {
				auto binding = FilterBinding::Lower(expr);
				if (!binding || !binding->IsSmallIntSet() || !binding->Graph().Matches(cal.binding.Graph())) {
					return nullptr;
				}
				shape.binding = *binding;
				return make_uniq<LayoutProbe>(shape, binding->Columns().front());
			};
		});
		auto probe_start = Timer::now();
		REQUIRE(ScalarCount(con.Query(sql)) == expected);
		auto probe_elapsed = Elapsed(probe_start);
		std::printf("VAR_PROBE,%s,%.0f,%.0f\n", key.c_str(), base_elapsed, probe_elapsed);
		FilterExperiment::Disable(ctx);
		vector<SetCost> ranked;
		auto start = Timer::now();
		if (shape.binding && !shape.rejected) {
			ranked = cal.model.Rank(*shape.binding, shape.flat, shape.dict, NumericCast<idx_t>(expected));
		}
		auto choice_ns = Elapsed(start);
		if (shape.binding && !shape.rejected) {
			REQUIRE_FALSE(ranked.empty());
			auto begin = Timer::now();
			for (idx_t rep = 0; rep < 1000; rep++) {
				auto plan = cal.model.Rank(*shape.binding, shape.flat, shape.dict, NumericCast<idx_t>(expected));
				if (plan.front().variant != ranked.front().variant) {
					throw InternalException("Unstable membership ranking");
				}
			}
			std::printf("VAR_RANK,%s,%.2f\n", key.c_str(), Elapsed(begin) / 1000);
		}
		int pick = ranked.empty() ? 0 : Mode(ranked.front().variant);
		std::printf("VAR_INPUT,%s,%lld,%llu,%llu,%llu,%llu,%llu,%llu,%d,%.0f\n", key.c_str(), (long long)expected,
		            (unsigned long long)shape.flat.rows, (unsigned long long)shape.flat.batches,
		            (unsigned long long)shape.dict.rows, (unsigned long long)shape.dict.batches,
		            (unsigned long long)shape.dict.entries, (unsigned long long)shape.rejected, pick, choice_ns);
		std::fflush(stdout);
		if (ranked.empty()) {
			// No special candidate. Compare ordinary planning with a failed candidate search.
			for (int round = 0; round < 4; round++) {
				for (int pos = 0; pos < 2; pos++) {
					auto lookup = (round + pos) % 2;
					if (lookup) {
						FilterExperiment::Enable(ctx, [&]() {
							return [&](const Expression &expr) -> unique_ptr<FilterKernel> {
								auto binding = FilterBinding::Lower(expr);
								if (binding && binding->Graph().Matches(cal.binding.Graph()) && !shape.rejected) {
									throw InternalException("Unexpected candidate in fallback control");
								}
								return nullptr;
							};
						});
					}
					auto begin = Timer::now();
					auto result = con.Query(sql);
					auto ns = Elapsed(begin);
					REQUIRE(ScalarCount(std::move(result)) == expected);
					if (lookup) {
						FilterExperiment::Disable(ctx);
					}
					std::printf("VAR_CONTROL,%s,%d,%d,%d,%.0f\n", key.c_str(), round, pos, lookup, ns);
					std::fflush(stdout);
				}
			}
			continue;
		}
		auto enable = [&](int arm) {
			if (!arm) {
				return;
			}
			auto source = cal.code[arm - 1].get();
			FilterExperiment::Enable(ctx, [source]() {
				return [source](const Expression &expr) -> unique_ptr<FilterKernel> {
					auto binding = FilterBinding::Lower(expr);
					if (!binding) {
						return nullptr;
					}
					auto code = source->Rebind(std::move(*binding));
					if (!code) {
						return nullptr;
					}
					return make_uniq<FixedSet>(std::move(code));
				};
			});
		};
		vector<int> modes;
		for (auto &estimate : ranked) {
			auto arm = Mode(estimate.variant);
			modes.push_back(arm);
			enable(arm);
			FilterObservation::Enable(ctx);
			REQUIRE(ScalarCount(con.Query(sql)) == expected);
			FilterObservation::Disable(ctx);
			auto trace = FilterObservation::Take(ctx);
			REQUIRE(trace.profile.Entries().size() == 1);
			auto &entry = trace.profile.Entries()[0];
			REQUIRE(entry.version == idx_t(arm));
			REQUIRE(entry.graph.Matches(cal.binding.Graph()));
			// Pushdown can change the residual cardinality between executions. Account
			// for the actual window, and require all its rows to be eligible.
			REQUIRE(entry.work.rows >= idx_t(expected));
			REQUIRE(entry.work.blocks > 0);
			REQUIRE(entry.work.eligible_rows == entry.work.rows);
			REQUIRE(entry.work.hits == idx_t(expected));
			std::printf("VAR_PREDICT,%s,%d,%.0f,%llu,%llu,%llu\n", key.c_str(), arm, estimate.ns,
			            (unsigned long long)entry.work.eligible_ns, (unsigned long long)entry.work.eligible_rows,
			            (unsigned long long)entry.work.blocks);
			if (arm) {
				FilterExperiment::Disable(ctx);
			}
		}
		std::sort(modes.begin(), modes.end());
		auto n = modes.size();
		for (idx_t round = 0; round < 2 * n; round++) {
			for (idx_t pos = 0; pos < n; pos++) {
				auto arm = modes[(round / 2 + (round % 2 ? n - 1 - pos : pos)) % n];
				enable(arm);
				auto begin = Timer::now();
				auto result = con.Query(sql);
				auto ns = Elapsed(begin);
				REQUIRE(ScalarCount(std::move(result)) == expected);
				if (arm) {
					FilterExperiment::Disable(ctx);
				}
				std::printf("VAR_TIME,%s,%llu,%llu,%d,%.0f\n", key.c_str(), (unsigned long long)round,
				            (unsigned long long)pos, arm, ns);
				std::fflush(stdout);
			}
		}
	}
}
