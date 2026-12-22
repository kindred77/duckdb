#include "experiment_hooks.hpp"
#include "catch.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/table_filter_state.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"
#include "duckdb/selfevol/kernel/kernel_contract.hpp"
#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include "duckdb/selfevol/runtime/dictionary_selection.hpp"
#include "test_helpers.hpp"
#include "yihudb_fixture.hpp"
#include "duckdb/selfevol/runtime/scan_decode.hpp"
#ifdef SELFEVOL_TEST_LLVM
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/perfect_hash_join_table.hpp"
#include "duckdb/execution/ht_entry.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/selfevol/compiler/compiled_filter.hpp"
#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/selfevol/compiler/compiled_projection.hpp"
#include "duckdb/selfevol/catalog/kernel_catalog.hpp"
#include "duckdb/selfevol/feedback/filter_observation.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <limits>
#include <sstream>
#endif

using namespace duckdb;
using namespace duckdb::selfevol;

#ifdef SELFEVOL_JITLINK_BUDGET
TEST_CASE("Self evolution parameterized membership versions", "[.][selfevol]") {
	auto lower = [](idx_t col, vector<int16_t> keys) {
		vector<unique_ptr<Expression>> args;
		args.push_back(make_uniq<BoundReferenceExpression>(LogicalType::SMALLINT, col));
		for (auto key : keys) {
			args.push_back(make_uniq<BoundConstantExpression>(Value::SMALLINT(key)));
		}
		BoundOperatorExpression expr(ExpressionType::COMPARE_IN, LogicalType::BOOLEAN, std::move(args));
		auto binding = FilterBinding::Lower(expr);
		REQUIRE(binding);
		return std::move(*binding);
	};
	DuckDB db(nullptr);
	Connection con(db);
	auto result = con.Query("SELECT a::SMALLINT,b::SMALLINT FROM (VALUES (1,4),(NULL,9),(3,NULL),(7,2)) t(a,b)");
	auto nullable = result->Fetch();
	auto flat = con.Query("SELECT a::SMALLINT,b::SMALLINT FROM (VALUES (1,4),(5,9),(3,0),(7,2)) t(a,b)");
	auto input = flat->Fetch();
	auto check = [&](CompiledFilter &kernel, sel_t first, sel_t second) {
		SelectionVector rows(STANDARD_VECTOR_SIZE);
		REQUIRE_FALSE(kernel.TrySelect(*nullable, rows, true));
		auto hits = kernel.TrySelect(*input, rows, true);
		REQUIRE(hits);
		REQUIRE(*hits == 2);
		REQUIRE(rows.get_index(0) == first);
		REQUIRE(rows.get_index(1) == second);
	};
	auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
	auto batch = JitPageBudget::BeginBatch(pages);
	auto compile = [&](idx_t column, vector<int16_t> keys) {
		return make_uniq<CompiledFilter>(lower(column, std::move(keys)), true, SetVariant::LINEAR, pages);
	};
	{
		auto original = compile(0, {1, 3, 8});
		auto other = original->Rebind(lower(1, {9, 2, 6}));
		REQUIRE(other);
		REQUIRE_FALSE(original->Rebind(lower(0, {1, 3, 8, 9})));
		check(*original, 0, 2);
		check(*other, 1, 3);
		original.reset();
		check(*other, 1, 3);
	}
	{
		auto replacement = compile(1, {2, 6, 9});
		check(*replacement, 1, 3);
		REQUIRE(pages->compilations == 1);
		REQUIRE(pages->image_hits == 1);
	}
	compile(0, {1, 3, 8, 9});
	REQUIRE(pages->compilations == 2);
	batch.reset();
	REQUIRE(pages->reserved == 0);
	compile(0, {1, 3, 8});
	REQUIRE(pages->compilations == 3);
	REQUIRE(pages->reserved == 0);
}
#endif

TEST_CASE("Self evolution bounded membership proof", "[.][selfevol]") {
	auto lower = [](idx_t col, int16_t last, bool missing) {
		vector<unique_ptr<Expression>> args, terms;
		auto ref = [](idx_t id) {
			return make_uniq<BoundReferenceExpression>(LogicalType::SMALLINT, id);
		};
		auto key = [](int16_t x) {
			return make_uniq<BoundConstantExpression>(Value::SMALLINT(x));
		};
		args.push_back(ref(1));
		args.push_back(key(1));
		args.push_back(missing ? make_uniq<BoundConstantExpression>(Value(LogicalType::SMALLINT)) : key(last));
		terms.push_back(
		    make_uniq<BoundOperatorExpression>(ExpressionType::COMPARE_IN, LogicalType::BOOLEAN, std::move(args)));
		terms.push_back(
		    BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHANOREQUALTO, ref(1), key(1)));
		terms.push_back(BoundComparisonExpression::Create(ExpressionType::COMPARE_LESSTHANOREQUALTO, ref(col), key(3)));
		auto expr = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(terms));
		auto binding = FilterBinding::Lower(*expr);
		return binding && binding->IsSmallIntSet();
	};
	REQUIRE(lower(1, 3, false));
	REQUIRE_FALSE(lower(1, 0, false));
	REQUIRE_FALSE(lower(1, 4, false));
	REQUIRE_FALSE(lower(0, 3, false));
	REQUIRE_FALSE(lower(1, 3, true));
}

namespace {
unique_ptr<Expression> CastPredicate(ClientContext &context, ExpressionType op, int32_t threshold,
                                     bool try_cast = false) {
	auto source = make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0);
	auto cast = BoundCastExpression::AddCastToType(context, std::move(source), LogicalType::INTEGER, try_cast);
	return BoundComparisonExpression::Create(op, std::move(cast),
	                                         make_uniq<BoundConstantExpression>(Value::INTEGER(threshold)));
}
unique_ptr<Expression> BigIntSetPredicate(const vector<int64_t> &keys) {
	vector<unique_ptr<Expression>> terms;
	for (auto key : keys) {
		terms.push_back(BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL,
		                                                  make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0),
		                                                  make_uniq<BoundConstantExpression>(Value::BIGINT(key))));
	}
	return BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR, std::move(terms));
}
} // namespace

namespace {
unique_ptr<Expression> BigIntCondition(int64_t lo, int64_t hi, idx_t slot = 0) {
	auto ref = [](idx_t column) {
		return make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, column);
	};
	vector<unique_ptr<Expression>> bounds;
	bounds.push_back(BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHANOREQUALTO, ref(0),
	                                                   make_uniq<BoundConstantExpression>(Value::BIGINT(lo))));
	bounds.push_back(BoundComparisonExpression::Create(ExpressionType::COMPARE_LESSTHANOREQUALTO, ref(slot),
	                                                   make_uniq<BoundConstantExpression>(Value::BIGINT(hi))));
	vector<unique_ptr<Expression>> terms;
	terms.push_back(make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_IS_NULL, LogicalType::BOOLEAN, ref(0)));
	terms.push_back(BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(bounds)));
	return BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR, std::move(terms));
}
} // namespace

TEST_CASE("Self evolution bigint predicate", "[.][selfevol]") {
	auto expr = BigIntCondition(-3, 5);
	auto binding = FilterBinding::Lower(*expr);
	REQUIRE(binding.has_value());
	REQUIRE_FALSE(binding->IsBigIntSet());
	REQUIRE(binding->Columns().size() == 1);
	REQUIRE(binding->BigIntKeys().size() == 2);
	auto multi = FilterBinding::Lower(*BigIntCondition(-3, 5, 1));
	REQUIRE(multi);
	REQUIRE(multi->Graph().IsMultiBigIntPredicate());
	REQUIRE_FALSE(multi->Graph().Matches(binding->Graph()));
	REQUIRE_FALSE(KernelABI::PublishedFilter(multi->Graph()));
	auto other = BigIntCondition(INT64_MIN, -6);
	auto second = FilterBinding::Lower(*other);
	REQUIRE(second);
	REQUIRE(binding->Graph().Matches(second->Graph()));
#ifdef SELFEVOL_TEST_LLVM
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	{
		CompiledFilter code(*binding, false, SetVariant::LINEAR, pages);
		auto rebound = code.Rebind(*second);
		REQUIRE(rebound);
		DataChunk input;
		input.Initialize(ctx, {LogicalType::BIGINT});
		{
			auto writer = FlatVector::Writer<int64_t>(input.data[0], 131);
			for (idx_t i = 0; i < 131; i++) {
				if (i % 9 == 0) {
					writer.WriteNull();
				} else {
					writer.WriteValue(i == 1 ? INT64_MIN : i == 2 ? INT64_MAX : int64_t(i % 23) - 11);
				}
			}
		}
		input.CheckCardinality(131);
		auto check = [&](DataChunk &chunk, Expression &predicate, const CompiledFilter &kernel) {
			ExpressionExecutor native(ctx, predicate);
			SelectionVector expected(131), actual(131);
			auto count = native.SelectExpression(chunk, expected);
			for (bool eager : {false, true}) {
				REQUIRE(kernel.TrySelect(chunk, actual, eager) == count);
				for (idx_t i = 0; i < count; i++) {
					REQUIRE(actual.get_index(i) == expected.get_index(i));
				}
			}
		};
		check(input, *expr, code);
		check(input, *other, *rebound);
		SelectionVector sel(131);
		for (idx_t i = 0; i < 131; i++) {
			sel.set_index(i, (i * 17) % 67);
		}
		input.Slice(sel, 131);
		check(input, *expr, code);
		check(input, *other, *rebound);
		{
			auto condition = BigIntCondition(-3, 5, 1);
			CompiledFilter multi_code(*multi, false, SetVariant::LINEAR, pages);
			auto cmp = BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHAN,
			                                             make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 1),
			                                             make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0));
			auto columns = FilterBinding::Lower(*cmp);
			REQUIRE(columns);
			CompiledFilter compare(*columns, true, SetVariant::LINEAR, pages);
			DataChunk pair;
			pair.Initialize(ctx, {LogicalType::BIGINT, LogicalType::BIGINT});
			pair.data[0].Reference(input.data[0]);
			{
				auto writer = FlatVector::Writer<int64_t>(pair.data[1], 131);
				for (idx_t row = 0; row < 131; row++) {
					if (row % 7 == 0) {
						writer.WriteNull();
					} else {
						writer.WriteValue(int64_t(row % 13) - 5);
					}
				}
			}
			pair.CheckCardinality(131);
			check(pair, *condition, multi_code);
			check(pair, *cmp, compare);
			SelectionVector reverse(131);
			for (idx_t row = 0; row < 131; row++) {
				reverse.set_index(row, 130 - row);
			}
			pair.data[1].Slice(reverse, 131);
			check(pair, *condition, multi_code);
			check(pair, *cmp, compare);
			Vector constant(Value(LogicalType::BIGINT), count_t(131));
			pair.data[1].Reference(constant);
			check(pair, *condition, multi_code);
			check(pair, *cmp, compare);
			auto changed = BigIntCondition(0, 3, 1);
			auto rebind = multi_code.Rebind(*FilterBinding::Lower(*changed));
			REQUIRE(rebind);
			check(pair, *changed, *rebind);
		}
		for (auto &value : {Value(LogicalType::BIGINT), Value::BIGINT(-8), Value::BIGINT(0), Value::BIGINT(20)}) {
			Vector constant(value, count_t(131));
			input.data[0].Reference(constant);
			check(input, *expr, code);
			check(input, *other, *rebound);
			SelectionVector short_output(130);
			REQUIRE_FALSE(code.TrySelect(input, short_output, true));
		}
	}
	if (pages) {
		REQUIRE(pages->reserved.load() == 0);
	}
#endif
}

TEST_CASE("Self evolution bigint predicate boundaries", "[.][selfevol]") {
	auto ref = [] {
		return make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0);
	};
	auto make_terms = [&](idx_t count) {
		vector<unique_ptr<Expression>> terms;
		terms.push_back(
		    make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_IS_NOT_NULL, LogicalType::BOOLEAN, ref()));
		for (idx_t i = 1; i < count; i++) {
			terms.push_back(
			    BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHAN, ref(),
			                                      make_uniq<BoundConstantExpression>(Value::BIGINT(int64_t(i)))));
		}
		return BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(terms));
	};
	auto accepted = make_terms(Program::MAX_TERMS / 2);
	auto binding = FilterBinding::Lower(*accepted);
	REQUIRE(binding);
	REQUIRE(binding->Graph().IsBigIntPredicate());
	REQUIRE_FALSE(FilterBinding::Lower(*make_terms(Program::MAX_TERMS / 2 + 1)));
	auto null_key = BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHAN, ref(),
	                                                  make_uniq<BoundConstantExpression>(Value(LogicalType::BIGINT)));
	REQUIRE_FALSE(FilterBinding::Lower(*null_key));
	auto unequal = BoundComparisonExpression::Create(ExpressionType::COMPARE_NOTEQUAL, ref(),
	                                                 make_uniq<BoundConstantExpression>(Value::BIGINT(0)));
	REQUIRE_FALSE(FilterBinding::Lower(*unequal));
#ifdef SELFEVOL_JITLINK_BUDGET
	auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
	DuckDB db(nullptr);
	Connection con(db);
	DataChunk input;
	input.Initialize(*con.context, {LogicalType::BIGINT});
	input.data[0].Append(Value(LogicalType::BIGINT));
	input.data[0].Append(Value::BIGINT(Program::MAX_TERMS / 2 - 1));
	input.data[0].Append(Value::BIGINT(Program::MAX_TERMS / 2));
	input.CheckCardinality(3);
	SelectionVector output(3);
	CompiledFilter code(*binding, true, SetVariant::LINEAR, pages);
	REQUIRE(code.TrySelect(input, output, true) == 1);
	REQUIRE(output.get_index(0) == 2);
	for (auto kind : {ExpressionType::OPERATOR_IS_NULL, ExpressionType::OPERATOR_IS_NOT_NULL}) {
		BoundOperatorExpression expr(kind, LogicalType::BOOLEAN, ref());
		auto test = FilterBinding::Lower(expr);
		REQUIRE(test);
		REQUIRE(test->BigIntKeys().empty());
		CompiledFilter unary(*test, true, SetVariant::LINEAR, pages);
		auto is_null = kind == ExpressionType::OPERATOR_IS_NULL;
		REQUIRE(unary.TrySelect(input, output, true) == (is_null ? 1 : 2));
		REQUIRE(output.get_index(0) == (is_null ? 0 : 1));
	}
#endif
}

TEST_CASE("Self evolution bigint membership", "[.][selfevol]") {
	auto predicate = BigIntSetPredicate({INT64_MIN, INT64_MAX, INT64_MIN});
	auto binding = FilterBinding::Lower(*predicate);
	REQUIRE(binding.has_value());
	auto abi = KernelABI::PublishedFilter(binding->Graph());
	REQUIRE(abi.has_value());
	REQUIRE(abi->version == 4);
	REQUIRE(binding->Graph().IsBigIntSet());
	REQUIRE_FALSE(binding->IsSmallIntSet());
	REQUIRE(binding->BigIntKeys().front() == INT64_MIN);
	REQUIRE(binding->BigIntKeys()[1] == INT64_MAX);
	REQUIRE_FALSE(FilterBinding::Lower(*BigIntSetPredicate(vector<int64_t>(Program::MAX_TERMS + 1, 1))).has_value());
	auto null_key = BigIntSetPredicate({0, 30});
	auto &last =
	    null_key->Cast<BoundConjunctionExpression>().GetChildrenMutable().back()->Cast<BoundFunctionExpression>();
	last.GetChildrenMutable()[1] = make_uniq<BoundConstantExpression>(Value(LogicalType::BIGINT));
	REQUIRE_FALSE(FilterBinding::Lower(*null_key).has_value());
#ifdef SELFEVOL_TEST_LLVM
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	CompiledFilter code(*binding);
	REQUIRE_FALSE(CompiledFilter::Supports(*binding, SetVariant::BITMAP));
	REQUIRE_FALSE(CompiledFilter::Supports(*binding, SetVariant::DICTIONARY_LOOKUP));
	SelectionVector expected(STANDARD_VECTOR_SIZE), output(STANDARD_VECTOR_SIZE);
	auto check = [&](DataChunk &input, const CompiledFilter &kernel, Expression &expr) {
		ExpressionExecutor native(ctx, expr);
		auto hits = native.SelectExpression(input, expected);
		REQUIRE(hits > 0);
		REQUIRE(hits < input.size());
		for (bool eager : {true, false}) {
			REQUIRE(kernel.TrySelect(input, output, eager) == hits);
			for (idx_t i = 0; i < hits; i++) {
				REQUIRE(output.get_index(i) == expected.get_index(i));
			}
		}
	};
	DataChunk input;
	input.Initialize(ctx, {LogicalType::BIGINT});
	vector<int64_t> values = {INT64_MIN, INT64_MAX, 0, -1, 32768, int64_t(1) << 40, -(int64_t(1) << 40)};
	{
		auto writer = FlatVector::Writer<int64_t>(input.data[0], 131);
		for (idx_t i = 0; i < 131; i++) {
			writer.WriteValue(values[i % values.size()]);
		}
	}
	input.CheckCardinality(131);
	check(input, code, *predicate);
	auto &mask = FlatVector::ValidityMutable(input.data[0]);
	for (idx_t i : {0, 1, 63, 64, 65, 127, 128}) {
		mask.SetInvalid(i);
	}
	check(input, code, *predicate);
	auto other = BigIntSetPredicate({32768, int64_t(1) << 40, -(int64_t(1) << 40)});
	auto rebound = code.Rebind(FilterBinding::Lower(*other).value());
	REQUIRE(rebound != nullptr);
	check(input, *rebound, *other);
	auto pair = BigIntSetPredicate({0, 30});
	REQUIRE_FALSE(code.Rebind(FilterBinding::Lower(*pair).value()));
	SelectionVector ids(131);
	for (idx_t j = 0; j < 131; j++) {
		ids.set_index(j, (130 - j) % 68);
	}
	DataChunk dict;
	dict.Initialize(ctx, {LogicalType::BIGINT});
	dict.data[0].Slice(input.data[0], ids, 131);
	dict.CheckCardinality(131);
	REQUIRE(dict.data[0].GetVectorType() == VectorType::DICTIONARY_VECTOR);
	check(dict, code, *predicate);
	check(dict, *rebound, *other);
	SelectionVector too_short(130);
	REQUIRE_FALSE(code.TrySelect(dict, too_short, true).has_value());
	auto &mapping = DictionaryVector::SelVector(dict.data[0]);
	auto previous = mapping.get_index(0);
	mapping.set_index(0, 131);
	REQUIRE_FALSE(code.TrySelect(dict, output, true).has_value());
	mapping.set_index(0, previous);
	Vector constant(Value::BIGINT(0), count_t(131));
	dict.data[0].Reference(constant);
	REQUIRE_FALSE(code.TrySelect(dict, output, true).has_value());
#endif
}

TEST_CASE("Self evolution checked cast", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	auto &ctx = *con.context;
	REQUIRE_FALSE(FilterBinding::Lower(*CastPredicate(ctx, ExpressionType::COMPARE_EQUAL, 0, true)).has_value());
	REQUIRE_FALSE(FilterBinding::Lower(*CastPredicate(ctx, ExpressionType::COMPARE_NOTEQUAL, 0)).has_value());
	auto custom = CastPredicate(ctx, ExpressionType::COMPARE_EQUAL, 0);
	auto &cast = custom->Cast<BoundFunctionExpression>().GetChildrenMutable()[0]->Cast<BoundFunctionExpression>();
	BoundCastExpression::GetBoundCastMutable(cast).SetFunction(
	    [](Vector &, Vector &, idx_t, CastParameters &) { return false; });
	REQUIRE_FALSE(FilterBinding::Lower(*custom).has_value());
	for (auto op :
	     {ExpressionType::COMPARE_EQUAL, ExpressionType::COMPARE_GREATERTHAN, ExpressionType::COMPARE_LESSTHAN,
	      ExpressionType::COMPARE_GREATERTHANOREQUALTO, ExpressionType::COMPARE_LESSTHANOREQUALTO}) {
		auto predicate = CastPredicate(ctx, op, 0);
		auto bound = FilterBinding::Lower(*predicate);
		REQUIRE(bound.has_value());
		REQUIRE(bound->Graph().IsCheckedCastComparison());
		auto abi = KernelABI::PublishedFilter(bound->Graph());
		REQUIRE(abi.has_value());
		REQUIRE(abi->version == 42);
		REQUIRE(abi->layout == KernelLayout::BIGINT_FLAT_OR_DICTIONARY);
#ifdef SELFEVOL_TEST_LLVM
		CompiledFilter code(*bound);
		REQUIRE_FALSE(CompiledFilter::Supports(*bound, SetVariant::BITMAP));
		ExpressionExecutor native(ctx, *predicate);
		SelectionVector expected(STANDARD_VECTOR_SIZE), output(STANDARD_VECTOR_SIZE);
		for (int64_t outside : {int64_t(INT32_MAX) + 1, int64_t(INT32_MIN) - 1, INT64_MIN, INT64_MAX}) {
			DataChunk input;
			input.Initialize(ctx, {LogicalType::BIGINT});
			{
				auto writer = FlatVector::Writer<int64_t>(input.data[0], 131);
				for (idx_t i = 0; i < 131; i++) {
					writer.WriteValue(i == 64    ? outside
					                  : i == 0   ? INT32_MIN
					                  : i == 130 ? INT32_MAX
					                             : int64_t(i % 3) - 1);
				}
			}
			input.CheckCardinality(131);
			for (bool eager : {true, false}) {
				REQUIRE_FALSE(code.TrySelect(input, output, eager).has_value());
			}
			auto &valid = FlatVector::ValidityMutable(input.data[0]);
			for (idx_t i : {1, 63, 64, 65, 127, 128}) {
				valid.SetInvalid(i);
			}
			auto count = native.SelectExpression(input, expected);
			for (bool eager : {true, false}) {
				REQUIRE(code.TrySelect(input, output, eager) == count);
				for (idx_t i = 0; i < count; i++) {
					REQUIRE(output.get_index(i) == expected.get_index(i));
				}
			}
			SelectionVector short_output(130);
			REQUIRE_FALSE(code.TrySelect(input, short_output, true).has_value());
		}
		DataChunk wrong;
		wrong.Initialize(ctx, {LogicalType::INTEGER});
		wrong.data[0].Append(Value::INTEGER(1));
		wrong.CheckCardinality(1);
		REQUIRE_FALSE(code.TrySelect(wrong, output, true).has_value());
		DataChunk encoded;
		encoded.Initialize(ctx, {LogicalType::BIGINT});
		Vector constant(Value::BIGINT(1), count_t(2));
		encoded.data[0].Reference(constant);
		encoded.CheckCardinality(2);
		REQUIRE_FALSE(code.TrySelect(encoded, output, true).has_value());
		Vector child(LogicalType::BIGINT);
		child.Append(Value::BIGINT(-1));
		child.Append(Value::BIGINT(2));
		child.Append(Value::BIGINT(INT64_MAX));
		SelectionVector ids(2);
		ids.set_index(0, 1);
		ids.set_index(1, 0);
		encoded.data[0].Slice(child, ids, 2);
		encoded.CheckCardinality(2);
		auto count = native.SelectExpression(encoded, expected);
		for (bool eager : {false, true}) {
			REQUIRE(code.TrySelect(encoded, output, eager) == count);
			for (idx_t j = 0; j < count; j++) {
				REQUIRE(output.get_index(j) == expected.get_index(j));
			}
		}
		ids.set_index(0, 2);
		encoded.data[0].Slice(child, ids, 2);
		REQUIRE_FALSE(code.TrySelect(encoded, output, true));
#endif
	}
}

#ifdef SELFEVOL_TEST_LLVM
namespace {
// Test-only fixed arm for checking native diagnostics even if maintenance declines publication.
class FixedFilterProbe final : public FilterKernel {
public:
	mutable optional_ptr<std::atomic<idx_t>> direct;
	mutable optional_ptr<std::atomic<idx_t>> heads;
	bool single_key = false;
	bool ProbeIntegerHeads() const override {
		return single_key;
	}
	bool chain_only = false;
	std::optional<idx_t> TryDirect(const Vector &keys, array_ptr<const uint64_t> directory, int32_t minimum,
	                               Vector &pointers, SelectionVector &out, optional_ptr<SelectionVector> mapping,
	                               std::optional<array_ptr<bool>> flags, idx_t domain) const override {
		auto count = code->TryDirect(keys, directory, minimum, pointers, out, mapping, flags, domain);
		if (count && scanned) {
			*scanned += keys.size();
		} else if (!count) {
			++fallbacks;
		}
		return count;
	}
	std::optional<idx_t> TryHeads(const Vector &keys, const Vector &hashes, const JoinDirectory &table,
	                              Vector &pointers, SelectionVector &out) const override {
		if (chain_only) {
			return std::nullopt;
		}
		auto n = code->TryHeads(keys, hashes, table, pointers, out);
		if (n) {
			if (heads) {
				*heads += keys.size();
			}
			if ((table.number || single_key) && scanned) {
				*scanned += keys.size();
			}
		}
		return n;
	}
	explicit FixedFilterProbe(unique_ptr<FilterExecutable> code_p, std::atomic<idx_t> &fallbacks_p,
	                          optional_ptr<std::atomic<idx_t>> scanned_p = nullptr)
	    : code(std::move(code_p)), fallbacks(fallbacks_p), scanned(scanned_p) {
	}
	idx_t Id() const override {
		return 1;
	}
	const char *Implementation() const override {
		return "fixed_filter_probe";
	}
	std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output) const override {
		auto selected = code ? code->TrySelect(input, output, true) : std::nullopt;
		if (!selected) {
			++fallbacks;
		} else if (scanned) {
			*scanned += input.size();
		}
		return selected;
	}

	std::optional<idx_t> TryChain(const Vector &probe, const Vector &pointers, const SelectionVector &sel, idx_t n,
	                              idx_t offset, idx_t column, SelectionVector &out) const override {
		auto hits = code->TryChain(probe, pointers, sel, n, offset, column, out);
		if (hits && scanned) {
			*scanned += n;
			if (direct) {
				*direct += n;
			}
		}
		return hits;
	}
	std::optional<idx_t> TryCount(const DataChunk &input, std::optional<idx_t> selected) const override {
		auto count = code ? code->TryCount(input, nullptr, selected) : std::nullopt;
		if (!count) {
			++fallbacks;
		}
		return count;
	}
	std::optional<idx_t> TryScan(const Vector &column, const SelectionVector &sel, idx_t n,
	                             SelectionVector &output) const override {
		auto result = code ? code->TryScan(column, sel, n, output) : std::nullopt;
		if (result && scanned) {
			*scanned += n;
		}
		return result;
	}

private:
	unique_ptr<FilterExecutable> code;
	std::atomic<idx_t> &fallbacks;
	mutable optional_ptr<std::atomic<idx_t>> scanned;
};

void EnableProbe(ClientContext &ctx, const CompiledFilter &code, std::atomic<idx_t> &fallbacks,
                 optional_ptr<std::atomic<idx_t>> scanned = nullptr) {
	FilterExperiment::Enable(ctx, [&code, &fallbacks, scanned]() {
		return [&code, &fallbacks, scanned](const Expression &expr) -> unique_ptr<FilterKernel> {
			auto binding = FilterBinding::Lower(expr);
			if (!binding) {
				return nullptr;
			}
			auto rebound = code.Rebind(std::move(*binding));
			if (!rebound) {
				return nullptr;
			}
			return make_uniq<FixedFilterProbe>(std::move(rebound), fallbacks, scanned);
		};
	});
}
} // namespace

TEST_CASE("Self evolution constant filter fallback", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE sample AS SELECT CASE WHEN i%5=0 THEN NULL ELSE (i%7)::SMALLINT END k FROM range(4113) t(i)"));
	std::atomic<idx_t> refused {0};
	for (auto literal : {"NULL::INTEGER", "42", "'tag'"}) {
		auto sql = string("SELECT ") + literal + " FROM (SELECT * FROM sample LIMIT 4113) s WHERE k IN (1,4)";
		auto native = con.Query(sql);
		REQUIRE_FALSE(native->HasError());
		FilterExperiment::Enable(ctx, [&] {
			return [&](const Expression &expr) -> unique_ptr<FilterKernel> {
				auto binding = FilterBinding::Lower(expr);
				if (!binding || !binding->IsSmallIntSet()) {
					return nullptr;
				}
				return make_uniq<FixedFilterProbe>(make_uniq<CompiledFilter>(*binding, true), refused);
			};
		});
		test_hooks::EnableFusion(ctx, FusionMode::FUSED);
		auto actual = con.Query(sql);
		FilterExperiment::Disable(ctx);
		ProjectionExperiment::Disable(ctx);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(native->Equals(*actual));
	}
	REQUIRE(refused > 0);
}

static void CheckScanQueries(Connection &con, const vector<string> &queries, Value key = Value::DOUBLE(1),
                             ExpressionType op = ExpressionType::COMPARE_GREATERTHAN, const vector<string> &ids = {}) {
	auto &ctx = *con.context;
	auto expr = BoundComparisonExpression::Create(op, make_uniq<BoundReferenceExpression>(key.type(), 0),
	                                              make_uniq<BoundConstantExpression>(key));
	auto binding = FilterBinding::LowerScan(*expr);
	REQUIRE(binding);
	REQUIRE_FALSE(FilterBinding::Lower(*expr));
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	REQUIRE((ids.empty() || ids.size() == queries.size()));
	YihuDBFixedWindow build("scan");
	CompiledFilter code(*binding, true, SetVariant::LINEAR, pages);
	if (pages && !ids.empty()) {
		build.Built(*pages);
	}
	for (idx_t i = 0; i < queries.size(); i++) {
		auto &sql = queries[i];
		INFO(sql);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		std::atomic<idx_t> scanned {0}, fallbacks {0};
		auto enable = [&] {
			FilterExperiment::Enable(
			    ctx,
			    [&] {
				    return [&](const Expression &expression) -> unique_ptr<FilterKernel> {
					    auto next = FilterBinding::LowerScan(expression);
					    if (!next) {
						    return nullptr;
					    }
					    auto bound = code.Rebind(std::move(*next));
					    if (!bound) {
						    return nullptr;
					    }
					    return make_uniq<FixedFilterProbe>(std::move(bound), fallbacks, &scanned);
				    };
			    },
			    true);
		};
		enable();
		auto actual = con.Query(sql);
		FilterExperiment::Disable(ctx);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		std::printf("SCAN_TRACE,%llu,%llu\n", (unsigned long long)scanned.load(), (unsigned long long)fallbacks.load());
		REQUIRE(scanned > 0);
		REQUIRE(fallbacks == 0);
		if (!ids.empty()) {
			YihuDBFixedWindow(ids[i]).Measure(con, sql, enable, [&] { FilterExperiment::Disable(ctx); });
		}
	}
}

TEST_CASE("Self evolution scan and dictionary costs", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	auto cmp = BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHAN,
	                                             make_uniq<BoundReferenceExpression>(LogicalType::DOUBLE, 0),
	                                             make_uniq<BoundConstantExpression>(Value::DOUBLE(1023)));
	auto binding = FilterBinding::LowerScan(*cmp);
	REQUIRE(binding);
	CompiledFilter filter(*binding, true);
	constexpr idx_t n = STANDARD_VECTOR_SIZE;
	Vector numbers(LogicalType::DOUBLE), dict(LogicalType::VARCHAR);
	dict.Append(Value("abc"));
	dict.Append(Value("def"));
	SelectionVector sel(n), hits(n);
	for (idx_t i = 0; i < n; i++) {
		numbers.Append(Value::DOUBLE(i));
		sel.set_index(i, n - 1 - i);
	}
	DataChunk input, output;
	input.Initialize(ctx, {LogicalType::VARCHAR});
	output.Initialize(ctx, {LogicalType::BOOLEAN});
	SelectionVector ids(n);
	for (idx_t i = 0; i < n; i++) {
		ids.set_index(i, i % 2);
	}
	input.data[0].Dictionary(dict, 2, ids, n);
	input.CheckCardinality(n);
	ProgramBuilder b;
	auto col = b.LoadColumn(0, LogicalType::VARCHAR);
	auto literal = b.LoadConstant(0, LogicalType::VARCHAR);
	auto eq = b.Append({SuboperatorType::TEXT_EQUAL, {col, literal}});
	b.Append({SuboperatorType::EMIT_VALUES, {eq}});
	auto kernel = CompileProjection(std::move(b).FinishProjection().value());
	BoundReferenceExpression flag(LogicalType::BOOLEAN, 0);
	ExpressionExecutor consumer(ctx, flag);
	using Timer = std::chrono::steady_clock;
	for (bool flatten : {false, true}) {
		int64_t ns[7] = {};
		SelectionVector mapped(n);
		for (idx_t rep = 0; rep <= 2048; rep++) {
			auto start = Timer::now();
			auto mark = [&](idx_t i) {
				auto now = Timer::now();
				if (rep) {
					ns[i] += std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count();
				}
				start = now;
			};
			DataChunk slice;
			slice.InitializeEmpty({LogicalType::DOUBLE});
			slice.data[0].Slice(numbers, sel, n);
			slice.CheckCardinality(n);
			mark(0);
			auto count = filter.TrySelect(slice, hits, true);
			mark(1);
			for (idx_t j = 0; j < count.value(); j++) {
				hits.set_index(j, sel.get_index(hits.get_index(j)));
			}
			mark(2);
			output.Reset();
			auto success = kernel->TryProjectBatch(input, {0}, {Value("abc")}, {output.data[0]});
			output.CheckCardinality(n);
			mark(3);
			if (flatten) {
				output.data[0].Flatten();
			}
			mark(4);
			auto selected = consumer.SelectExpression(output, hits);
			mark(5);
			auto indexed = filter.TryScan(numbers, sel, n, mapped);
			mark(6);
			REQUIRE(indexed == count);
			REQUIRE(mapped.get_index(0) == n - 1);
			REQUIRE(mapped.get_index(*count - 1) == 1024);
			REQUIRE(success);
			REQUIRE(count.value() == n - 1024);
			REQUIRE(selected == n / 2);
		}
		std::printf("PATH_COST,%u", unsigned(flatten));
		for (auto elapsed : ns) {
			std::printf(",%lld", (long long)elapsed);
		}
		std::printf("\n");
	}
}
static void CheckCompiledPredicate(Connection &con, const string &sql, bool boundary, const string &id = "",
                                   const string &reuse = "", bool scan = false, bool single_key = false,
                                   bool chain_only = false) {
	using Clock = std::chrono::steady_clock;
	auto start = Clock::now();
	bool costs = reuse.empty() && boundary && !id.empty() && std::getenv("YIHUDB_PROBE_COSTS");
	auto &ctx = *con.context;
	auto install = [&](FilterExperiment::Capture capture) {
		if (boundary) {
			FilterExperiment::EnableBoundary(ctx, std::move(capture), single_key);
		} else {
			FilterExperiment::Enable(ctx, std::move(capture), scan);
		}
	};
	std::optional<FilterBinding> shape;
	install([&] {
		return [&](const Expression &expr) -> unique_ptr<FilterKernel> {
			if (!shape) {
				shape = scan ? FilterBinding::LowerScan(expr) : FilterBinding::LowerRow(expr);
			}
			return nullptr;
		};
	});
	const bool sample = costs && single_key && std::getenv("YIHUDB_SAMPLE_PROBE");
	const string calibration =
	    sample ? "SELECT sum(v) FROM (SELECT (31000*(hash(i)%IF(i%5=0,61000,32)))::INTEGER id FROM range(300000) t(i)) "
	             "fact JOIN (SELECT (i*31000)::INTEGER id,(i%97)::INTEGER v FROM range(60000) t(i)) dim USING(id)"
	           : sql;
	auto expected = con.Query(calibration);
	FilterExperiment::Disable(ctx);
	REQUIRE_FALSE(expected->HasError());
	REQUIRE(shape);
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	auto observed_at = Clock::now();
	YihuDBFixedWindow build(id);
	auto code = make_uniq<CompiledFilter>(*shape, true, SetVariant::LINEAR, pages);
	if (pages && !id.empty()) {
		build.Built(*pages);
	}
	std::atomic<idx_t> rows {0}, refused {0}, direct {0}, heads {0};
	auto enable = [&] {
		install([&] {
			return [&](const Expression &expr) -> unique_ptr<FilterKernel> {
				auto next = scan ? FilterBinding::LowerScan(expr) : FilterBinding::LowerRow(expr);
				if (!next) {
					return nullptr;
				}
				auto bound = code->Rebind(std::move(*next));
				if (!bound) {
					return nullptr;
				}
				auto probe = make_uniq<FixedFilterProbe>(std::move(bound), refused, &rows);
				probe->direct = &direct;
				probe->heads = &heads;
				probe->single_key = single_key;
				probe->chain_only = chain_only;
				return std::move(probe);
			};
		});
	};
	auto run = [&](const string &key, const string &query) {
		rows = 0;
		refused = 0;
		enable();
		auto actual = con.Query(sample ? calibration : query);
		FilterExperiment::Disable(ctx);
		if (actual->HasError()) {
			FAIL(actual->GetError());
		}
		REQUIRE(expected->Equals(*actual));
		INFO(query);
		CAPTURE(refused.load());
		REQUIRE(rows > 0);
		const auto chain_rows = direct.load();
		std::printf("HASH_PROBED,%s,%llu\n", key.c_str(), (unsigned long long)heads.exchange(0));
		std::printf("DIRECT_PAIRS,%s,%llu\n", key.c_str(), (unsigned long long)direct.exchange(0));
		std::printf("PREDICATE_HITS,%s,%llu,%llu\n", key.c_str(), (unsigned long long)rows.load(),
		            (unsigned long long)refused.load());
		if (costs) {
			REQUIRE(refused.load() == 0);
			auto ready = Clock::now();
			idx_t hit = rows.load();
			auto measure = [&](const string &tag, const string &statement, idx_t required) {
				YihuDBFixedWindow(tag).Measure(
				    con, statement,
				    [&] {
					    rows = 0;
					    enable();
				    },
				    [&] {
					    FilterExperiment::Disable(ctx);
					    if (sample && required) {
						    REQUIRE(rows.load() > 0);
						    if (!hit) {
							    hit = rows.load();
						    }
						    REQUIRE(rows.load() == hit);
					    } else {
						    REQUIRE(rows.load() == required);
					    }
					    REQUIRE(refused.load() == 0);
				    });
			};
			REQUIRE(std::getenv("YIHUDB_FIXED_WINDOW"));
			if (sample) {
				hit = 0;
			}
			measure(key, query, sample ? 1 : hit);
			if (sample) {
				std::printf("SAMPLE_PROBE,%s,%llu\n", key.c_str(), (unsigned long long)hit);
			}
			string control = "SELECT i FROM range(3) t(i)";
			REQUIRE_NO_FAIL(con.Query(control));
			measure("control_" + key, control, 0);
			auto retire = Clock::now();
			code.reset();
			REQUIRE(pages);
			REQUIRE(pages->reserved == 0);
			auto ns = [](Clock::time_point a, Clock::time_point b) {
				return (long long)std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count();
			};
			std::printf("PROBE_COST,%s,%lld,%lld,%lld,%llu\n", key.c_str(), ns(start, observed_at),
			            ns(observed_at, ready), ns(retire, Clock::now()), (unsigned long long)hit);
		} else if (!key.empty()) {
			if (chain_only) {
				REQUIRE(chain_rows > 0);
				REQUIRE(chain_rows == rows.load());
				REQUIRE(refused.load() == 0);
			}
			YihuDBFixedWindow(key).Measure(
			    con, query, enable,
			    [&] {
				    FilterExperiment::Disable(ctx);
				    if (chain_only) {
					    REQUIRE(direct.exchange(0) == chain_rows);
					    REQUIRE(heads.load() == 0);
					    REQUIRE(refused.load() == 0);
				    }
			    },
			    chain_only ? YihuDBReusePairs(4) : 4);
		}
	};
	run(id, sql);
	if (!reuse.empty()) {
		auto next = YihuDBQuery(std::getenv("YIHUDB_COVERAGE_ROOT"), reuse);
		expected = con.Query(next);
		REQUIRE_FALSE(expected->HasError());
		run(reuse, next);
	}
}

TEST_CASE("Self evolution mixed order predicates", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE mixed AS SELECT i,(i%11)::SMALLINT s,(i%73)::INTEGER k, CASE WHEN i%7=0 THEN 'NaN'::DOUBLE WHEN "
	    "i%17=0 THEN NULL ELSE (i%3)::DOUBLE END x, 't'||(i%9)::VARCHAR label,DATE "
	    "'2020-01-01'+NULLIF(i%13,0)::INTEGER d,DATE '2020-01-03'+(i%11)::INTEGER e FROM range(100001) t(i)"));
	for (string keys : {"s,i DESC", "i,k", "x,i", "label DESC,i"}) {
		CheckCompiledPredicate(con, "SELECT i FROM mixed ORDER BY " + keys + " LIMIT 7", true);
	}
	CheckCompiledPredicate(con, "SELECT count(*) FROM (SELECT * FROM mixed LIMIT 100001) t WHERE d IS NOT NULL AND e<d",
	                       false);
	CheckCompiledPredicate(con, "SELECT count(*) FROM mixed WHERE s NOT IN (1,3)", false, "", "", true);
}

TEST_CASE("Self evolution YihuDB mixed predicates", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	if (std::getenv("YIHUDB_MIXED_OUTPUTS")) {
		CheckCompiledPredicate(con, YihuDBQuery(root, "Q270"), false, "Q270", "", true);
		CheckCompiledPredicate(con, YihuDBQuery(root, "Q591"), false, "Q591");
		return;
	}
	for (string id : {"Q38", "Q59", "Q373", "Q416", "Q270", "Q591", "Q570"}) {
		CheckCompiledPredicate(con, YihuDBQuery(root, id), id != "Q270" && id != "Q591", id, "", id == "Q270");
	}
}

TEST_CASE("Self evolution YihuDB boundary reuse", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	CheckCompiledPredicate(con, YihuDBQuery(root, "Q184"), true, "Q184", "Q417");
}

#ifdef SELFEVOL_JITLINK_BUDGET
TEST_CASE("Self evolution observed sparse positions", "[.][selfevol]") {
	auto expr = BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL,
	                                              make_uniq<BoundReferenceExpression>(LogicalType::VARCHAR, 0),
	                                              make_uniq<BoundConstantExpression>(Value("hit")));
	auto native = ExpressionFilterExecutor::TryCreate(*expr);
	REQUIRE(native);
	SelectionVector ids(32);
	for (idx_t j = 0; j < 32; j++) {
		ids.set_index(j, j % 8);
	}
	for (idx_t hits : {0U, 1U, 4U, 5U, 8U}) {
		Vector values(LogicalType::VARCHAR);
		{
			auto writer = FlatVector::Writer<string_t>(values, 8);
			for (idx_t j = 0; j < 8; j++) {
				writer.WriteValue(string_t(j < hits ? "hit" : "miss"));
			}
		}
		auto work = make_shared_ptr<FilterWork>();
		auto cache = ObserveScanCache(*native, values, 8, work);
		REQUIRE(cache->CanSkipAll() == (hits == 0));
		REQUIRE(cache->CanAcceptAll() == (hits == 8));
		SelectionVector sel;
		idx_t count = 32;
		cache->Filter(ids, sel, count);
		REQUIRE(count == 4 * hits);
		for (idx_t j = 0; j < count; j++) {
			REQUIRE(sel.get_index(j) == (j / hits) * 8 + j % hits);
		}
		auto sparse = hits && hits <= SparseSelection::CAPACITY && SparseSelection::Available();
		REQUIRE(work->eligible_rows == (sparse ? 32 : 0));
		SelectionVector subset(2);
		subset.set_index(0, 0);
		subset.set_index(1, 7);
		count = 2;
		cache->Filter(ids, subset, count);
		REQUIRE(count == (hits == 8 ? 2 : hits ? 1 : 0));
		REQUIRE(work->eligible_rows == (sparse ? 32 : 0));
	}
}

static unique_ptr<Expression> IndexedPredicate(const string &kind) {
	auto cmp = [](ExpressionType op, Value value) {
		return BoundComparisonExpression::Create(op, make_uniq<BoundReferenceExpression>(value.type(), 0),
		                                         make_uniq<BoundConstantExpression>(value));
	};
	using E = ExpressionType;
	if (kind == "date") {
		return cmp(E::COMPARE_EQUAL, Value::DATE(date_t(111)));
	}
	if (kind == "threshold") {
		return cmp(E::COMPARE_GREATERTHANOREQUALTO, Value::SMALLINT(5));
	}
	if (kind == "exclude") {
		return cmp(E::COMPARE_NOTEQUAL, Value::SMALLINT(10));
	}
	if (kind == "before") {
		return cmp(E::COMPARE_LESSTHAN, Value("sample"));
	}
	if (kind == "valid") {
		return make_uniq<BoundOperatorExpression>(E::OPERATOR_IS_NOT_NULL, LogicalType::BOOLEAN,
		                                          make_uniq<BoundReferenceExpression>(LogicalType::VARCHAR, 0));
	}
	vector<unique_ptr<Expression>> terms;
	if (kind == "range") {
		terms.push_back(cmp(E::COMPARE_GREATERTHANOREQUALTO, Value::BIGINT(100)));
		terms.push_back(cmp(E::COMPARE_LESSTHANOREQUALTO, Value::BIGINT(102)));
		return BoundConjunctionExpression::Create(E::CONJUNCTION_AND, std::move(terms));
	}
	REQUIRE(kind == "outside");
	terms.push_back(cmp(E::COMPARE_EQUAL, Value::SMALLINT(10)));
	terms.push_back(cmp(E::COMPARE_EQUAL, Value::SMALLINT(11)));
	return make_uniq<BoundOperatorExpression>(E::OPERATOR_NOT, LogicalType::BOOLEAN,
	                                          BoundConjunctionExpression::Create(E::CONJUNCTION_OR, std::move(terms)));
}

TEST_CASE("Self evolution indexed comparison shapes", "[.][selfevol]") {
	for (auto kind : {"date", "threshold", "exclude", "outside", "before", "valid", "range"}) {
		INFO(kind);
		auto binding = FilterBinding::LowerScan(*IndexedPredicate(kind));
		REQUIRE(binding);
		REQUIRE(binding->Graph().IsIndexedComparison());
		REQUIRE(KernelABI::PublishedFilter(binding->Graph()));
		REQUIRE_FALSE(KernelABI::PublishedFilter(binding->Graph(), true));
	}
	auto unsupported = BoundComparisonExpression::Create(ExpressionType::COMPARE_LESSTHAN,
	                                                     make_uniq<BoundReferenceExpression>(LogicalType::SMALLINT, 0),
	                                                     make_uniq<BoundConstantExpression>(Value::SMALLINT(1)));
	auto binding = FilterBinding::LowerScan(*unsupported);
	REQUIRE(binding);
	REQUIRE_FALSE(binding->Graph().IsIndexedComparison());
}

enum class ScanFamily { DATE, CONTAINS, CONTAINS_BY_DATE, DOUBLE, CONSTANT_FILTER, ROW_SET, ROW_LESS };
static void CheckScanAdmission(ScanFamily family) {
	const bool membership = family == ScanFamily::ROW_SET;
	const bool row = membership || family == ScanFamily::ROW_LESS;
	bool fusion = family == ScanFamily::CONSTANT_FILTER;
	bool split = fusion && std::getenv("YIHUDB_SPLIT");
	bool count_sink = fusion && !split && std::getenv("YIHUDB_COUNT_SINK");
	auto mode = count_sink ? FusionMode::SCAN_COUNT : split ? FusionMode::SPLIT : FusionMode::FUSED;
	bool date_order = family == ScanFamily::CONTAINS_BY_DATE;
	auto indexed = family == ScanFamily::DATE ? std::getenv("YIHUDB_INDEXED_SCAN") : nullptr;
	bool equality = family == ScanFamily::CONTAINS && std::getenv("YIHUDB_SCAN_EQUALITY");
	bool text = date_order || family == ScanFamily::CONTAINS;
	bool threshold = family == ScanFamily::DOUBLE;
	bool integer = threshold && std::getenv("YIHUDB_INTEGER_SCAN");
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root || (!row && !fusion && !SparseSelection::Available())) {
		return;
	}
	using Clock = std::chrono::steady_clock;
	auto micros = [](Clock::time_point start) {
		return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
	};
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto &ctx = *con.context;
	auto catalog = KernelCatalog::Get(ctx);
	bool reverse = std::getenv("YIHUDB_REVERSE") != nullptr;
	unique_ptr<Expression> expr;
	if (membership) {
		expr = BigIntSetPredicate({7, 21});
	} else if (row) {
		expr = BoundComparisonExpression::Create(ExpressionType::COMPARE_LESSTHAN,
		                                         make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0),
		                                         make_uniq<BoundConstantExpression>(Value::BIGINT(17)));
	} else if (indexed) {
		expr = IndexedPredicate(indexed);
	} else if (fusion) {
		vector<unique_ptr<Expression>> terms;
		auto keys = std::getenv("YIHUDB_SET_CAPACITY_THREE") ? vector<int16_t> {7, 9, 11} : vector<int16_t> {7, 11};
		for (auto key : keys) {
			terms.push_back(BoundComparisonExpression::Create(
			    ExpressionType::COMPARE_EQUAL, make_uniq<BoundReferenceExpression>(LogicalType::SMALLINT, 0),
			    make_uniq<BoundConstantExpression>(Value::SMALLINT(key))));
		}
		expr = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR, std::move(terms));
	} else if (integer) {
		expr = BoundComparisonExpression::Create(std::getenv("YIHUDB_UPPER_SCAN")
		                                             ? ExpressionType::COMPARE_LESSTHANOREQUALTO
		                                             : ExpressionType::COMPARE_GREATERTHAN,
		                                         make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0),
		                                         make_uniq<BoundConstantExpression>(Value::BIGINT(17)));
	} else if (threshold) {
		expr = BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHAN,
		                                         make_uniq<BoundReferenceExpression>(LogicalType::DOUBLE, 0),
		                                         make_uniq<BoundConstantExpression>(Value::DOUBLE(17)));
	} else if (text) {
		expr = equality
		           ? BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL,
		                                               make_uniq<BoundReferenceExpression>(LogicalType::VARCHAR, 0),
		                                               make_uniq<BoundConstantExpression>(Value("match")))
		           : FilterBinding::ContainsPredicate("match");
	} else {
		vector<unique_ptr<Expression>> terms;
		for (bool upper : {false, true}) {
			terms.push_back(BoundComparisonExpression::Create(
			    upper ? ExpressionType::COMPARE_LESSTHANOREQUALTO : ExpressionType::COMPARE_GREATERTHANOREQUALTO,
			    make_uniq<BoundReferenceExpression>(LogicalType::DATE, 0),
			    make_uniq<BoundConstantExpression>(Value::DATE(date_t(upper ? 102 : 100)))));
		}
		expr = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(terms));
	}
	auto binding = row      ? FilterBinding::LowerRow(*expr)
	               : fusion ? FilterBinding::Lower(*expr)
	                        : FilterBinding::LowerScan(*expr);
	REQUIRE(binding);
	REQUIRE((membership  ? binding->IsBigIntSet()
	         : row       ? binding->Graph().IsBigIntPredicate()
	         : indexed   ? binding->Graph().IsIndexedComparison()
	         : fusion    ? binding->IsSmallIntSet()
	         : integer   ? binding->Graph().IsBigIntThreshold()
	         : threshold ? binding->Graph().IsDoubleThreshold()
	                     : binding->Graph().IsDictionaryPredicate()));
	// Replay the native cache selector on independent dictionaries. Charge only the indexed portion.
	constexpr idx_t n = STANDARD_VECTOR_SIZE;
	const idx_t pairs = row || (text && std::getenv("YIHUDB_LONG_SCAN")) ? 16
	                    : threshold                                      ? 12
	                    : (fusion || text)                               ? 8
	                                                                     : 24;
	const idx_t blocks = ((row || fusion) ? 32000000 : threshold ? 16000000 : text ? 100000000 : 30000000) / n;
	DataChunk training;
	ExpressionExecutor executor(ctx, *expr);
	if (fusion) {
		training.Initialize(ctx, {LogicalType::SMALLINT});
		{
			auto writer = FlatVector::Writer<int16_t>(training.data[0], n);
			for (idx_t j = 0; j < n; j++) {
				writer.WriteValue(static_cast<int16_t>(7 + (j * 113) % 5));
			}
		}
		training.CheckCardinality(n);
	} else if (integer || row) {
		training.Initialize(ctx, {LogicalType::BIGINT});
		{
			auto writer = FlatVector::Writer<int64_t>(training.data[0], n);
			for (idx_t j = 0; j < n; j++) {
				writer.WriteValue((j * 173) % 61);
			}
		}
		training.CheckCardinality(n);
	} else if (threshold) {
		training.Initialize(ctx, {LogicalType::DOUBLE});
		{
			auto writer = FlatVector::Writer<double>(training.data[0], n);
			for (idx_t j = 0; j < n; j++) {
				writer.WriteValue(double((j * 173) % 61));
			}
		}
		training.CheckCardinality(n);
	}
	std::array<bool, 4096> mask {};
	for (idx_t j = 0; j < mask.size(); j++) {
		mask[j] = text ? j == 4 : j >= 100 && j <= 102;
	}
	SelectionVector ids(n), output(n);
	for (idx_t j = 0; j < n; j++) {
		ids.set_index(j, (j * 373 + 37) % (text ? 23 : mask.size()));
	}
	int64_t delta = 0;
	for (idx_t rep = 0; rep < pairs; rep++) {
		idx_t totals[2] = {};
		for (idx_t pos = 0; pos < 2; pos++) {
			auto observe = pos ^ reverse ^ (rep % 2);
			FilterWork work;
			auto start = Clock::now();
			for (idx_t j = 0; j < blocks; j++) {
				auto hits =
				    (row || fusion || threshold)
				        ? executor.SelectExpression(training, output)
				        : SelectionVector::SelectFromBoolean(mask.data(), &ids, n, array_ptr<sel_t>(output.data(), n));
				totals[observe] += hits;
			}
			if (observe) {
				auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
				work.Add(blocks * n, totals[observe], true, ns);
				catalog->Commit(binding->Graph(), 0, work);
			}
			delta += observe ? -micros(start) : micros(start);
		}
		REQUIRE(totals[0] == totals[1]);
	}
	MaintenanceLimits limits;
	limits.observation_ns = MaxValue<int64_t>(0, -delta) * 1000;
	limits.lifetime_ns = 120000000000ULL;
	limits.max_byte_seconds = 120ULL << 20;
	auto start = Clock::now();
	auto report = catalog->RunMaintenance(ctx,
	                                      family == ScanFamily::ROW_LESS ? MaintenanceSource::FLAT_SCAN
	                                      : indexed                      ? MaintenanceSource::DICTIONARY_SCAN
	                                      : integer                      ? MaintenanceSource::FLAT_SCAN
	                                                                     : MaintenanceSource::REPLAY,
	                                      pairs, limits);
	auto prep = micros(start);
	std::printf("DICT_PREP,%u,%llu,%lld,%lld,%.0f,%.0f,%.0f,%llu,%llu\n", static_cast<uint32_t>(report.status),
	            (unsigned long long)report.version, (long long)delta, (long long)prep, report.native_ns,
	            report.fixed_ns, report.savings_ns, (unsigned long long)report.reserved_jit_bytes,
	            (unsigned long long)report.worker_peak_rss);
	std::fflush(stdout);
	if (row && report.status == MaintenanceStatus::UNPROFITABLE) {
		REQUIRE(report.selected);
		REQUIRE(report.selected->graph.Matches(binding->Graph()));
		REQUIRE(catalog->LiveSlots() == 0);
		REQUIRE(catalog->ReservedJitBytes() == 0);
		return;
	}
	REQUIRE(report.status == MaintenanceStatus::PUBLISHED);
	REQUIRE(report.validation_rows > 0);
	if (indexed) {
		REQUIRE(report.dictionary_scan);
		auto snapshot = catalog->Capture();
		auto candidate = snapshot.Lookup(binding->Graph());
		REQUIRE(candidate);
		REQUIRE(candidate->dictionary_scan);
	}
	std::atomic<idx_t> rows {0}, failures {0};
	if (threshold) {
		auto lease = catalog->Acquire(*binding);
		REQUIRE(lease);
		REQUIRE(lease->TrySelect(training, output) == executor.SelectExpression(training, ids));
		FlatVector::ValidityMutable(training.data[0]).SetInvalid(2);
		REQUIRE_FALSE(lease->TrySelect(training, output));
		training.data[0].Slice(ids, 16);
		training.CheckCardinality(16);
		REQUIRE_FALSE(lease->TrySelect(training, output));
	}
	struct BatchStats {
		idx_t batches = 0, short_batches = 0, flat = 0, indexed = 0, entries = 0, hits = 0, declined = 0;
	} stats;
	class ScanProbe final : public FilterKernel {
	public:
		ScanProbe(unique_ptr<FilterKernel> lease_p, std::atomic<idx_t> &rows_p, std::atomic<idx_t> &failures_p,
		          BatchStats &stats_p)
		    : lease(std::move(lease_p)), rows(rows_p), failures(failures_p), stats(stats_p) {
		}
		idx_t Id() const override {
			return lease->Id();
		}
		const char *Implementation() const override {
			return lease->Implementation();
		}
		std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output) const override {
			return Record(input, lease->TrySelect(input, output));
		}
		std::optional<idx_t> TryCount(const DataChunk &input, std::optional<idx_t> selected) const override {
			auto count = lease->TryCount(input, selected);
			stats.batches++;
			stats.short_batches += input.size() != STANDARD_VECTOR_SIZE;
			auto &col = input.data[0];
			if (col.GetVectorType() == VectorType::DICTIONARY_VECTOR) {
				stats.indexed += input.size();
				stats.entries += DictionaryVector::Child(col).size();
			} else if (col.GetVectorType() == VectorType::FLAT_VECTOR) {
				stats.flat += input.size();
			}
			if (count) {
				stats.hits += *count;
			} else {
				stats.declined += input.size();
			}
			return Record(input, count);
		}
		std::optional<idx_t> Record(const DataChunk &input, std::optional<idx_t> count) const {
			if (count) {
				rows += input.size();
			} else {
				++failures;
			}
			return count;
		}

	private:
		unique_ptr<FilterKernel> lease;
		std::atomic<idx_t> &rows, &failures;
		BatchStats &stats;
	};
	auto enable = [&] {
		FilterExperiment::Enable(
		    ctx,
		    [&] {
			    auto snapshot = catalog->Capture();
			    return [&, snapshot](const Expression &expression) -> unique_ptr<FilterKernel> {
				    auto next = row      ? FilterBinding::LowerRow(expression)
				                : fusion ? FilterBinding::Lower(expression)
				                         : FilterBinding::LowerScan(expression);
				    if (!next) {
					    return nullptr;
				    }
				    auto candidate = snapshot.LookupBinding(*next);
				    if (!candidate) {
					    return nullptr;
				    }
				    auto lease = catalog->Bind(snapshot, *candidate, std::move(*next));
				    if (!lease || lease->Id() != report.version) {
					    throw InternalException("Unexpected scan lease");
				    }
				    return make_uniq<ScanProbe>(std::move(lease), rows, failures, stats);
			    };
		    },
		    !fusion && !row);
		if (fusion) {
			test_hooks::EnableFusion(ctx, mode);
		}
	};
	int64_t savings = 0, control = 0;
	vector<string> ids_to_test = row          ? vector<string> {membership ? "Q274" : "Q491", "control"}
	                             : fusion     ? vector<string> {"Q268", "Q269", "control"}
	                             : threshold  ? vector<string> {"Q281", "Q73", "control"}
	                             : date_order ? vector<string> {"Q220", "Q251", "control"}
	                             : text       ? vector<string> {"Q217", "Q247", "control"}
	                                          : vector<string> {"Q31", "Q121", "control"};
	if (auto holdout = std::getenv("YIHUDB_SCAN_HOLDOUT")) {
		ids_to_test = StringUtil::Split(holdout, ',');
		REQUIRE(ids_to_test.size() >= (indexed || equality || (integer && std::getenv("YIHUDB_REUSE_PAIRS")) ? 1 : 2));
		unordered_set<string> seen;
		for (auto &key : ids_to_test) {
			REQUIRE(seen.insert(key).second);
			REQUIRE(key.size() > 1);
			REQUIRE(key.front() == 'Q');
			REQUIRE(key.find_first_not_of("0123456789", 1) == string::npos);
		}
		ids_to_test.push_back("control");
	}
	const idx_t holdout_pairs = YihuDBReusePairs(pairs / 2);
	for (auto &id : ids_to_test) {
		auto sql = id == "control"
		               ? string(indexed ? "SELECT count(*) FROM test.cust WHERE id=7"
		                                : "SELECT count(*) FROM test.cust WHERE created_at=DATE '2018-02-01'")
		               : YihuDBQuery(root, id);
		stats = {};
		failures = 0;
		rows = 0;
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		enable();
		if (fusion && id != "control") {
			auto plan = con.Query("EXPLAIN " + sql)->ToString();
			REQUIRE((plan.find(count_sink ? "Fused Scan Count" : "Fused Constant Filter") != string::npos) == !split);
		}
		auto actual = con.Query(sql);
		FilterExperiment::Disable(ctx);
		if (fusion) {
			ProjectionExperiment::Disable(ctx);
		}
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		std::printf("DICT_TRACE,%s,%llu,%llu\n", id.c_str(), (unsigned long long)rows.load(),
		            (unsigned long long)failures.load());
		std::fflush(stdout);
		if (fusion && !split) {
			std::printf("COUNT_LAYOUT,%s,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n", id.c_str(),
			            (unsigned long long)stats.batches, (unsigned long long)stats.short_batches,
			            (unsigned long long)stats.flat, (unsigned long long)stats.indexed,
			            (unsigned long long)stats.entries, (unsigned long long)stats.hits,
			            (unsigned long long)stats.declined);
			REQUIRE(stats.flat + stats.indexed == rows.load() + stats.declined);
		} else if (!integer) {
			REQUIRE(failures.load() == 0);
		}
		if ((text || integer) && std::getenv("YIHUDB_AUDIT_SCAN") && id != "control" &&
		    (!rows.load() || failures.load())) {
			std::printf("%s,%s\n", failures.load() ? "SCAN_DECLINED" : "SCAN_NO_WORK", id.c_str());
			continue;
		}
		REQUIRE((id == "control" ? rows.load() == 0 : rows.load() > 0));
		for (idx_t rep = 0; rep < holdout_pairs; rep++) {
			auto executed = catalog->ExecutedRows(report);
			unique_ptr<QueryResult> result[2];
			int64_t us[2];
			for (idx_t pos = 0; pos < 2; pos++) {
				auto arm = pos ^ reverse ^ (rep % 2);
				auto begin = Clock::now();
				if (arm) {
					if (row) {
						KernelCatalog::EnableExperiment(ctx);
					} else if (fusion) {
						KernelCatalog::EnableExperiment(ctx);
						test_hooks::EnableFusion(ctx, mode);
					} else {
						KernelCatalog::EnableScanExperiment(ctx);
					}
				}
				result[arm] = con.Query(sql);
				if (arm) {
					FilterExperiment::Disable(ctx);
					if (fusion) {
						ProjectionExperiment::Disable(ctx);
					}
				}
				us[arm] = micros(begin);
				REQUIRE_FALSE(result[arm]->HasError());
			}
			REQUIRE(result[0]->Equals(*result[1]));
			auto after = catalog->ExecutedRows(report);
			REQUIRE_FALSE(report.retention->Released());
			REQUIRE(after >= executed);
			REQUIRE((id == "control" ? after == executed : after > executed));
			std::printf("DICT_EXEC,%s,%llu\n", id.c_str(), (unsigned long long)(after - executed));
			std::printf("DICT_PAIR,%s,%u,%lld,%lld\n", id.c_str(), unsigned(reverse ^ (rep % 2)), (long long)us[0],
			            (long long)us[1]);
			(id == "control" ? control : savings) += us[0] - us[1];
		}
	}
	REQUIRE(catalog->LiveSlots() == 1);
	start = Clock::now();
	catalog->Retire(false);
	auto retire = micros(start);
	REQUIRE(catalog->LiveSlots() == 0);
	REQUIRE(catalog->ReservedJitBytes() == 0);
	REQUIRE(report.retention->Released());
	std::printf("DICT_NET,%lld,%lld,%lld,%.3f\n", (long long)(savings + MinValue<int64_t>(0, delta) - prep - retire),
	            (long long)control, (long long)retire, report.retention->ByteSeconds().value());
}

TEST_CASE("Self evolution YihuDB row set admission", "[.][selfevol]") {
	CheckScanAdmission(ScanFamily::ROW_SET);
}
TEST_CASE("Self evolution YihuDB row comparison admission", "[.][selfevol]") {
	CheckScanAdmission(ScanFamily::ROW_LESS);
}
TEST_CASE("Self evolution YihuDB constant filter admission", "[.][selfevol]") {
	CheckScanAdmission(ScanFamily::CONSTANT_FILTER);
}
TEST_CASE("Self evolution YihuDB date admission", "[.][selfevol]") {
	CheckScanAdmission(ScanFamily::DATE);
}
TEST_CASE("Self evolution YihuDB contains admission", "[.][selfevol]") {
	CheckScanAdmission(ScanFamily::CONTAINS);
}
TEST_CASE("Self evolution YihuDB contains by date", "[.][selfevol]") {
	CheckScanAdmission(ScanFamily::CONTAINS_BY_DATE);
}
TEST_CASE("Self evolution YihuDB double admission", "[.][selfevol]") {
	CheckScanAdmission(ScanFamily::DOUBLE);
}
TEST_CASE("Self evolution scan decode contracts", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db), other(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	auto pages = make_shared_ptr<JitPageBudget>(16 << 20);
	for (bool builtin : {false, true}) {
		auto kernel = builtin ? ByteEquality::Builtin() : ByteEquality::Compile(pages);
		vector<uint8_t> a(4098, 63), b = a;
		for (idx_t n : {64U, 65U, 127U, 128U, 129U, 4097U}) {
			array_ptr<const uint8_t> left(a.data() + 1, n), right(b.data() + 1, n);
			REQUIRE(kernel->Equal(left, right));
			REQUIRE_FALSE(kernel->Equal(left, {b.data(), n - 1}));
			for (idx_t j = 1; j <= n; j++) {
				b[j] ^= 1;
				REQUIRE_FALSE(kernel->Equal(left, right));
				b[j] ^= 1;
			}
		}
		REQUIRE_FALSE(kernel->Equal({a.data(), 63}, {b.data(), 63}));
		auto path = TestCreatePath("scan_decode.parquet");
		auto write = [&](int32_t value) {
			REQUIRE_NO_FAIL(con.Query("COPY (SELECT i+" + std::to_string(value) + " k FROM range(12000) t(i)) TO '" +
			                          path + "' (FORMAT PARQUET,COMPRESSION UNCOMPRESSED)"));
		};
		write(100);
		auto sql = "SELECT sum(k) FROM read_parquet('" + path + "') WHERE k<200";
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto state = make_shared_ptr<ScanDecode>(ctx, pages, nullptr);
		REQUIRE_THROWS(ScanDecode::Enable(*other.context, state));
		ScanDecode::Enable(ctx, state);
		REQUIRE_NO_FAIL(con.Query(sql));
		std::printf("DECODE_STATS,%llu,%llu,%llu\n", (unsigned long long)state->stored.load(),
		            (unsigned long long)state->misses.load(), (unsigned long long)pages->reserved.load());
		REQUIRE(state->stored == 1);
		REQUIRE(state->hits == 0);
		ScanDecode::Disable(ctx);
		state->Install(std::move(kernel));
		ScanDecode::Enable(ctx, state);
		auto actual = con.Query(sql);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		REQUIRE(state->hits > 0);
		REQUIRE_FALSE(ScanDecode::Get(*other.context));
		auto hits = state->hits.load();
		write(300);
		auto replaced = con.Query(sql);
		REQUIRE_FALSE(replaced->HasError());
		REQUIRE(state->hits == hits);
		ScanDecode::Disable(ctx);
		auto native = con.Query(sql);
		REQUIRE_FALSE(native->HasError());
		REQUIRE(native->Equals(*replaced));
		state.reset();
		REQUIRE(pages->reserved == 0);
		auto tiny = make_shared_ptr<JitPageBudget>(1);
		state = make_shared_ptr<ScanDecode>(ctx, tiny, nullptr);
		ScanDecode::Enable(ctx, state);
		REQUIRE_NO_FAIL(con.Query(sql));
		ScanDecode::Disable(ctx);
		REQUIRE(state->stored == 0);
		REQUIRE(tiny->reserved == 0);
		REQUIRE_THROWS(state->Install(ByteEquality::Compile(pages)));
		REQUIRE(pages->reserved == 0);
	}
}
TEST_CASE("Self evolution YihuDB native footer cache", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	auto ids = std::getenv("YIHUDB_DECODE");
	if (!root || !ids) {
		return;
	}
	using Clock = std::chrono::steady_clock;
	auto elapsed = [](Clock::time_point start) {
		return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
	};
	DuckDB native_db(nullptr), fixed_db(nullptr);
	Connection native(native_db), fixed(fixed_db);
	for (auto client : vector<reference<Connection>> {native, fixed}) {
		SetupYihuDB(client.get(), root);
		REQUIRE_NO_FAIL(client.get().Query("SET threads=1"));
		REQUIRE_NO_FAIL(client.get().Query("SET parquet_metadata_cache=true"));
	}
	auto &ctx = *fixed.context;
	bool reverse = std::getenv("YIHUDB_REVERSE") != nullptr;
	auto start = Clock::now();
	auto pages = make_shared_ptr<JitPageBudget>(64ULL << 20);
	auto state = make_shared_ptr<ScanDecode>(ctx, pages, nullptr);
	auto setup = elapsed(start);
	auto pair = [&](const string &label, const string &sql, idx_t i) {
		unique_ptr<QueryResult> results[2];
		int64_t times[2];
		bool swap = reverse ^ (i % 4 == 1 || i % 4 == 2);
		for (idx_t pos = 0; pos < 2; pos++) {
			auto arm = pos ^ swap;
			auto begin = Clock::now();
			if (arm) {
				ScanDecode::Enable(ctx, state);
			}
			results[arm] = (arm ? fixed : native).Query(sql);
			if (arm) {
				ScanDecode::Disable(ctx);
			}
			times[arm] = elapsed(begin);
			REQUIRE_FALSE(results[arm]->HasError());
		}
		REQUIRE(results[0]->Equals(*results[1]));
		std::printf("CACHE_PAIR,%s,%u,%lld,%lld,%llu,%llu\n", label.c_str(), unsigned(swap), (long long)times[0],
		            (long long)times[1], (unsigned long long)state->matched_bytes.load(),
		            (unsigned long long)state->misses.load());
	};
	pair("cold", YihuDBQuery(root, "Q05"), 0);
	REQUIRE(state->stored == 1);
	auto cold_misses = state->misses.load();
	start = Clock::now();
	state->Install(ByteEquality::Compile(pages));
	auto compile = elapsed(start);
	auto reserved = pages->reserved.load();
	auto repeats = YihuDBReusePairs(16);
	for (auto &id : StringUtil::Split(ids, ',')) {
		REQUIRE(id.size() > 1);
		REQUIRE(id.front() == 'Q');
		REQUIRE(id.find_first_not_of("0123456789", 1) == string::npos);
		auto sql = YihuDBQuery(root, id);
		for (idx_t j = 0; j < repeats; j++) {
			pair(id, sql, j);
		}
	}
	REQUIRE(state->misses == cold_misses);
	for (idx_t j = 0; j < repeats; j++) {
		pair("control", "SELECT sum(id) FROM test.city", j);
	}
	REQUIRE(state->matched_bytes == 0);

	start = Clock::now();
	state.reset();
	auto retire = elapsed(start);
	REQUIRE(pages->reserved == 0);
	std::printf("CACHE_COST,%lld,%lld,%lld,%llu\n", (long long)setup, (long long)compile, (long long)retire,
	            (unsigned long long)reserved);
}
TEST_CASE("Self evolution nullable dictionary decoding", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	auto path = TestCreatePath("nullable_dictionary.parquet");
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT i,CASE WHEN i%5=0 THEN NULL ELSE repeat('key',5)||(i%3)::VARCHAR END k "
	                          "FROM range(30007) t(i)) TO '" +
	                          path + "' (FORMAT PARQUET,COMPRESSION SNAPPY)"));
	auto state = make_shared_ptr<ScanDecode>(*con.context, make_shared_ptr<JitPageBudget>(8192), nullptr);
	state->ObservePages(true);
	state->published = true;
	for (string predicate : {"k LIKE '%missing%'", "k LIKE '%missing%' OR k IS NULL", "k IS NULL",
	                         "k IS NOT NULL AND i%2=0", "k LIKE '%2'", "k LIKE '%2' OR k IS NULL", "true"}) {
		auto sql = "SELECT i,k FROM '" + path + "' WHERE " + predicate + " ORDER BY i";
		auto native = con.Query(sql);
		REQUIRE_FALSE(native->HasError());
		ScanDecode::Enable(*con.context, state);
		auto actual = con.Query(sql);
		ScanDecode::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(native->Equals(*actual));
	}
	REQUIRE(state->dictionary_rows > 0);
	REQUIRE(state->skipped_dictionary_pages > 0);
}

TEST_CASE("Self evolution data page runs", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	ScanDecode state(*con.context, make_shared_ptr<JitPageBudget>(8192), nullptr);
	state.ObservePages(true);
	vector<uint8_t> data {136, 1, 28, 1, 2, 3, 4, 5, 6, 7, 8};
	for (uint8_t j = 0; j < 16; j++) {
		data.insert(data.end(), {0, j, 13, 8});
	}
	vector<uint8_t> output(136);
	auto run = [&] {
		return state.TrySnappy({data.data(), data.size()}, {output.data(), output.size()});
	};
	REQUIRE_FALSE(run());
	state.published = true;
	REQUIRE(run());
	for (idx_t j = 8; j < 136; j++) {
		REQUIRE(output[j] == (j % 8 ? j % 8 + 1 : j / 8 - 1));
	}
	data.back() = 0;
	REQUIRE_FALSE(run());
	data.pop_back();
	REQUIRE_FALSE(run());
	REQUIRE(state.hits == 1);
	data = {128, 4, 244, 255, 0};
	data.resize(261, 57);
	data.insert(data.end(), {244, 255, 0});
	data.resize(520, 42);
	output.resize(512);
	REQUIRE(run());
	for (idx_t k = 0; k < 512; k++) {
		REQUIRE(output[k] == (k < 256 ? 57 : 42));
	}
	data.pop_back();
	REQUIRE_FALSE(run());
	data.resize(520, 42);
	data[261] = 245;
	REQUIRE_FALSE(run());
	for (auto distance : {8U, 24U, 264U, 520U}) {
		data = {128, 8, 28, 1, 2, 3, 4, 5, 6, 7, 8};
		output.resize(1024);
		for (idx_t j = 1; j < 128; j++) {
			auto step = MinValue<idx_t>(distance, j * 8);
			switch (j % 4) {
			case 0:
				data.insert(data.end(), {0, uint8_t(j), uint8_t(13 | ((step >> 8) << 5)), uint8_t(step)});
				break;
			case 1:
				data.insert(data.end(), {0, uint8_t(j), 26, uint8_t(step), uint8_t(step >> 8)});
				break;
			case 2:
				data.insert(data.end(), {4, uint8_t(j), 42, uint8_t(9 | ((step >> 8) << 5)), uint8_t(step)});
				break;
			default:
				data.insert(data.end(), {30, uint8_t(step), uint8_t(step >> 8)});
				break;
			}
		}
		REQUIRE(run());
		for (idx_t j = 1; j < 128; j++) {
			auto step = MinValue<idx_t>(distance, j * 8);
			for (idx_t k = 0; k < 8; k++) {
				auto expected = k == 0 && j % 4 != 3 ? j : k == 1 && j % 4 == 2 ? 42 : output[j * 8 + k - step];
				REQUIRE(output[j * 8 + k] == expected);
			}
		}
	}
	for (uint8_t width : {6, 7, 8, 9, 15, 16, 17, 31, 32}) {
		const auto size = 25 * width;
		data = {uint8_t(128 | (size & 127)), uint8_t(size >> 7), uint8_t((width - 1) << 2)};
		for (uint8_t j = 0; j < width; j++) {
			data.push_back(j);
		}
		for (idx_t j = 0; j < 24; j++) {
			data.insert(data.end(), {uint8_t(((width - 1) << 2) | 2), width, 0});
		}
		output.resize(size);
		REQUIRE(run());
		for (idx_t j = 0; j < output.size(); j++) {
			REQUIRE(output[j] == j % width);
		}
		data[data.size() - 2] = 0;
		REQUIRE_FALSE(run());
	}
}

TEST_CASE("Self evolution YihuDB scan decode admission", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	auto requested = std::getenv("YIHUDB_DECODE");
	if (!root || !requested) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	auto &ctx = *con.context;
	bool reverse = std::getenv("YIHUDB_REVERSE") != nullptr;
	using Clock = std::chrono::steady_clock;
	auto elapsed = [](Clock::time_point begin) {
		return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin).count();
	};
	if (std::getenv("YIHUDB_SERIAL_DECODE")) {
		REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	}
	const bool customer = std::getenv("YIHUDB_CUSTOMER_DECODE") != nullptr;
	auto train = YihuDBQuery(root, customer ? "Q01" : "Q05");
	auto check = YihuDBQuery(root, customer ? "Q18" : "Q17");
	bool data_pages = std::getenv("YIHUDB_DATA_PAGES") != nullptr;
	if (data_pages) {
		check = "SELECT sum(id) FROM test.prod";
		if (auto sample = std::getenv("YIHUDB_PAGE_TRAIN")) {
			train = YihuDBQuery(root, sample);
			if (!std::getenv("YIHUDB_FULL_PAGE_CHECK")) {
				check = "SELECT sum(id) FROM test.prod WHERE id BETWEEN 245761 AND 491520";
			}
		}
	}
	REQUIRE_NO_FAIL(con.Query(train));
	if (data_pages) {
		REQUIRE_NO_FAIL(con.Query(check));
	}
	auto start = Clock::now();
	auto pages = make_shared_ptr<JitPageBudget>(64ULL << 20);
	auto state = make_shared_ptr<ScanDecode>(ctx, pages, nullptr);
	if (data_pages) {
		state->ObservePages(std::getenv("YIHUDB_EXTENDED_PAGES") != nullptr);
		std::printf("DECODE_UNIT,page_byte\n");
	}
	auto setup = elapsed(start);
	auto pair = [&](const string &key, const string &sql, idx_t j) {
		unique_ptr<QueryResult> results[2];
		int64_t cost[2];
		bool swap = reverse ^ (j % 4 == 1 || j % 4 == 2);
		auto before = state->matched_bytes.load();
		auto dict_before = state->dictionary_rows.load();
		for (idx_t pos = 0; pos < 2; pos++) {
			auto arm = pos ^ swap;
			auto begin = Clock::now();
			if (arm) {
				ScanDecode::Enable(ctx, state);
			}
			results[arm] = con.Query(sql);
			if (arm) {
				ScanDecode::Disable(ctx);
			}
			cost[arm] = elapsed(begin);
			REQUIRE_FALSE(results[arm]->HasError());
		}
		REQUIRE(results[0]->Equals(*results[1]));
		auto work = state->matched_bytes.load() - before;
		if (state->dictionary_rows.load() != dict_before) {
			REQUIRE(key != "control");
			std::printf("DICT_ROWS,%s,%llu\n", key.c_str(),
			            (unsigned long long)(state->dictionary_rows.load() - dict_before));
		}
		std::printf("DECODE_PAIR,%s,%d,%lld,%lld,%llu\n", key.c_str(), int(swap), (long long)cost[0],
		            (long long)cost[1], (unsigned long long)work);
		std::fflush(stdout);
		if (key == "training" || key == "control") {
			REQUIRE(work == 0);
		} else if (key == "validation") {
			REQUIRE(work > 0);
		}
		return cost[0] - cost[1];
	};
	int64_t delta = 0;
	const idx_t trials = YihuDBReusePairs(8);
	for (idx_t j = 0; j < trials; j++) {
		delta += pair("training", train, j);
	}
	auto observation = setup + MaxValue<int64_t>(0, -delta);
	REQUIRE(state->hits == 0);
	std::printf("DECODE_STATS,%llu,%llu,%llu\n", (unsigned long long)state->stored.load(),
	            (unsigned long long)state->misses.load(), (unsigned long long)pages->reserved.load());
	REQUIRE(state->stored == (data_pages ? 0 : 1));
	start = Clock::now();
	if (data_pages) {
		REQUIRE(state->misses > 0);
		state->published = true;
	} else {
		state->Install(std::getenv("YIHUDB_BUILTIN_EQUALITY") ? ByteEquality::Builtin() : ByteEquality::Compile(pages));
	}
	int64_t worst = INT64_MAX;
	for (idx_t j = 0; j < 2; j++) {
		worst = MinValue<int64_t>(worst, pair("validation", check, j));
	}
	auto maintenance = elapsed(start);
	auto estimate = worst * int64_t(trials);
	auto publish = estimate > observation + maintenance;
	std::printf("DECODE_PREP,%d,%lld,%lld,%lld,%llu,%llu\n", int(publish), (long long)observation,
	            (long long)maintenance, (long long)estimate, (unsigned long long)pages->reserved.load(),
	            (unsigned long long)pages->last_worker_rss.load());
	int64_t gross = 0, control = 0;
	if (publish) {
		auto repeats = std::getenv("YIHUDB_BRIEF_DECODE") ? 2 : YihuDBReusePairs(8);
		unordered_set<string> seen;
		for (auto &id : StringUtil::Split(requested, ',')) {
			REQUIRE(id.size() > 1);
			REQUIRE(id.front() == 'Q');
			REQUIRE(id.find_first_not_of("0123456789", 1) == string::npos);
			REQUIRE(seen.insert(id).second);
			auto sql = YihuDBQuery(root, id);
			REQUIRE(sql != train);
			REQUIRE(sql != check);
			if (data_pages) {
				REQUIRE_NO_FAIL(con.Query(sql));
			}
			std::printf("DECODE_QUERY,%s\n", id.c_str());
			std::fflush(stdout);
			for (idx_t j = 0; j < repeats; j++) {
				gross += pair(id, sql, j);
			}
		}
		string cold = "SELECT sum(i) FROM range(1000000) t(i)";
		REQUIRE_NO_FAIL(con.Query(cold));
		for (idx_t j = 0; j < repeats; j++) {
			control += pair("control", cold, j);
		}
	}
	auto held = pages->reserved.load();
	auto duration = elapsed(start);
	start = Clock::now();
	state.reset();
	auto retire = elapsed(start);
	REQUIRE(pages->reserved == 0);
	REQUIRE_FALSE(ScanDecode::Get(ctx));
	std::printf("DECODE_NET,%lld,%lld,%lld,%llu,%lld\n", (long long)(gross - observation - maintenance - retire),
	            (long long)control, (long long)retire, (unsigned long long)held, (long long)duration);
}
TEST_CASE("Self evolution YihuDB boundary admission", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	using Clock = std::chrono::steady_clock;
	auto micros = [](Clock::time_point start) {
		return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
	};
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto &ctx = *con.context;
	auto catalog = KernelCatalog::Get(ctx);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE training AS SELECT (i*7879)%5-2 a,(i*97)%127-63 b FROM range(32000000) t(i)"));
	auto requested = std::getenv("YIHUDB_JOIN_HOLDOUT");
	bool direct = requested != nullptr;
	bool audit = direct && std::getenv("YIHUDB_AUDIT_JOIN");
	bool small = direct && std::getenv("YIHUDB_SMALL_JOIN");
	const bool profile = direct && std::getenv("YIHUDB_JOIN_PROFILE");
	const bool sparse = direct && std::getenv("YIHUDB_HASH_HEADS");
	REQUIRE_FALSE((sparse && small));
	if (sparse && std::getenv("YIHUDB_SKEWED_HEADS")) {
		REQUIRE_NO_FAIL(con.Query(
		    "CREATE TABLE calibration_dimension AS SELECT (i*30000)::INTEGER id,i%83 v FROM range(65000) t(i)"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE calibration_fact AS SELECT "
		                          "(30000*(hash(i+7)%IF(i%41=0,66000,8)))::INTEGER id FROM range(3000000) t(i)"));
		REQUIRE_NO_FAIL(con.Query(
		    "CREATE TABLE dimension AS SELECT (i*31000)::INTEGER id,(i%97)::INTEGER v FROM range(60000) t(i)"));
		REQUIRE_NO_FAIL(con.Query(
		    "CREATE TABLE fact AS SELECT (31000*(hash(i)%IF(i%37=0,61000,12)))::INTEGER id FROM range(18000000) t(i)"));
	} else if (sparse) {
		REQUIRE_NO_FAIL(con.Query(
		    "CREATE TABLE calibration_dimension AS SELECT (i*30000)::INTEGER id,i%83 v FROM range(65000) t(i)"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE calibration_fact AS SELECT "
		                          "(30000*(hash(i+7)%IF(i%7=0,66000,64)))::INTEGER id FROM range(3000000) t(i)"));
		REQUIRE_NO_FAIL(con.Query(
		    "CREATE TABLE dimension AS SELECT (i*31000)::INTEGER id,(i%97)::INTEGER v FROM range(60000) t(i)"));
		REQUIRE_NO_FAIL(con.Query(
		    "CREATE TABLE fact AS SELECT (31000*(hash(i)%IF(i%5=0,61000,32)))::INTEGER id FROM range(18000000) t(i)"));
	} else if (small) {
		REQUIRE_NO_FAIL(
		    con.Query("CREATE TABLE calibration_dimension AS SELECT i::INTEGER id,i%83 v FROM range(1200) t(i)"));
		REQUIRE_NO_FAIL(
		    con.Query("CREATE TABLE calibration_fact AS SELECT (hash(i+7)%1200)::INTEGER id FROM range(6000000) t(i)"));
		REQUIRE_NO_FAIL(
		    con.Query("CREATE TABLE dimension AS SELECT i::INTEGER id,(i%97)::INTEGER v FROM range(900) t(i)"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE fact AS SELECT (hash(i)%900)::INTEGER id FROM range(300000000) t(i)"));
	} else if (direct) {
		REQUIRE_NO_FAIL(
		    con.Query("CREATE TABLE calibration_dimension AS SELECT i::INTEGER id,i%83 v FROM range(1250000) t(i)"));
		REQUIRE_NO_FAIL(con.Query(
		    "CREATE TABLE calibration_fact AS SELECT (hash(i+7)%1300000)::INTEGER id FROM range(3000000) t(i)"));
		REQUIRE_NO_FAIL(
		    con.Query("CREATE TABLE dimension AS SELECT i::INTEGER id, (i%97)::INTEGER v FROM range(3000000) t(i)"));
		REQUIRE_NO_FAIL(
		    con.Query("CREATE TABLE fact AS SELECT (hash(i)%3200000)::INTEGER id FROM range(18000000) t(i)"));
	}
	const string train =
	    direct ? "SELECT sum(v) FROM fact JOIN dimension USING(id)" : "SELECT a,b FROM training ORDER BY a,b LIMIT 256";
	class ObserveBoundary final : public FilterKernel {
	public:
		explicit ObserveBoundary(FilterWork &work_p) : work(work_p) {
		}
		idx_t Id() const override {
			return 0;
		}
		const char *Implementation() const override {
			return "observe_boundary";
		}
		std::optional<idx_t> TrySelect(const DataChunk &, SelectionVector &) const override {
			return std::nullopt;
		}
		void RecordBoundary(idx_t rows, idx_t hits, uint64_t ns) const override {
			work.Add(rows, hits, true, ns);
		}

	private:
		FilterWork &work;
	};
	REQUIRE_NO_FAIL(con.Query(train));
	bool reverse = std::getenv("YIHUDB_REVERSE") != nullptr;
	auto enable = [&] {
		if (direct) {
			FilterExperiment::EnableBoundary(
			    ctx,
			    [&] {
				    auto snapshot = catalog->Capture();
				    return [&, snapshot](const Expression &expr) -> unique_ptr<FilterKernel> {
					    auto binding = FilterBinding::LowerRow(expr);
					    if (!binding || !binding->Graph().IsDirectProbe()) {
						    return nullptr;
					    }
					    auto match = snapshot.Lookup(binding->Graph());
					    return match ? catalog->Bind(snapshot, *match, std::move(*binding)) : nullptr;
				    };
			    },
			    true);
		} else {
			KernelCatalog::EnableExperiment(ctx, true);
		}
	};
	auto pair = [&](const string &key, const string &sql, bool observe, bool swap) {
		unique_ptr<QueryResult> results[2];
		int64_t us[2];
		for (idx_t pos = 0; pos < 2; pos++) {
			auto arm = pos ^ reverse ^ swap;
			FilterWork work;
			if (profile) {
				REQUIRE_NO_FAIL(con.Query("SET enable_profiling='no_output'"));
			}
			auto cpu = profile ? std::clock() : 0;
			std::optional<FilterBinding> observed;
			auto start = Clock::now();
			if (arm) {
				if (observe) {
					FilterExperiment::EnableBoundary(
					    ctx,
					    [&] {
						    return [&](const Expression &expr) -> unique_ptr<FilterKernel> {
							    auto binding = direct ? FilterBinding::LowerRow(expr) : FilterBinding::Lower(expr);
							    if (!binding || (observed && !binding->Graph().Matches(observed->Graph()))) {
								    return nullptr;
							    }
							    if (!observed) {
								    observed = std::move(binding);
							    }
							    return make_uniq<ObserveBoundary>(work);
						    };
					    },
					    direct);
				} else {
					enable();
				}
			}
			results[arm] = con.Query(sql);
			if (arm) {
				if (observe) {
					FilterExperiment::Disable(ctx);
					REQUIRE(observed);
					REQUIRE(work.eligible_ns > 0);
					catalog->Commit(observed->Graph(), 0, work);
				} else {
					FilterExperiment::Disable(ctx);
				}
			}
			us[arm] = micros(start);
			REQUIRE_FALSE(results[arm]->HasError());
			if (profile) {
				auto cpu_us = 1e6 * (std::clock() - cpu) / CLOCKS_PER_SEC;
				std::printf("JOIN_PROFILE,%s,%d,%lld,%.0f,%llu,%llu,%llu,%llu\n%s\n", key.c_str(), int(arm),
				            (long long)us[arm], cpu_us, (unsigned long long)work.blocks, (unsigned long long)work.rows,
				            (unsigned long long)work.hits, (unsigned long long)work.eligible_ns,
				            con.GetProfilingInformation(ProfilerPrintFormat::JSON()).c_str());
				con.DisableProfiling();
			}
		}
		REQUIRE(results[0]->Equals(*results[1]));
		std::printf("BOUNDARY_PAIR,%s,%d,%lld,%lld\n", key.c_str(), swap != reverse, (long long)us[0],
		            (long long)us[1]);
		std::fflush(stdout);
		return us[0] - us[1];
	};
	int64_t delta = 0;
	const idx_t training_pairs = direct && std::getenv("YIHUDB_LONG_JOIN_TRAINING") ? 8 : 4;
	for (idx_t j = 0; j < training_pairs; j++) {
		delta += pair("training", train, true, j % 4 == 1 || j % 4 == 2);
	}
	MaintenanceLimits limits;
	limits.observation_ns = MaxValue<int64_t>(0, -delta) * 1000;
	limits.lifetime_ns = 120000000000ULL;
	limits.max_byte_seconds = 120ULL << 20;
	auto start = Clock::now();
	KernelCatalog::DirectReplay calibrate;
	if (direct) {
		calibrate = [&](optional_ptr<const FilterExecutable> code) -> unique_ptr<QueryResult> {
			std::atomic<idx_t> refused {0}, rows {0};
			if (code) {
				FilterExperiment::EnableBoundary(
				    ctx,
				    [&] {
					    return [&](const Expression &expr) -> unique_ptr<FilterKernel> {
						    auto graph = FilterBinding::LowerRow(expr);
						    if (!graph || !graph->Graph().IsDirectProbe()) {
							    return nullptr;
						    }
						    auto probe = make_uniq<FixedFilterProbe>(code->BindCode(std::move(*graph)), refused, &rows);
						    probe->single_key = sparse;
						    return std::move(probe);
					    };
				    },
				    true);
			}
			auto result =
			    con.Query("SELECT count(*),sum(d.v) FROM calibration_fact f JOIN calibration_dimension d USING(id)");
			if (code) {
				FilterExperiment::Disable(ctx);
				REQUIRE(rows > 0);
			}
			return result;
		};
	}
	auto report = catalog->RunMaintenance(ctx,
	                                      sparse  ? MaintenanceSource::INTEGER_HEADS
	                                      : small ? MaintenanceSource::SMALL_DIRECT
	                                              : MaintenanceSource::REPLAY,
	                                      training_pairs, limits, calibrate);
	auto preparation = micros(start);
	if (direct) {
		std::printf("JOIN_COST,%llu,%llu,%llu\n", (unsigned long long)report.compilation_ns,
		            (unsigned long long)report.calibration_ns, (unsigned long long)report.worker_cpu_ns);
	}
	std::printf("BOUNDARY_PREP,%u,%llu,%lld,%lld,%.0f,%.0f,%.0f,%llu,%llu\n", static_cast<uint32_t>(report.status),
	            (unsigned long long)report.version, (long long)delta, (long long)preparation, report.native_ns,
	            report.fixed_ns, report.savings_ns, (unsigned long long)report.reserved_jit_bytes,
	            (unsigned long long)report.worker_peak_rss);
	std::fflush(stdout);
	REQUIRE(report.selected);
	REQUIRE((direct ? report.selected->graph.IsDirectProbe() : report.selected->graph.IsOrderedPair()));
	REQUIRE(report.validation_rows > 0);
	if (report.status == MaintenanceStatus::UNPROFITABLE) {
		REQUIRE(catalog->LiveSlots() == 0);
		return;
	}
	REQUIRE(report.status == MaintenanceStatus::PUBLISHED);
	class LeaseProbe final : public FilterKernel {
	public:
		LeaseProbe(unique_ptr<FilterKernel> lease_p, std::atomic<idx_t> &rows_p, std::atomic<idx_t> &linear_p)
		    : lease(std::move(lease_p)), rows(rows_p), linear(linear_p) {
		}
		idx_t Id() const override {
			return lease->Id();
		}
		bool ProbeIntegerHeads() const override {
			return lease->ProbeIntegerHeads();
		}
		std::optional<idx_t> TryHeads(const Vector &keys, const Vector &hashes, const JoinDirectory &table,
		                              Vector &pointers, SelectionVector &out) const override {
			auto result = lease->TryHeads(keys, hashes, table, pointers, out);
			if (result) {
				rows += keys.size();
			}
			return result;
		}
		bool ExpandDirectDomain() const override {
			return lease->ExpandDirectDomain();
		}
		std::optional<idx_t> TryDirect(const Vector &keys, array_ptr<const uint64_t> entries, int32_t low,
		                               Vector &pointers, SelectionVector &out, optional_ptr<SelectionVector> dict,
		                               std::optional<array_ptr<bool>> flags, idx_t domain) const override {
			auto result = lease->TryDirect(keys, entries, low, pointers, out, dict, flags, domain);
			if (dict && domain && result) {
				auto input = keys.Values<int32_t>();
				idx_t full = 0;
				for (idx_t i = 0; i + 16 <= keys.size(); i += 16) {
					bool valid = true;
					for (idx_t j = 0; j < 16; j++) {
						auto entry = input[i + j];
						valid &= entry.IsValid() && uint32_t(entry.GetValue()) - uint32_t(low) < domain;
					}
					full += valid ? 16 : 0;
				}
				linear += full;
			}
			if (result) {
				rows += keys.size();
			}
			return result;
		}
		const char *Implementation() const override {
			return lease->Implementation();
		}
		std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output) const override {
			auto result = lease->TrySelect(input, output);
			if (result) {
				rows += input.size();
			}
			return result;
		}

	private:
		unique_ptr<FilterKernel> lease;
		std::atomic<idx_t> &rows;
		std::atomic<idx_t> &linear;
	};
	int64_t savings = 0;
	auto holdouts = direct ? StringUtil::Split(requested, ',') : vector<string> {"Q184", "Q417"};
	unordered_set<string> seen;
	REQUIRE(holdouts.size() >= (direct && (sparse || std::getenv("YIHUDB_REUSE_PAIRS")) ? 1 : 2));
	const idx_t repeats = YihuDBReusePairs(direct && std::getenv("YIHUDB_SELECTIVE_JOIN") ? 8 : 2);
	for (auto &id : holdouts) {
		REQUIRE(id.size() > 1);
		REQUIRE(id.front() == 'Q');
		REQUIRE(id.find_first_not_of("0123456789", 1) == string::npos);
		REQUIRE(seen.insert(id).second);
		auto sql = YihuDBQuery(root, id);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		std::atomic<idx_t> binds {0}, rows {0}, linear {0};
		FilterExperiment::EnableBoundary(
		    ctx,
		    [&] {
			    return [&](const Expression &expr) -> unique_ptr<FilterKernel> {
				    auto binding = direct ? FilterBinding::LowerRow(expr) : FilterBinding::Lower(expr);
				    if (!binding) {
					    return nullptr;
				    }
				    auto lease = catalog->Acquire(std::move(*binding));
				    if (lease && lease->Id() == report.version) {
					    ++binds;
					    return make_uniq<LeaseProbe>(std::move(lease), rows, linear);
				    }
				    return nullptr;
			    };
		    },
		    direct);
		auto actual = con.Query(sql);
		FilterExperiment::Disable(ctx);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		if (!audit) {
			REQUIRE(binds > 0);
			REQUIRE((direct ? rows.load() > 0 : rows.load() == 99997952));
		} else if (rows.load()) {
			REQUIRE(binds > 0);
		}
		std::printf("LINEAR_ROWS,%s,%llu\n", id.c_str(), (unsigned long long)linear.load());
		std::printf("BOUNDARY_TRACE,%s,%llu,%llu\n", id.c_str(), (unsigned long long)binds.load(),
		            (unsigned long long)rows.load());
		for (idx_t j = 0; j < repeats; j++) {
			const bool swap = j % 4 == 1 || j % 4 == 2;
			auto before = catalog->ExecutedRows(report);
			savings += pair(id, sql, false, swap);
			auto after = catalog->ExecutedRows(report);
			REQUIRE_FALSE(report.retention->Released());
			REQUIRE(after >= before);
			auto executed = after - before;
			std::printf("BOUNDARY_EXEC,%s,%llu\n", id.c_str(), (unsigned long long)executed);
			REQUIRE((executed > 0) == (rows.load() > 0));
		}
	}
	const string control_sql = "SELECT sum(a) FROM training";
	REQUIRE_NO_FAIL(con.Query(control_sql));
	auto before_control = catalog->ExecutedRows(report);
	int64_t control = 0;
	for (idx_t j = 0; j < repeats; j++) {
		control += pair("control", control_sql, false, j % 4 == 1 || j % 4 == 2);
		REQUIRE(catalog->ExecutedRows(report) == before_control);
	}
	REQUIRE(catalog->LiveSlots() == 1);
	start = Clock::now();
	catalog->Retire(false);
	auto retire = micros(start);
	REQUIRE(catalog->LiveSlots() == 0);
	REQUIRE(catalog->ReservedJitBytes() == 0);
	REQUIRE(report.retention->Released());
	std::printf("BOUNDARY_NET,%lld,%lld,%lld,%.3f\n",
	            (long long)(savings + MinValue<int64_t>(0, delta) - preparation - retire), (long long)control,
	            (long long)retire, report.retention->ByteSeconds().value());
}
#endif

TEST_CASE("Self evolution ranked predicates", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ranked AS SELECT i,NULLIF((i*97)%103,0) k FROM range(245789) t(i)"));
	for (string order : {"i DESC", "k ASC NULLS LAST,i DESC", "k DESC NULLS FIRST,i ASC", "k DESC NULLS LAST,i"}) {
		INFO(order);
		CheckCompiledPredicate(con, "SELECT i,k FROM ranked ORDER BY " + order + " LIMIT 3100 OFFSET 7", true);
	}
}

TEST_CASE("Self evolution YihuDB ranked predicates", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	for (string id : {"Q37", "Q415", "Q271", "Q279"}) {
		INFO(id);
		CheckCompiledPredicate(con, YihuDBQuery(root, id), id == "Q37" || id == "Q415", id);
	}
}

TEST_CASE("Self evolution packed integer thresholds", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	for (auto op : {ExpressionType::COMPARE_GREATERTHAN, ExpressionType::COMPARE_LESSTHANOREQUALTO,
	                ExpressionType::COMPARE_LESSTHAN}) {
		auto make = [&](int64_t key) {
			return BoundComparisonExpression::Create(op, make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0),
			                                         make_uniq<BoundConstantExpression>(Value::BIGINT(key)));
		};
		auto graph = FilterBinding::LowerScan(*make(17));
		REQUIRE(graph);
		REQUIRE(graph->Graph().IsBigIntThreshold());
		CompiledFilter module(*graph, true);
		auto flat = KernelABI::PublishedFilter(graph->Graph(), true);
		REQUIRE(flat);
		REQUIRE_FALSE(flat->Matches(*KernelABI::PublishedFilter(graph->Graph())));
		for (auto key : {int64_t(-1), int64_t(0), int64_t(INT64_MIN), int64_t(INT64_MAX)}) {
			auto expr = make(key);
			auto bound = module.Rebind(*FilterBinding::LowerScan(*expr));
			REQUIRE(bound);
			ExpressionExecutor native(ctx, *expr);
			DataChunk input;
			input.Initialize(ctx, {LogicalType::BIGINT});
			SelectionVector expected(STANDARD_VECTOR_SIZE), result(STANDARD_VECTOR_SIZE), ids(STANDARD_VECTOR_SIZE);
			for (idx_t n : {idx_t(1), idx_t(15), idx_t(16), idx_t(255), idx_t(256), idx_t(2047), idx_t(2048)}) {
				input.Reset();
				{
					auto writer = FlatVector::Writer<int64_t>(input.data[0], n);
					for (idx_t j = 0; j < n; j++) {
						writer.WriteValue(j == 0 ? INT64_MIN : j == 1 ? INT64_MAX : int64_t(j % 11) - 5);
						ids.set_index(j, (j * 23) % n);
					}
				}
				input.CheckCardinality(n);
				auto check = [&] {
					auto count = native.SelectExpression(input, expected);
					REQUIRE(bound->TrySelect(input, result, true) == count);
					for (idx_t j = 0; j < count; j++) {
						REQUIRE(expected.get_index(j) == result.get_index(j));
					}
				};
				check();
				FlatVector::ValidityMutable(input.data[0]).SetInvalid(n / 2);
				check();
				input.Slice(ids, n);
				check();
			}
		}
	}
}
TEST_CASE("Self evolution packed scan lanes", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	DataChunk input;
	input.Initialize(ctx, {LogicalType::DOUBLE});
	const double inf = std::numeric_limits<double>::infinity();
	const double nan = std::numeric_limits<double>::quiet_NaN();
	const double values[] = {-inf, -0.0, 0.0, 1.0, inf, nan, -nan, -2.0};
	for (auto op :
	     {ExpressionType::COMPARE_LESSTHAN, ExpressionType::COMPARE_LESSTHANOREQUALTO, ExpressionType::COMPARE_EQUAL,
	      ExpressionType::COMPARE_GREATERTHAN, ExpressionType::COMPARE_GREATERTHANOREQUALTO}) {
		unique_ptr<CompiledFilter> code;
		for (auto literal : {0.0, nan, inf}) {
			auto cmp =
			    BoundComparisonExpression::Create(op, make_uniq<BoundReferenceExpression>(LogicalType::DOUBLE, 0),
			                                      make_uniq<BoundConstantExpression>(Value::DOUBLE(literal)));
			auto binding = FilterBinding::LowerScan(*cmp);
			REQUIRE(binding);
			if (!code) {
				code = make_uniq<CompiledFilter>(*binding, true);
			}
			auto kernel = code->Rebind(*binding);
			REQUIRE(kernel);
			ExpressionExecutor reference(ctx, *cmp);
			for (idx_t n : {15, 16, 32, 33}) {
				input.Reset();
				for (idx_t j = 0; j < n; j++) {
					input.data[0].Append(Value::DOUBLE(values[j % 8]));
				}
				input.CheckCardinality(n);
				SelectionVector ids(n), expected(n), actual(n);
				for (idx_t j = 0; j < n; j++) {
					ids.set_index(j, (3 * j + 5) % n);
				}
				for (bool indexed : {false, true}) {
					if (indexed) {
						input.data[0].Slice(ids, n);
					}
					auto hits = reference.SelectExpression(input, expected);
					REQUIRE(kernel->TrySelect(input, actual, true) == hits);
					for (idx_t j = 0; j < hits; j++) {
						REQUIRE(actual.get_index(j) == expected.get_index(j));
					}
				}
			}
		}
	}
}

TEST_CASE("Self evolution double scan", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE samples AS SELECT i,CASE i%9 WHEN 0 THEN NULL WHEN 1 THEN 'NaN'::DOUBLE "
	                          "WHEN 2 THEN 'Infinity'::DOUBLE WHEN 3 THEN '-Infinity'::DOUBLE WHEN 4 THEN "
	                          "'-0.0'::DOUBLE WHEN 5 THEN 0 ELSE i%19-8 END d FROM range(8195) t(i)"));
	CheckScanQueries(
	    con, {"SELECT i FROM samples WHERE d>0 ORDER BY i", "SELECT i FROM samples WHERE d>4 AND i>10 ORDER BY i"});
}

TEST_CASE("Self evolution typed scan constants", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE samples AS SELECT i, NULLIF(i%71,0)::SMALLINT s,NULLIF(i%13,0)::INTEGER "
	                          "j,DATE '1969-12-31'+NULLIF(i%17,0)::INTEGER d FROM range(8195) t(i)"));
	CheckScanQueries(con, {"SELECT i FROM samples WHERE s<>4 ORDER BY i"}, Value::SMALLINT(1),
	                 ExpressionType::COMPARE_NOTEQUAL);
	CheckScanQueries(con, {"SELECT i FROM samples WHERE s>=31 ORDER BY i"}, Value::SMALLINT(1),
	                 ExpressionType::COMPARE_GREATERTHANOREQUALTO);
	CheckScanQueries(con, {"SELECT i FROM samples WHERE j<=6 ORDER BY i"}, Value::INTEGER(1),
	                 ExpressionType::COMPARE_LESSTHANOREQUALTO);
	CheckScanQueries(con, {"SELECT i FROM samples WHERE d<DATE '1970-01-07' ORDER BY i"}, Value::DATE(date_t(0)),
	                 ExpressionType::COMPARE_LESSTHAN);
}
TEST_CASE("Self evolution YihuDB double scan", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	vector<string> queries;
	for (auto key : {"Q281", "Q73"}) {
		std::ifstream file(string(root) + "/test/queries_full/" + key + ".sql");
		REQUIRE(file.good());
		std::stringstream buf;
		buf << file.rdbuf();
		queries.push_back(buf.str());
	}
	CheckScanQueries(con, queries, Value::DOUBLE(1), ExpressionType::COMPARE_GREATERTHAN, {"Q281", "Q73"});
}

TEST_CASE("Self evolution scan selection", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE events AS SELECT i, NULLIF(i%103,0) a,i%7 b FROM range(100003) t(i)"));
	auto expr = BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHAN,
	                                              make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0),
	                                              make_uniq<BoundConstantExpression>(Value::BIGINT(7)));
	auto shape = FilterBinding::Lower(*expr);
	REQUIRE(shape);
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	CompiledFilter code(*shape, true, SetVariant::LINEAR, pages);
	for (string sql :
	     {"SELECT i FROM events WHERE a>31 ORDER BY i", "SELECT i FROM events WHERE b=1 AND a>82 ORDER BY i"}) {
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		std::atomic<idx_t> scanned {0}, fallbacks {0};
		FilterExperiment::Enable(
		    ctx,
		    [&] {
			    return [&](const Expression &expression) -> unique_ptr<FilterKernel> {
				    auto binding = FilterBinding::Lower(expression);
				    if (!binding) {
					    return nullptr;
				    }
				    auto bound = code.Rebind(std::move(*binding));
				    if (!bound) {
					    return nullptr;
				    }
				    return make_uniq<FixedFilterProbe>(std::move(bound), fallbacks, &scanned);
			    };
		    },
		    true);
		auto actual = con.Query(sql);
		FilterExperiment::Disable(ctx);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		REQUIRE(scanned > 0);
	}
}

TEST_CASE("Self evolution chain predicates", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE lhs AS SELECT i,i%431 k,CASE WHEN i%11=0 THEN 'NaN'::DOUBLE WHEN i%5=0 THEN '-0'::DOUBLE ELSE "
	    "NULLIF(i%37,0)::DOUBLE END d,DATE '2010-01-01'+NULLIF(i%37,0)::INT dt FROM range(8195) r(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE rhs AS SELECT * FROM lhs WHERE i<1533"));
	for (string col : {"dt", "d"}) {
		CheckCompiledPredicate(
		    con, "SELECT a.i,b.i FROM lhs a JOIN rhs b ON a.k=b.k AND a." + col + ">b." + col + " ORDER BY 1,2", true);
	}
	CheckCompiledPredicate(
	    con, "SELECT a.i,b.i FROM lhs a JOIN rhs b ON a.k=b.k AND a.dt>b.dt AND a.d<=b.d ORDER BY 1,2", true);
	CheckCompiledPredicate(con, "SELECT a.i,b.i FROM lhs a JOIN rhs b ON a.k=b.k AND a.i>=b.i ORDER BY 1,2", true);
	// Malformed selections must leave the native matcher with the original row ids.
	class BadSelection final : public FilterKernel {
	public:
		explicit BadSelection(idx_t &calls_p) : calls(calls_p) {
		}
		idx_t Id() const override {
			return 1;
		}
		const char *Implementation() const override {
			return "invalid_chain_selection";
		}
		std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output) const override {
			calls++;
			if (calls % 2 == 0 && input.size() >= 2) {
				output.set_index(0, 0);
				output.set_index(1, 0);
				return 2;
			}
			output.set_index(0, input.size());
			return 1;
		}

	private:
		idx_t &calls;
	};
	idx_t calls = 0;
	string sql = "SELECT a.i,b.i FROM lhs a JOIN rhs b ON a.k=b.k AND a.dt>b.dt ORDER BY 1,2";
	auto expected = con.Query(sql);
	REQUIRE_FALSE(expected->HasError());
	FilterExperiment::EnableBoundary(*con.context, [&] {
		return [&](const Expression &) -> unique_ptr<FilterKernel> {
			return make_uniq<BadSelection>(calls);
		};
	});
	auto actual = con.Query(sql);
	FilterExperiment::Disable(*con.context);
	REQUIRE_FALSE(actual->HasError());
	REQUIRE(calls > 1);
	REQUIRE(expected->Equals(*actual));
}

TEST_CASE("Self evolution direct integer probes", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE items AS SELECT i id,((hash(i)%7101)::INTEGER-3500) k FROM range(42011) t(i)"));
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE labels AS SELECT i::INTEGER k,NULLIF(i%137,0) v FROM range(-3000,3000) t(i) WHERE i%7<>0"));
	auto expr = FilterBinding::DirectPredicate();
	auto binding = FilterBinding::LowerRow(*expr);
	REQUIRE(binding);
	REQUIRE(binding->Graph().IsDirectProbe());
	CompiledFilter filter(*binding, true);
	Vector keys(LogicalType::INTEGER), pointers(LogicalType::POINTER);
	for (int32_t key : {INT32_MIN, -2, -1, 0, 1, INT32_MAX}) {
		keys.Append(Value::INTEGER(key));
	}
	SelectionVector out(6), dict(6);
	uint64_t directory[] = {2, 0, 1, 0};
	auto probe = [&] {
		return filter.TryDirect(keys, {directory, 4}, -2, pointers, out, &dict);
	};
	REQUIRE(probe() == 2);
	REQUIRE(out.get_index(0) == 1);
	REQUIRE(out.get_index(1) == 3);
	REQUIRE(dict.get_index(0) == 1);
	REQUIRE(dict.get_index(1) == 0);
	bool flags[6] = {};
	uint64_t bits[] = {5};
	REQUIRE(filter.TryDirect(keys, {bits, 1}, -2, pointers, out, nullptr, array_ptr<bool>(flags, 6), 3) == 2);
	for (idx_t j = 0; j < 6; j++) {
		REQUIRE(flags[j] == (j == 1 || j == 3));
	}
	REQUIRE_FALSE(filter.TryDirect(keys, {bits, 1}, -2, pointers, out, nullptr, array_ptr<bool>(flags, 6), 64));
	// Exercise packed dictionary lookup across signed boundaries and the miss slot.
	Vector batch(LogicalType::INTEGER);
	SelectionVector source(32), positions(32);
	for (int32_t j = 0; j < 32; j++) {
		batch.Append(Value::INTEGER(j % 4 == 0 ? INT32_MAX : j % 4 == 1 ? INT32_MIN : INT32_MIN + j % 4 - 1));
	}
	REQUIRE(filter.TryDirect(batch, {directory, 4}, INT32_MIN, pointers, source, &positions) == 16);
	for (idx_t j = 0; j < 16; j++) {
		REQUIRE(source.get_index(j) == 2 * j + 1);
		REQUIRE(positions.get_index(j) == 1 - j % 2);
	}
	REQUIRE_FALSE(filter.TryDirect(batch, {directory, 4}, INT32_MAX, pointers, source, &positions));
	FlatVector::SetSize(batch, 31);
	REQUIRE(filter.TryDirect(batch, {directory, 4}, INT32_MIN, pointers, source, &positions) == 15);
	REQUIRE(source.get_index(14) == 29);
	REQUIRE(positions.get_index(14) == 1);
	directory[3] = 1;
	REQUIRE_FALSE(probe());
	directory[3] = 0;
	FlatVector::ValidityMutable(keys).SetInvalid(2);
	REQUIRE_FALSE(probe());
	uint64_t linear[] = {1, 2, 3, 0};
	Vector dense(LogicalType::INTEGER);
	for (idx_t j = 0; j < 31; j++) {
		dense.Append(Value::INTEGER(INT32_MIN + int32_t(j % 3)));
	}
	REQUIRE(filter.TryDirect(dense, {linear, 4}, INT32_MIN, pointers, source, &positions, std::nullopt, 3) == 31);
	for (idx_t j = 0; j < 31; j++) {
		REQUIRE(source.get_index(j) == j);
		REQUIRE(positions.get_index(j) == j % 3);
	}
	dense.Append(Value::INTEGER(INT32_MIN + 1));
	REQUIRE(filter.TryDirect(dense, {linear, 4}, INT32_MIN, pointers, source, &positions, std::nullopt, 3) == 32);
	REQUIRE(positions.get_index(31) == 1);
	FlatVector::SetSize(dense, 31);
	dense.Append(Value::INTEGER(INT32_MAX));
	REQUIRE(filter.TryDirect(dense, {linear, 4}, INT32_MIN, pointers, source, &positions, std::nullopt, 3) == 31);
	REQUIRE(positions.get_index(30) == 0);
	uint64_t holes[] = {1, 0, 2, 0};
	Vector mixed(LogicalType::INTEGER);
	for (idx_t j = 0; j < 49; j++) {
		mixed.Append(Value::INTEGER(j < 16 ? j % 3 : 0));
	}
	SelectionVector compact(49), mapped(49);
	REQUIRE(filter.TryDirect(mixed, {holes, 4}, 0, pointers, compact, &mapped, std::nullopt, 1) == 44);
	for (idx_t j = 0; j < 44; j++) {
		auto index = j < 11 ? (j / 2) * 3 + (j % 2) * 2 : j + 5;
		REQUIRE(compact.get_index(j) == index);
		REQUIRE(mapped.get_index(j) == (j < 11 ? j % 2 : 0));
	}
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE consecutive AS SELECT i::INTEGER k, NULLIF(i%137,0) v FROM "
	                          "range(-3000,3000) t(i) ORDER BY hash(i)"));
	for (auto &table : vector<string> {"consecutive", "labels", "duplicates"}) {
		if (table == "duplicates") {
			REQUIRE_NO_FAIL(con.Query(
			    "CREATE TABLE duplicates AS SELECT * FROM labels UNION ALL SELECT * FROM labels WHERE k%11=0"));
			REQUIRE_NO_FAIL(con.Query("INSERT INTO duplicates VALUES(NULL,31)"));
			REQUIRE_NO_FAIL(con.Query("INSERT INTO items VALUES(99000,NULL),(99001,2147483647),(99002,-2147483648)"));
		}
		for (auto threads : {"1", "4"}) {
			REQUIRE_NO_FAIL(con.Query("SET threads=" + string(threads)));
			for (auto join : {" SEMI JOIN ", " ANTI JOIN "}) {
				auto sql = "SELECT a.id,a.k FROM items a" + string(join) + table + " b ON a.k=b.k ORDER BY ALL";
				CheckCompiledPredicate(con, sql, true, "", "", false, true);
			}
			for (auto join : {" JOIN ", " LEFT JOIN ", " RIGHT JOIN ", " FULL OUTER JOIN "}) {
				auto sql = "SELECT a.id,a.k,b.v FROM items a" + string(join) + table + " b ON a.k=b.k ORDER BY ALL";
				CheckCompiledPredicate(con, sql, true, "", "", false, true);
			}
		}
	}
}
TEST_CASE("Self evolution compact head map", "[.][selfevol]") {
	auto binding = FilterBinding::LowerRow(*FilterBinding::DirectPredicate());
	REQUIRE(binding);
	CompiledFilter code(*binding, true, SetVariant::LINEAR, make_shared_ptr<JitPageBudget>(1 << 20));
	vector<ht_entry_t> entries(8192);
	int32_t stored[2] = {7, -19};
	entries[0] = ht_entry_t(0, data_ptr_cast(&stored[0]));
	entries[1] = ht_entry_t(0, data_ptr_cast(&stored[1]));
	JoinDirectory table {{entries.data(), entries.size()}, 51, 0};
	Vector keys(LogicalType::INTEGER), hashes(LogicalType::HASH), pointers(LogicalType::POINTER);
	SelectionVector out(STANDARD_VECTOR_SIZE);
	for (bool collide : {false, true}) {
		{
			auto key = FlatVector::Writer<int32_t>(keys, 513);
			auto hash = FlatVector::Writer<hash_t>(hashes, 513);
			for (idx_t row = 0; row < 513; row++) {
				key.WriteValue(row % 3 == 2 ? 12 : stored[row % 3]);
				hash.WriteValue(collide ? 0 : row % 3);
			}
		}
		idx_t saved = 0;
		REQUIRE(code.TryHeads(keys, hashes, table, pointers, out, &saved) == 342);
		REQUIRE(saved == (collide ? 0 : 510));
		for (idx_t row = 0; row < 342; row++) {
			auto pos = out.get_index(row);
			REQUIRE(pos == row + row / 2);
			REQUIRE(FlatVector::GetData<data_ptr_t>(pointers)[pos] == data_ptr_cast(&stored[row % 2]));
		}
	}
}
TEST_CASE("Self evolution repeated integer head probes", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE dim AS SELECT ((i%16000)*100003-800000000)::INT k,i v FROM range(32000) t(i)"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE fact AS SELECT ((i%29)*100003-800100003)::INT k,i id FROM range(131099) t(i)"));
	for (string threads : {"1", "4"}) {
		REQUIRE_NO_FAIL(con.Query("SET threads=" + threads));
		for (string kind : {"INNER", "LEFT", "FULL"}) {
			CheckCompiledPredicate(con, "SELECT id,v FROM fact " + kind + " JOIN dim USING(k) ORDER BY ALL", true, "",
			                       "", false, true);
		}
	}
}
TEST_CASE("Self evolution grouped sparse probes", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE events AS SELECT (i%65537*30011-1000000000)::INT k, i v FROM range(131075) t(i)"));
	for (string threads : {"1", "4"}) {
		REQUIRE_NO_FAIL(con.Query("SET threads=" + threads));
		CheckCompiledPredicate(con,
		                       "SELECT count(*), sum(v), sum(peak) FROM events JOIN "
		                       "(SELECT k,max(v) peak FROM events WHERE v%3<>0 GROUP BY k) g USING(k)",
		                       true, "", "", false, true);
	}
}

TEST_CASE("Self evolution sparse integer heads", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE sparse AS SELECT (i%99*37000000-1800000000)::INT k,i v FROM range(501) t(i)"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE probes AS SELECT (i%102*37000000-1800000000)::INT k,i id FROM range(4101) t(i)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO probes VALUES(NULL,5000),(-2147483648,5001),(2147483647,5002)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO sparse VALUES(NULL,9000),(-12345678,9001)"));
	for (string threads : {"1", "4"}) {
		REQUIRE_NO_FAIL(con.Query("SET threads=" + threads));
		for (string kind : {"INNER", "LEFT", "RIGHT", "FULL"}) {
			CheckCompiledPredicate(con,
			                       "SELECT p.id,s.v FROM probes p " + kind + " JOIN sparse s USING(k) ORDER BY ALL",
			                       true, "", "", false, true);
		}
	}
}

TEST_CASE("Self evolution hash probe output", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE l AS SELECT i k,CASE WHEN i>=2048 AND i%17=0 THEN NULL WHEN i%5=0 THEN '' ELSE "
	              "repeat('界',8)||i%73 END s,i%53 v FROM range(4099) t(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE r AS SELECT i%521 k,CASE WHEN i%5=0 THEN '' ELSE "
	                          "repeat('界',8)||i%73 END s,NULLIF(i%39,1) v FROM range(1193) t(i)"));
	for (string threads : {"1", "4"}) {
		REQUIRE_NO_FAIL(con.Query("SET threads=" + threads));
		CheckCompiledPredicate(con, "SELECT l.k,r.k,l.s,r.v FROM l JOIN r ON l.s=r.s ORDER BY ALL", true, "", "", false,
		                       true);
		CheckCompiledPredicate(con, "SELECT l.k,l.s,r.v FROM l LEFT JOIN r ON l.k=r.k AND l.s=r.s ORDER BY ALL", true);
		CheckCompiledPredicate(con, "SELECT l.k,l.s FROM l ANTI JOIN r ON l.s=r.s AND l.k=r.k ORDER BY ALL", true);
		for (string key : {"s", "k"}) {
			CheckCompiledPredicate(
			    con, "SELECT l.k,r.k,l.v,r.v FROM l JOIN r ON l." + key + "=r." + key + " AND l.v>r.v ORDER BY ALL",
			    true);
		}
	}
}
TEST_CASE("Self evolution residual chain batches", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE fact AS SELECT IF(i<40000,1,i) k,NULLIF(i%99,3) x FROM range(40020) t(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE probe AS SELECT i k, i%25 y FROM range(80000) t(i)"));
	auto rows = make_shared_ptr<std::atomic<idx_t>>(0);
	for (string kind : {"INNER", "LEFT"}) {
		for (string predicate : {"p.y+f.x>50", "p.y+f.x>116", "p.y+f.x>=2"}) {
			auto sql = "SELECT p.k,p.y,f.x FROM probe p " + kind + " JOIN fact f ON p.k=f.k AND " + predicate +
			           " ORDER BY ALL";
			INFO(sql);
			auto native = con.Query(sql);
			REQUIRE_FALSE(native->HasError());
			*rows = 0;
			test_hooks::EnableResidualBatch(*con.context, rows);
			auto actual = con.Query(sql);
			FilterExperiment::Disable(*con.context);
			REQUIRE_FALSE(actual->HasError());
			REQUIRE(native->Equals(*actual));
			REQUIRE((rows->load() > 0) == (kind == "INNER"));
		}
	}
}
TEST_CASE("Self evolution YihuDB residual batches", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto sql = YihuDBQuery(root, "Q69");
	REQUIRE_NO_FAIL(con.Query(sql));
	using Clock = std::chrono::steady_clock;
	auto us = [](Clock::time_point t) {
		return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t).count();
	};
	auto start = Clock::now();
	auto rows = make_shared_ptr<std::atomic<idx_t>>(0);
	auto prep = us(start);
	int64_t net = -prep, noise = 0;
	auto measure = [&](const string &id, const string &query) {
		for (idx_t j = 0; j < 2; j++) {
			auto swap = (j == 1) != (std::getenv("YIHUDB_REVERSE") != nullptr);
			unique_ptr<QueryResult> result[2];
			int64_t elapsed[2];
			*rows = 0;
			for (idx_t k = 0; k < 2; k++) {
				auto arm = k ^ swap;
				start = Clock::now();
				if (arm) {
					test_hooks::EnableResidualBatch(*con.context, rows);
				}
				result[arm] = con.Query(query);
				if (arm) {
					FilterExperiment::Disable(*con.context);
				}
				elapsed[arm] = us(start);
				REQUIRE_FALSE(result[arm]->HasError());
			}
			REQUIRE(result[0]->Equals(*result[1]));
			REQUIRE((rows->load() > 0) == (id != "control"));
			(id == "control" ? noise : net) += elapsed[0] - elapsed[1];
			std::printf("CHAIN_PAIR,%s,%d,%lld,%lld,%llu\n", id.c_str(), int(swap), (long long)elapsed[0],
			            (long long)elapsed[1], (unsigned long long)rows->load());
			std::fflush(stdout);
		}
	};
	measure("Q69", sql);
	measure("control", "SELECT sum(id) FROM test.city");
	start = Clock::now();
	REQUIRE(rows.use_count() == 1);
	rows.reset();
	auto retire = us(start);
	std::printf("CHAIN_NET,%lld,%lld,%lld,%lld\n", (long long)(net - retire), (long long)noise, (long long)prep,
	            (long long)retire);
}
TEST_CASE("Self evolution YihuDB single probe", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto id = std::getenv("YIHUDB_SINGLE_PROBE");
	string key = id ? id : "Q627";
	const bool boundary = !std::getenv("YIHUDB_ROW_PROBE");
	CheckCompiledPredicate(con, YihuDBQuery(root, key), boundary, key, "", false, true);
}
TEST_CASE("Self evolution YihuDB outer probe", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto sql = YihuDBQuery(root, "Q307");
	auto native = con.Query(sql);
	REQUIRE_FALSE(native->HasError());
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='statistics_propagation'"));
	auto preserved = con.Query(sql);
	REQUIRE_FALSE(preserved->HasError());
	REQUIRE(native->Equals(*preserved));
	CheckCompiledPredicate(con, sql, true, "Q307");
}
TEST_CASE("Self evolution YihuDB integer probe layouts", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	auto requested = std::getenv("YIHUDB_PROBE_LAYOUTS");
	if (!root || !requested) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto &ctx = *con.context;
	struct Counts {
		std::atomic<idx_t> bound {0}, small {0}, large {0}, bitmap {0}, refused {0}, regular {0};
	};
	class Audit final : public FilterKernel {
	public:
		Audit(Counts &counts_p, const CompiledFilter &code_p, bool active_p)
		    : counts(counts_p), code(code_p), active(active_p) {
		}
		idx_t Id() const override {
			return active ? 1 : 0;
		}
		const char *Implementation() const override {
			return "probe_layout";
		}
		std::optional<idx_t> TrySelect(const DataChunk &, SelectionVector &) const override {
			return std::nullopt;
		}
		void RecordBoundary(idx_t n, idx_t, uint64_t) const override {
			counts.regular += n;
		}
		std::optional<idx_t> TryDirect(const Vector &keys, array_ptr<const uint64_t> entries, int32_t lower,
		                               Vector &ptrs, SelectionVector &out, optional_ptr<SelectionVector> mapping,
		                               std::optional<array_ptr<bool>> flags, idx_t domain) const override {
			auto result = code.TryDirect(keys, entries, lower, ptrs, out, mapping, flags, domain);
			if (!result) {
				counts.refused += keys.size();
			} else if (flags) {
				counts.bitmap += keys.size();
			} else if (entries.size() <= PerfectHashJoinTable::DefaultRowCapacity()) {
				counts.small += keys.size();
			} else {
				counts.large += keys.size();
			}
			return result;
		}

	private:
		Counts &counts;
		const CompiledFilter &code;
		bool active;
	};
	auto binding = FilterBinding::LowerRow(*FilterBinding::DirectPredicate());
	REQUIRE(binding);
	auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
	{
		CompiledFilter code(*binding, true, SetVariant::LINEAR, pages);
		for (auto &id : StringUtil::Split(requested, ',')) {
			auto sql = YihuDBQuery(root, id);

			Counts counts;
			for (bool active : {false, true}) {
				auto enable = [&] {
					FilterExperiment::EnableBoundary(
					    ctx,
					    [&] {
						    return [&](const Expression &expr) -> unique_ptr<FilterKernel> {
							    auto b = FilterBinding::LowerRow(expr);
							    if (!b || !code.Graph().Matches(b->Graph())) {
								    return nullptr;
							    }
							    ++counts.bound;
							    return make_uniq<Audit>(counts, code, active);
						    };
					    },
					    true);
				};
				auto native = con.Query(sql);
				REQUIRE_FALSE(native->HasError());
				enable();
				auto actual = con.Query(sql);
				FilterExperiment::Disable(ctx);
				REQUIRE_FALSE(actual->HasError());
				REQUIRE(native->Equals(*actual));

				if (active && (counts.small || counts.large || counts.bitmap) && !counts.refused) {
					YihuDBFixedWindow(id).Measure(con, sql, enable, [&] { FilterExperiment::Disable(ctx); });
				}
			}
			std::printf("JOIN_LAYOUT,%s,%llu,%llu,%llu,%llu,%llu,%llu\n", id.c_str(),
			            (unsigned long long)counts.bound.load(), (unsigned long long)counts.regular.load(),
			            (unsigned long long)counts.small.load(), (unsigned long long)counts.large.load(),
			            (unsigned long long)counts.bitmap.load(), (unsigned long long)counts.refused.load());
			std::fflush(stdout);
		}
	}
	REQUIRE(pages->reserved == 0);
}

TEST_CASE("Self evolution YihuDB chain admission", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE samples AS SELECT (i%97)::INTEGER k, "
	                          "IF(i%41=0,NULL,(i%701)::DOUBLE) v FROM range(1600000) t(i)"));
	const string train = "SELECT count(*), sum(k) FROM samples a WHERE a.v > "
	                     "(SELECT avg(b.v) FROM samples b WHERE b.k=a.k)";
	using Clock = std::chrono::steady_clock;
	auto elapsed = [](Clock::time_point start) {
		return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
	};
	auto expected = con.Query(train);
	REQUIRE_FALSE(expected->HasError());
	auto &ctx = *con.context;
	std::optional<FilterBinding> shape;
	unique_ptr<CompiledFilter> code;
	std::atomic<idx_t> rows {0}, refused {0}, direct {0};
	auto enable = [&] {
		FilterExperiment::EnableBoundary(ctx, [&] {
			return [&](const Expression &expr) -> unique_ptr<FilterKernel> {
				auto binding = FilterBinding::LowerRow(expr);
				if (!binding) {
					return nullptr;
				}
				if (!code) {
					if (!shape) {
						shape = std::move(binding);
					}
					return nullptr;
				}
				auto bound = code->Rebind(std::move(*binding));
				if (!bound) {
					return nullptr;
				}
				auto probe = make_uniq<FixedFilterProbe>(std::move(bound), refused, &rows);
				probe->direct = &direct;
				probe->chain_only = true;
				return std::move(probe);
			};
		});
	};
	const bool reverse = std::getenv("YIHUDB_REVERSE") != nullptr;
	auto window = [&](const char *name, const string &sql, idx_t count, bool hit) {
		idx_t work = 0;
		for (idx_t pair = 0; pair < count; pair++) {
			unique_ptr<QueryResult> result[2];
			int64_t us[2];
			auto first = (pair % 2) ^ reverse;
			for (idx_t pos = 0; pos < 2; pos++) {
				auto arm = pos ^ first;
				auto start = Clock::now();
				if (arm) {
					enable();
				}
				result[arm] = con.Query(sql);
				if (arm) {
					FilterExperiment::Disable(ctx);
				}
				us[arm] = elapsed(start);
				REQUIRE_FALSE(result[arm]->HasError());
			}
			REQUIRE(result[0]->Equals(*result[1]));
			auto n = direct.exchange(0);
			REQUIRE(rows.exchange(0) == n);
			REQUIRE(refused.load() == 0);
			REQUIRE((n > 0) == hit);
			if (!pair) {
				work = n;
			}
			REQUIRE(work == n);
			std::printf("CHAIN_PAIR,%s,%u,%lld,%lld,%llu\n", name, NumericCast<uint32_t>(first), (long long)us[0],
			            (long long)us[1], (unsigned long long)n);
		}
	};
	window("observe", train, 4, false);
	REQUIRE(shape);
	auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
	auto start = Clock::now();
	code = make_uniq<CompiledFilter>(*shape, true, SetVariant::LINEAR, pages);
	window("calibrate", train, 2, true);
	auto prep = elapsed(start);
	auto reserved = pages->reserved.load();
	REQUIRE(reserved > 0);
	REQUIRE(pages->last_worker_rss.load() > 0);
	auto pairs = YihuDBReusePairs(4);
	window("Q538", YihuDBQuery(root, "Q538"), pairs, true);
	window("control", "SELECT sum(price) FROM test.prod", pairs, false);
	start = Clock::now();
	code.reset();
	auto retire = elapsed(start);
	REQUIRE(pages->reserved.load() == 0);
	std::printf("CHAIN_COST,%lld,%lld,%llu,%llu\n", (long long)prep, (long long)retire, (unsigned long long)reserved,
	            (unsigned long long)pages->last_worker_rss.load());
}

TEST_CASE("Self evolution YihuDB chain predicates", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	if (std::getenv("YIHUDB_CHAIN_ONLY")) {
		CheckCompiledPredicate(con, YihuDBQuery(root, "Q538"), true, "Q538", "", false, false, true);
		return;
	}
	if (std::getenv("YIHUDB_DATE_CHAIN")) {
		CheckCompiledPredicate(con, YihuDBQuery(root, "Q556"), true, "Q556");
		return;
	}
	if (std::getenv("YIHUDB_EXTRA_CHAIN")) {
		CheckCompiledPredicate(con, YihuDBQuery(root, "Q09"), true, "Q09");
		return;
	}
	CheckCompiledPredicate(con, YihuDBQuery(root, "Q538"), true, "Q538");
	CheckCompiledPredicate(con, YihuDBQuery(root, "Q648"), true, "Q648");
}

TEST_CASE("Self evolution aggregate selection", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	auto expr = BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHAN,
	                                              make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0),
	                                              make_uniq<BoundConstantExpression>(Value::BIGINT(-1)));
	auto shape = FilterBinding::Lower(*expr);
	REQUIRE(shape);
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	YihuDBFixedWindow build("Q784");
	CompiledFilter code(*shape, true, SetVariant::LINEAR, pages);
	if (pages) {
		build.Built(*pages);
	}
	auto check = [&](const string &sql, idx_t rows) {
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		std::atomic<idx_t> scanned {0}, fallback {0};
		EnableProbe(*con.context, code, fallback, &scanned);
		auto actual = con.Query(sql);
		FilterExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		std::printf("AGG_SELECT,%llu,%llu\n", (unsigned long long)scanned.load(), (unsigned long long)fallback.load());
		REQUIRE(scanned == rows);
		REQUIRE(fallback == 0);
	};
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT NULLIF(i%7,0) x FROM range(8195) r(i)"));
	check("SELECT count(*), count(*) FILTER(x>3), sum(x) FILTER(x>3) FROM t", 8195);
	if (auto root = std::getenv("YIHUDB_COVERAGE_ROOT")) {
		SetupYihuDB(con, root);
		auto sql = YihuDBQuery(root, "Q784");
		check(sql, 100000000);
		std::atomic<idx_t> fallback {0};
		YihuDBFixedWindow("Q784").Measure(
		    con, sql, [&] { EnableProbe(*con.context, code, fallback); },
		    [&] { FilterExperiment::Disable(*con.context); });
		REQUIRE(fallback == 0);
	}
}

TEST_CASE("Self evolution checked cast replay", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	auto &ctx = *con.context;
	auto bound = FilterBinding::Lower(*CastPredicate(ctx, ExpressionType::COMPARE_GREATERTHAN, 0));
	REQUIRE(bound.has_value());
	CompiledFilter code(*bound, true);
	std::atomic<idx_t> fallbacks {0};
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t(x BIGINT); INSERT INTO t VALUES (5),(NULL),(2147483648),(7)"));
	// Keep a residual filter above the limit without disabling pushdown.
	string sql = "SELECT x FROM (SELECT x FROM t LIMIT 4) s WHERE CAST(x AS INTEGER)>3";
	auto native = con.Query(sql);
	REQUIRE(native->HasError());
	EnableProbe(ctx, code, fallbacks);
	REQUIRE(con.Query("EXPLAIN " + sql)->ToString().find("fixed_filter_probe") != string::npos);
	auto actual = con.Query(sql);
	REQUIRE(actual->HasError());
	REQUIRE(actual->GetError() == native->GetError());
	REQUIRE(fallbacks.load() == 1);
	auto result = con.Query("SELECT x FROM t WHERE TRY_CAST(x AS INTEGER)>3 ORDER BY x");
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->Fetch()->size() == 2);
	REQUIRE(fallbacks.load() == 1);
	FilterExperiment::Disable(ctx);
}

static void CheckBigIntQuery(Connection &con, const string &key, const string &sql, bool membership) {
	auto &ctx = *con.context;
	auto catalog = KernelCatalog::Get(ctx);
	FilterObservation::Enable(ctx);
	auto expected = con.Query(sql);
	REQUIRE_FALSE(expected->HasError());
	REQUIRE_NO_FAIL(con.Query(sql));
	FilterObservation::Disable(ctx);
	auto report = catalog->RunMaintenance(ctx);
	std::printf("%s_GATE,%s,%d,%llu,%.0f,%.0f,%.0f\n", membership ? "SET" : "CAST", key.c_str(), int(report.status),
	            (unsigned long long)report.elapsed_ns, report.native_ns, report.fixed_ns, report.savings_ns);
	std::fflush(stdout);
	REQUIRE(report.selected);
	REQUIRE((membership ? report.selected->graph.IsBigIntSet() : report.selected->graph.IsCheckedCastComparison()));
	REQUIRE((report.status == MaintenanceStatus::PUBLISHED || report.status == MaintenanceStatus::UNPROFITABLE));
	unique_ptr<CompiledFilter> probe;
	if (report.status == MaintenanceStatus::UNPROFITABLE) {
		REQUIRE_FALSE(catalog->Capture().Lookup(report.selected->graph));
		auto &nodes = report.selected->graph.GetRegion().nodes;
		auto predicate = membership
		                     ? BigIntSetPredicate(vector<int64_t>(report.selected->graph.GetRegion().constant_count, 0))
		                     : CastPredicate(ctx, nodes[nodes.size() - 2].operation, 0);
		probe = make_uniq<CompiledFilter>(FilterBinding::Lower(*predicate).value(), true);
	}
	std::atomic<idx_t> fallbacks {0};
	auto enable = [&]() {
		if (report.status == MaintenanceStatus::PUBLISHED) {
			KernelCatalog::EnableExperiment(ctx);
		} else {
			EnableProbe(ctx, *probe, fallbacks);
		}
	};
	enable();
	REQUIRE(con.Query("EXPLAIN " + sql)->ToString().find("SelfEvol") != string::npos);
	FilterObservation::Enable(ctx);
	auto actual = con.Query(sql);
	REQUIRE_FALSE(actual->HasError());
	REQUIRE(expected->Equals(*actual));
	FilterObservation::Disable(ctx);
	FilterExperiment::Disable(ctx);
	auto window = FilterObservation::Take(ctx);
	REQUIRE(window.profile.Entries().size() == 1);
	auto &entry = window.profile.Entries().front();
	REQUIRE(entry.version == (probe ? 1 : report.version));
	auto &work = entry.work;
	std::printf("%s_TRACE,%s,%llu,%llu,%llu,%llu,%llu\n", membership ? "SET" : "CAST", key.c_str(),
	            (unsigned long long)entry.version, (unsigned long long)work.rows, (unsigned long long)work.hits,
	            (unsigned long long)work.blocks, (unsigned long long)work.eligible_blocks);
	REQUIRE(work.eligible_rows > 0);
	for (int round = 0; round < 4; round++) {
		unique_ptr<QueryResult> results[2];
		for (int pos = 0; pos < 2; pos++) {
			auto arm = (round + pos) % 2;
			if (arm) {
				enable();
			}
			auto start = std::chrono::steady_clock::now();
			results[arm] = con.Query(sql);
			auto us =
			    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
			REQUIRE_FALSE(results[arm]->HasError());
			if (arm) {
				FilterExperiment::Disable(ctx);
			}
			std::printf("%s_TIME,%s,%d,%d,%d,%lld\n", membership ? "SET" : "CAST", key.c_str(), round, pos, arm,
			            (long long)us);
			std::fflush(stdout);
		}
		REQUIRE(results[0]->Equals(*results[1]));
	}
	catalog->Retire(false);
}
TEST_CASE("Self evolution mixed bigint membership", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=4"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE mixed AS SELECT CASE WHEN i%11=0 THEN NULL ELSE (i%7-3)*1099511627776 END "
	                          "AS x FROM range(4000000) t(i)"));
	// Keep a residual filter above LIMIT. Include NULLs and keys with identical low words.
	CheckBigIntQuery(
	    con, "mixed",
	    "SELECT count(*),sum(x) FROM (SELECT x FROM mixed LIMIT 3999999) t WHERE x IN (-1099511627776,2199023255552)",
	    true);
}
static void CheckBigIntWorkload(const vector<string> &queries, bool membership) {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	for (const auto &key : queries) {
		INFO(key);
		std::ifstream file(string(root) + "/test/queries_full/" + key + ".sql");
		REQUIRE(file.good());
		std::stringstream buffer;
		buffer << file.rdbuf();
		auto sql = buffer.str();
		CheckBigIntQuery(con, key, sql, membership);
	}
}
TEST_CASE("Self evolution YihuDB checked cast", "[.][selfevol]") {
	CheckBigIntWorkload({"Q222", "Q294", "Q295"}, false);
}
TEST_CASE("Self evolution YihuDB bigint membership", "[.][selfevol]") {
	CheckBigIntWorkload({"Q274"}, true);
}
#ifdef SELFEVOL_JITLINK_BUDGET
TEST_CASE("Self evolution bigint predicate maintenance", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	auto catalog = KernelCatalog::Get(ctx);
	auto binding = FilterBinding::Lower(*BigIntCondition(-3, 5)).value();
	auto other = FilterBinding::Lower(*BigIntCondition(100, 200)).value();
	auto denied = make_shared_ptr<JitPageBudget>(1);
	REQUIRE_THROWS_WITH(CompiledFilter(binding, true, SetVariant::LINEAR, denied), Catch::Contains("page budget"));
	REQUIRE(denied->reserved.load() == 0);
	auto abi = KernelABI::PublishedFilter(binding.Graph());
	REQUIRE(abi);
	REQUIRE(abi->version == 8);
	auto replay = [&](uint64_t ns, std::optional<idx_t> limit = std::nullopt, MaintenanceLimits limits = {}) {
		FilterWork work;
		work.Add(2048, 1024, true, ns);
		catalog->Commit(binding.Graph(), 0, work);
		catalog->Commit(binding.Graph(), 0, work);
		return catalog->RunMaintenance(ctx, MaintenanceSource::REPLAY, limit, limits);
	};
	auto skipped = replay(1000000000, 0);
	REQUIRE(skipped.validation_rows == 0);
	MaintenanceLimits limits;
	limits.observation_ns = 1000000000;
	auto capped = replay(1000000000, 1, limits);
	REQUIRE(capped.status == MaintenanceStatus::UNPROFITABLE);
	REQUIRE(capped.forecast.MaximumSavings() == limits.observation_ns);
	REQUIRE(capped.validation_rows == 0);
	REQUIRE(catalog->LiveSlots() == 0);
	REQUIRE(skipped.status == MaintenanceStatus::UNPROFITABLE);
	auto cold = replay(1);
	REQUIRE(cold.status == MaintenanceStatus::UNPROFITABLE);
	REQUIRE(cold.validation_rows > 0);
	REQUIRE_FALSE(catalog->Acquire(binding));
	REQUIRE(catalog->ReservedJitBytes() == 0);
	REQUIRE(catalog->LiveSlots() == 0);
	auto report = replay(1000000000);
	REQUIRE((report.status == MaintenanceStatus::UNPROFITABLE || report.status == MaintenanceStatus::PUBLISHED));
	std::printf("PREDICATE_GATE,%d,%llu,%.0f,%llu\n", report.status == MaintenanceStatus::PUBLISHED,
	            (unsigned long long)report.elapsed_ns, report.savings_ns,
	            (unsigned long long)report.reserved_jit_bytes);
	std::fflush(stdout);
	if (report.status == MaintenanceStatus::PUBLISHED) {
		auto lease = catalog->Acquire(other);
		REQUIRE(lease);
		REQUIRE_FALSE(catalog->Acquire(FilterBinding::Lower(*BigIntSetPredicate({100, 200})).value()));
		auto reused = replay(1000000000);
		REQUIRE(reused.status == MaintenanceStatus::REUSED);
		REQUIRE(reused.version == report.version);
		catalog->Retire(false);
		REQUIRE_FALSE(catalog->Acquire(binding));
		REQUIRE(catalog->LiveSlots() == 1);
		REQUIRE(catalog->ReservedJitBytes() == report.reserved_jit_bytes);
		REQUIRE(replay(1000000000).status == MaintenanceStatus::FULL);
		DataChunk input;
		input.Initialize(ctx, {LogicalType::BIGINT});
		input.data[0].Append(Value::BIGINT(0));
		input.data[0].Append(Value::BIGINT(150));
		input.data[0].Append(Value(LogicalType::BIGINT));
		input.CheckCardinality(3);
		SelectionVector output(3);
		REQUIRE(lease->TrySelect(input, output) == 2);
		REQUIRE(output.get_index(0) == 1);
		REQUIRE(output.get_index(1) == 2);
		lease.reset();
		REQUIRE(report.retention->Released());
	}
	REQUIRE(catalog->ReservedJitBytes() == 0);
	REQUIRE(catalog->LiveSlots() == 0);
}

enum class PredicateWindow : uint8_t { SAME_JOIN, RANGE, GREATER, CHANNEL };

static void MeasurePredicateWindow(PredicateWindow mode) {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	auto &ctx = *con.context;
	auto catalog = KernelCatalog::Get(ctx);
	using Clock = std::chrono::steady_clock;
	auto micros = [](Clock::time_point start) {
		return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
	};
	auto query = [&](const string &key) {
		std::ifstream file(string(root) + "/test/queries_full/" + key + ".sql");
		REQUIRE(file.good());
		std::stringstream buffer;
		buffer << file.rdbuf();
		return buffer.str();
	};
	auto pair = [&](const string &sql, bool training, bool experiment_first) {
		unique_ptr<QueryResult> results[2];
		int64_t times[2] {};
		for (bool arm : {experiment_first, !experiment_first}) {
			auto start = Clock::now();
			if (arm && training) {
				FilterObservation::Enable(ctx);
			} else if (arm) {
				KernelCatalog::EnableExperiment(ctx);
			}
			results[arm] = con.Query(sql);
			if (arm && training) {
				FilterObservation::Disable(ctx);
			} else if (arm) {
				FilterExperiment::Disable(ctx);
			}
			times[arm] = micros(start);
			REQUIRE_FALSE(results[arm]->HasError());
		}
		REQUIRE(results[0]->Equals(*results[1]));
		std::printf("PREDICATE_PAIR,%d,%d,%lld,%lld\n", training, experiment_first, (long long)times[0],
		            (long long)times[1]);
		std::fflush(stdout);
	};
	const bool transfer = mode != PredicateWindow::SAME_JOIN;
	const bool range = mode == PredicateWindow::RANGE;
	const bool reverse = transfer && std::getenv("YIHUDB_REVERSE");
	auto generated = [&](const string &value, const string &threshold) {
		return "SELECT count(*) FROM (SELECT " + value + " AS x FROM range(32000000) t(i) LIMIT 32000000) s WHERE " +
		       (range ? "x IS NULL OR x BETWEEN 0 AND " : "x > ") + threshold;
	};
	const bool channel = mode == PredicateWindow::CHANNEL;
	auto training =
	    transfer && !channel ? generated("CASE WHEN i%101=0 THEN NULL ELSE (i*7919)%10000 END", "5000") : query("Q323");
	if (transfer) {
		REQUIRE_NO_FAIL(con.Query(training));
	}
	std::printf("PREDICATE_WINDOW,%u,%d\n", static_cast<uint32_t>(mode), reverse);
	pair(training, true, reverse);
	pair(training, true, !reverse);
	auto start = Clock::now();
	auto report = catalog->RunMaintenance(ctx);
	auto preparation = micros(start);
	REQUIRE(report.selected);
	REQUIRE(report.selected->graph.IsBigIntPredicate());
	REQUIRE(report.selected->work.executions == 2);
	REQUIRE((report.status == MaintenanceStatus::PUBLISHED || report.status == MaintenanceStatus::UNPROFITABLE));
	std::printf("PREDICATE_PREP,%llu,%lld,%llu,%.0f,%llu\n", (unsigned long long)report.version, (long long)preparation,
	            (unsigned long long)report.selected->work.eligible_ns, report.savings_ns,
	            (unsigned long long)report.reserved_jit_bytes);
	std::fflush(stdout);
	if (transfer) {
		auto &work = report.selected->work;
		std::printf("PREDICATE_TRAIN,%llu,%llu\n", (unsigned long long)work.rows, (unsigned long long)work.hits);
		auto measure = [&](const string &name, const string &sql, bool control = false) {
			INFO(name);
			FilterObservation::Enable(ctx);
			KernelCatalog::EnableExperiment(ctx);
			REQUIRE_NO_FAIL(con.Query(sql));
			FilterExperiment::Disable(ctx);
			FilterObservation::Disable(ctx);
			auto window = FilterObservation::Take(ctx);
			std::printf("PREDICATE_CASE,%s\n", name.c_str());
			if (!control) {
				REQUIRE(window.profile.Entries().size() == 1);
				auto &entry = window.profile.Entries().front();
				REQUIRE(entry.graph.Matches(report.selected->graph));
				REQUIRE(entry.version == report.version);
				REQUIRE(entry.work.eligible_rows > 0);
				std::printf("PREDICATE_TRACE,%llu,%llu,%llu,%llu\n", (unsigned long long)entry.version,
				            (unsigned long long)entry.work.rows, (unsigned long long)entry.work.hits,
				            (unsigned long long)entry.work.eligible_rows);
			} else {
				REQUIRE(window.profile.Entries().empty());
			}
			pair(sql, false, reverse);
			pair(sql, false, !reverse);
		};
		if (channel) {
			measure("channel",
			        "SELECT c.channel,count(*) FROM test.clicks c LEFT JOIN test.prod p ON c.product_id=p.id "
			        "WHERE p.id IS NULL OR p.id BETWEEN 10001 AND 100000 GROUP BY c.channel ORDER BY c.channel");
		} else {
			measure("low", generated("i//3200", range ? "99" : "9899"));
			measure("high", generated("CASE WHEN i%5=0 THEN NULL ELSE i%10000 END", range ? "9499" : "499"));
			if (range) {
				measure("Q366", query("Q366"));
			} else {
				measure("Q633", query("Q633"));
				measure("Q679", query("Q679"));
			}
		}
		measure("control", "SELECT sum(i%997) FROM range(32000000) t(i)", true);
	} else if (report.status == MaintenanceStatus::PUBLISHED) {
		auto reuse = query("Q324");
		pair(reuse, false, false);
		pair(reuse, false, true);
		FilterObservation::Enable(ctx);
		KernelCatalog::EnableExperiment(ctx);
		REQUIRE_NO_FAIL(con.Query(reuse));
		FilterExperiment::Disable(ctx);
		FilterObservation::Disable(ctx);
		auto window = FilterObservation::Take(ctx);
		REQUIRE(window.profile.Entries().size() == 1);
		auto &entry = window.profile.Entries().front();
		REQUIRE(entry.version == report.version);
		REQUIRE(entry.graph.Matches(report.selected->graph));
		REQUIRE(entry.work.eligible_rows > 0);
		REQUIRE(entry.work.eligible_rows == entry.work.rows);
		std::printf("PREDICATE_REUSE,%llu,%llu,%llu\n", (unsigned long long)entry.version,
		            (unsigned long long)entry.work.rows, (unsigned long long)entry.work.hits);
	} else {
		REQUIRE_FALSE(catalog->Capture().Lookup(report.selected->graph));
	}
	start = Clock::now();
	catalog->Retire(false);
	auto retirement = micros(start);
	REQUIRE(catalog->ReservedJitBytes() == 0);
	REQUIRE(catalog->LiveSlots() == 0);
	std::printf("PREDICATE_RETIRE,%lld,%.3f\n", (long long)retirement,
	            report.retention ? report.retention->ByteSeconds().value_or(-1) : -1);
	std::fflush(stdout);
}

TEST_CASE("Self evolution YihuDB predicate maintenance", "[.][selfevol]") {
	MeasurePredicateWindow(PredicateWindow::SAME_JOIN);
}
TEST_CASE("Self evolution YihuDB channel transfer", "[.][selfevol]") {
	MeasurePredicateWindow(PredicateWindow::CHANNEL);
}
TEST_CASE("Self evolution YihuDB predicate transfer", "[.][selfevol]") {
	MeasurePredicateWindow(PredicateWindow::RANGE);
	MeasurePredicateWindow(PredicateWindow::GREATER);
}

TEST_CASE("Self evolution YihuDB multi column predicate", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	auto &ctx = *con.context;
	std::ifstream file(string(root) + "/test/queries_full/Q398.sql");
	REQUIRE(file.good());
	std::stringstream buffer;
	buffer << file.rdbuf();
	auto expected = con.Query(buffer.str());
	REQUIRE_FALSE(expected->HasError());
	vector<unique_ptr<Expression>> terms;
	terms.push_back(make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_IS_NULL, LogicalType::BOOLEAN,
	                                                   make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0)));
	terms.push_back(BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHAN,
	                                                  make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 1),
	                                                  make_uniq<BoundConstantExpression>(Value::BIGINT(-1))));
	auto shape =
	    FilterBinding::Lower(*BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR, std::move(terms)));
	REQUIRE(shape);
	auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
	{
		YihuDBFixedWindow timing("Q398");
		CompiledFilter code(*shape, true, SetVariant::LINEAR, pages);
		timing.Built(*pages);
		std::atomic<idx_t> fallbacks {0};
		EnableProbe(ctx, code, fallbacks);
		FilterObservation::Enable(ctx);
		auto actual = con.Query(buffer.str());
		FilterObservation::Disable(ctx);
		FilterExperiment::Disable(ctx);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		auto window = FilterObservation::Take(ctx);
		REQUIRE(window.profile.Entries().size() == 1);
		auto &entry = window.profile.Entries()[0];
		REQUIRE(entry.version == 1);
		REQUIRE(entry.graph.Matches(shape->Graph()));
		REQUIRE(entry.work.rows > 0);
		std::printf("MULTI_TRACE,Q398,%llu,%llu,%llu\n", (unsigned long long)entry.work.rows,
		            (unsigned long long)entry.work.hits, (unsigned long long)fallbacks.load());
		std::fflush(stdout);
		REQUIRE(fallbacks.load() == 0);
		timing.Measure(
		    con, buffer.str(), [&] { EnableProbe(ctx, code, fallbacks); }, [&] { FilterExperiment::Disable(ctx); });
		REQUIRE(fallbacks.load() == 0);
	}
	REQUIRE(pages->reserved.load() == 0);
}

TEST_CASE("Self evolution YihuDB bigint predicate", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	auto &ctx = *con.context;
	auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
	{
		// Deliberately different literals: only the bound SQL supplies execution values.
		auto shape = FilterBinding::Lower(*BigIntCondition(-3, 5));
		REQUIRE(shape);
		CompiledFilter code(*shape, true, SetVariant::LINEAR, pages);
		bool fixed_first = false;
		for (string key : {"Q320", "Q329"}) {
			INFO(key);
			std::ifstream file(string(root) + "/test/queries_full/" + key + ".sql");
			REQUIRE(file.good());
			std::stringstream buffer;
			buffer << file.rdbuf();
			auto sql = buffer.str();
			std::atomic<idx_t> fallbacks {0};
			unique_ptr<QueryResult> results[2];
			for (bool fixed : {fixed_first, !fixed_first}) {
				if (fixed) {
					EnableProbe(ctx, code, fallbacks);
					FilterObservation::Enable(ctx);
				}
				results[fixed] = con.Query(sql);
				if (fixed) {
					FilterObservation::Disable(ctx);
					FilterExperiment::Disable(ctx);
				}
				REQUIRE_FALSE(results[fixed]->HasError());
			}
			REQUIRE(results[0]->Equals(*results[1]));
			auto window = FilterObservation::Take(ctx);
			REQUIRE(window.profile.Entries().size() == 1);
			auto &entry = window.profile.Entries().front();
			REQUIRE(entry.version == 1);
			REQUIRE(entry.graph.Matches(code.Graph()));
			auto &work = entry.work;
			std::printf("BIGINT_TRACE,%s,%llu,%llu,%llu,%llu,%llu\n", key.c_str(), (unsigned long long)work.rows,
			            (unsigned long long)work.hits, (unsigned long long)work.blocks,
			            (unsigned long long)work.eligible_rows, (unsigned long long)fallbacks.load());
			std::fflush(stdout);
			REQUIRE(work.eligible_rows > 0);
			REQUIRE(work.eligible_blocks + fallbacks.load() == work.blocks);
			REQUIRE(work.eligible_rows == work.rows);
			REQUIRE(fallbacks.load() == 0);
			fixed_first = !fixed_first;
		}
	}
	REQUIRE(pages->reserved.load() == 0);
}
#endif
#endif

#ifdef SELFEVOL_TEST_LLVM
#ifdef SELFEVOL_JITLINK_BUDGET
TEST_CASE("Self evolution YihuDB scan candidates", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	auto ids = std::getenv("YIHUDB_SCAN_IDS");
	const bool scan = !std::getenv("YIHUDB_ROW_FILTER");
	if (!root || !ids) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto &ctx = *con.context;
	for (auto &id : StringUtil::Split(ids, ',')) {
		INFO(id);
		auto sql = YihuDBQuery(root, id);
		vector<FilterBinding> shapes;
		FilterExperiment::Enable(
		    ctx,
		    [&] {
			    return [&](const Expression &expr) -> unique_ptr<FilterKernel> {
				    auto binding = scan ? FilterBinding::LowerScan(expr) : FilterBinding::LowerRow(expr);
				    if (binding && std::none_of(shapes.begin(), shapes.end(), [&](const FilterBinding &other) {
					        return other.Graph().Matches(binding->Graph());
				        })) {
					    shapes.push_back(std::move(*binding));
				    }
				    return nullptr;
			    };
		    },
		    scan);
		auto expected = con.Query(sql);
		FilterExperiment::Disable(ctx);
		REQUIRE_FALSE(expected->HasError());
		auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
		vector<unique_ptr<CompiledFilter>> codes;
		YihuDBFixedWindow window(id);
		for (auto &shape : shapes) {
			codes.push_back(make_uniq<CompiledFilter>(std::move(shape), scan, SetVariant::LINEAR, pages));
		}
		if (!codes.empty()) {
			window.Built(*pages);
		}
		std::atomic<idx_t> rows {0}, fallback {0}, bound {0};
		auto enable = [&] {
			rows = fallback = bound = 0;
			FilterExperiment::Enable(
			    ctx,
			    [&] {
				    return [&](const Expression &expr) -> unique_ptr<FilterKernel> {
					    auto binding = scan ? FilterBinding::LowerScan(expr) : FilterBinding::LowerRow(expr);
					    if (binding) {
						    for (auto &code : codes) {
							    if (!code->Graph().Matches(binding->Graph())) {
								    continue;
							    }
							    auto kernel = code->Rebind(std::move(*binding));
							    if (kernel) {
								    ++bound;
								    return make_uniq<FixedFilterProbe>(std::move(kernel), fallback, &rows);
							    }
							    break;
						    }
					    }
					    return nullptr;
				    };
			    },
			    scan);
		};
		auto disable = [&] {
			FilterExperiment::Disable(ctx);
			std::printf("%s,%s,%llu,%llu,%llu,%llu\n", scan ? "SCAN_WORK" : "FILTER_WORK", id.c_str(),
			            (unsigned long long)codes.size(), (unsigned long long)bound.load(),
			            (unsigned long long)rows.load(), (unsigned long long)fallback.load());
		};
		enable();
		auto actual = con.Query(sql);
		disable();
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		if (rows.load()) {
			window.Measure(con, sql, enable, disable);
		}
		codes.clear();
		REQUIRE(pages->reserved == 0);
		std::fflush(stdout);
	}
}
#endif

static void CheckBoundScan(Connection &con, const string &sql, bool expect_key = true, bool refuse = false,
                           const vector<string> &ids = {}) {
	INFO(sql);
	auto &ctx = *con.context;
	std::optional<FilterBinding> shape;
	FilterExperiment::Enable(
	    ctx,
	    [&] {
		    return [&](const Expression &expr) -> unique_ptr<FilterKernel> {
			    auto binding = FilterBinding::LowerScan(expr);
			    if (binding && (!expect_key || !binding->ScanKeys().empty())) {
				    shape = std::move(binding);
			    }
			    return nullptr;
		    };
	    },
	    true);
	auto expected = con.Query(sql);
	FilterExperiment::Disable(ctx);
	REQUIRE_FALSE(expected->HasError());
	REQUIRE(shape);
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	YihuDBFixedWindow build(ids.empty() ? "scan" : ids.front());
	CompiledFilter code(*shape, true, SetVariant::LINEAR, pages);
	if (ids.empty() && shape->ScanKeys().size() == 1 && shape->ScanKeys().front().type() == LogicalType::VARCHAR &&
	    shape->ScanKeys().front() == Value("urgent")) {
		Vector dict(LogicalType::VARCHAR);
		dict.Append(Value("urgent delivery"));
		dict.Append(Value(LogicalType::VARCHAR));
		dict.Append(Value("other"));
		SelectionVector map(99), hits(99);
		for (idx_t i = 0; i < 99; i++) {
			map.set_index(i, i % 3);
		}
		DataChunk input;
		input.Initialize(ctx, {LogicalType::VARCHAR});
		input.data[0].Dictionary(dict, 3, map, 99);
		input.CheckCardinality(99);
		REQUIRE(code.TrySelect(input, hits, true) == 33);
		for (idx_t i = 0; i < 33; i++) {
			REQUIRE(hits.get_index(i) == 3 * i);
		}
	}
	if (pages && !ids.empty()) {
		build.Built(*pages);
	}
	for (idx_t i = 0; i < MaxValue<idx_t>(1, ids.size()); i++) {
		auto query = i ? YihuDBQuery(std::getenv("YIHUDB_COVERAGE_ROOT"), ids[i]) : sql;
		if (i) {
			expected = con.Query(query);
			REQUIRE_FALSE(expected->HasError());
		}

		std::atomic<idx_t> rows {0}, fallback {0};
		auto enable = [&] {
			FilterExperiment::Enable(
			    ctx,
			    [&] {
				    return [&](const Expression &expr) -> unique_ptr<FilterKernel> {
					    auto next = FilterBinding::LowerScan(expr);
					    if (!next) {
						    return nullptr;
					    }
					    auto bound = code.Rebind(std::move(*next));
					    if (!bound) {
						    return nullptr;
					    }
					    if (refuse) {
						    bound.reset();
					    }
					    return make_uniq<FixedFilterProbe>(std::move(bound), fallback, &rows);
				    };
			    },
			    true);
		};
		enable();
		auto actual = con.Query(query);
		FilterExperiment::Disable(ctx);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		std::printf("BOUND_SCAN,%llu,%llu\n", (unsigned long long)rows.load(), (unsigned long long)fallback.load());
		if (refuse) {
			REQUIRE(fallback > 0);
			REQUIRE(rows == 0);
		} else {
			REQUIRE(rows > 0);
			REQUIRE(fallback == 0);
		}
		if (!ids.empty()) {
			YihuDBFixedWindow(ids[i]).Measure(con, query, enable, [&] { FilterExperiment::Disable(ctx); });
		}
	}
}
TEST_CASE("Self evolution dictionary scan cache", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto file = TestCreatePath("selfevol_cached_selection.parquet");
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT i, DATE '2000-01-01'+NULLIF((i*71)%4301,0)::INTEGER d, "
	                          "CASE WHEN i%9=0 THEN NULL WHEN i%13=0 THEN 'hit' ELSE 'miss' END s "
	                          "FROM range(260133) r(i)) TO '" +
	                          file + "' (FORMAT PARQUET, ROW_GROUP_SIZE 122880)"));
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW items AS SELECT * FROM read_parquet('" + file + "')"));
	for (string cond : {"d>'2000-02-01' AND d<'2000-02-05'", "d BETWEEN '2000-03-01' AND '2007-01-01'",
	                    "contains(s,'hit')", "contains(s,'i')", "contains(s,'zz')", "s IS NULL"}) {
		auto sql = "SELECT i FROM items WHERE " + cond + " ORDER BY i";
		CheckBoundScan(con, sql, cond != "s IS NULL");
	}
	CheckBoundScan(con, "SELECT i FROM items WHERE contains(s,'hit') ORDER BY i", true, true);
}

TEST_CASE("Self evolution compound scans", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE search AS SELECT i,NULLIF(i%7,0) a,CASE WHEN i%7=0 THEN NULL WHEN i%3=0 THEN '中文' || "
	    "repeat('a',40) || 'urgent' ELSE 'pre' || i::VARCHAR END s, NULLIF(i%97,0)::DOUBLE d FROM range(8195) t(i)"));
	CheckBoundScan(con, "SELECT i FROM search WHERE contains(s,'urgent') ORDER BY i");
	CheckBoundScan(con, "SELECT i FROM search WHERE contains(s,'urgent') ORDER BY i", true, true);
	auto cross = BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL,
	                                               make_uniq<BoundReferenceExpression>(LogicalType::DOUBLE, 0),
	                                               make_uniq<BoundReferenceExpression>(LogicalType::DOUBLE, 1));
	REQUIRE_FALSE(FilterBinding::LowerScan(*cross));
	CheckBoundScan(con, "SELECT i FROM search WHERE contains(s,'中文') AND contains(s,'gent') ORDER BY i");
	CheckBoundScan(con, "SELECT i FROM search WHERE d>5 AND d<=53 ORDER BY i");
	CheckBoundScan(con, "SELECT i FROM search WHERE s='pre1' ORDER BY i");
	CheckBoundScan(con, "SELECT i FROM search WHERE s<>'pre1' ORDER BY i");
	CheckBoundScan(con, "SELECT i FROM search WHERE s>'pre1' AND s<='pre2000' ORDER BY i");
	CheckBoundScan(con, "SELECT i FROM search WHERE s IS NULL ORDER BY i", false);
	CheckBoundScan(con, "SELECT i FROM search WHERE s IS NOT NULL ORDER BY i", false);
	CheckBoundScan(con, "SELECT i FROM search WHERE contains(s,'gent') AND s>'pre3' ORDER BY i");
	// The optimizer only pushes an optional hint for this OR. Exercise the row predicate directly.
	vector<unique_ptr<Expression>> terms;
	for (auto op : {ExpressionType::COMPARE_LESSTHAN, ExpressionType::COMPARE_GREATERTHAN}) {
		terms.push_back(BoundComparisonExpression::Create(
		    op, make_uniq<BoundReferenceExpression>(LogicalType::DOUBLE, 0),
		    make_uniq<BoundConstantExpression>(Value::DOUBLE(op == ExpressionType::COMPARE_LESSTHAN ? 8 : 77))));
	}
	auto either = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR, std::move(terms));
	auto binding = FilterBinding::LowerScan(*either);
	REQUIRE(binding);
	CompiledFilter filter(*binding, true);
	DataChunk input;
	input.Initialize(*con.context, {LogicalType::DOUBLE});
	for (double d : {7., 8., 77., 78.}) {
		input.data[0].Append(Value::DOUBLE(d));
	}
	input.data[0].Append(Value(LogicalType::DOUBLE));
	input.CheckCardinality(5);
	SelectionVector hits(STANDARD_VECTOR_SIZE);
	REQUIRE(filter.TrySelect(input, hits, true).value() == 2);
	REQUIRE(hits.get_index(0) == 0);
	REQUIRE(hits.get_index(1) == 3);
	SelectionVector selected(4);
	selected.set_index(0, 3);
	selected.set_index(1, 4);
	selected.set_index(2, 0);
	selected.set_index(3, 3);
	REQUIRE(filter.TryScan(input.data[0], selected, 4, hits) == 3);
	REQUIRE(hits.get_index(0) == 3);
	REQUIRE(hits.get_index(1) == 0);
	REQUIRE(hits.get_index(2) == 3);
	REQUIRE_FALSE(filter.TryScan(input.data[0], selected, 4, selected));
	selected.set_index(3, 5);
	REQUIRE_FALSE(filter.TryScan(input.data[0], selected, 4, hits));
	CheckBoundScan(con, "SELECT i FROM search WHERE i IS NOT NULL AND a IS NULL ORDER BY i", false);
}
TEST_CASE("Self evolution YihuDB contains scan", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	bool measure = std::getenv("YIHUDB_FIXED_WINDOW");
	for (vector<string> ids : vector<vector<string>> {{"Q212", "Q213"}, {"Q31", "Q259"}, {"Q121"}}) {
		if (!measure) {
			ids.resize(1);
		}
		CheckBoundScan(con, YihuDBQuery(root, ids.front()), true, false, ids);
	}
}
#endif

#ifdef SELFEVOL_TEST_LLVM
TEST_CASE("Self evolution YihuDB string ranges", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	for (auto id : {"Q310", "Q311", "Q490", "Q283"}) {
		CheckBoundScan(con, YihuDBQuery(root, id), false);
	}
}
#endif

#ifdef SELFEVOL_JITLINK_BUDGET
TEST_CASE("Self evolution YihuDB footer preparation", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection first(db), second(db);
	SetupYihuDB(first, root);
	REQUIRE_NO_FAIL(first.Query("SET threads=1"));
	REQUIRE_NO_FAIL(second.Query("SET debug_enable_cbo=false"));
	vector<string> queries;
	for (auto key : {"Q01", "Q752", "Q18", "Q19"}) {
		queries.push_back(YihuDBQuery(root, key));
		REQUIRE_NO_FAIL(first.Query(queries.back()));
	}
	using Clock = std::chrono::steady_clock;
	auto ns = [](Clock::time_point start) {
		return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
	};
	for (idx_t i = 0; i < 4; ++i) {
		bool reuse = (i == 1 || i == 2) != (std::getenv("YIHUDB_REVERSE") != nullptr);
		auto start = Clock::now();
		auto pages = make_shared_ptr<JitPageBudget>(32 << 20);
		auto batch = reuse ? JitPageBudget::BeginBatch(pages) : nullptr;
		int64_t observe = 0, compile = 0, validate = 0, retire = 0;
		idx_t peak = 0;
		for (idx_t j = 0; j < queries.size(); ++j) {
			auto &con = (j % 2) ? second : first;
			auto &ctx = *con.context;
			auto mark = Clock::now();
			auto state = make_shared_ptr<ScanDecode>(ctx, pages, nullptr);
			ScanDecode::Enable(ctx, state);
			auto native = con.Query(queries[j]);
			REQUIRE_FALSE(native->HasError());
			REQUIRE(state->stored == 1);
			REQUIRE(state->hits == 0);
			observe += ns(mark);
			mark = Clock::now();
			state->Install(ByteEquality::Compile(pages));
			compile += ns(mark);
			peak = MaxValue<idx_t>(peak, pages->reserved.load());
			mark = Clock::now();
			auto actual = con.Query(queries[j]);
			REQUIRE_FALSE(actual->HasError());
			REQUIRE(native->Equals(*actual));
			REQUIRE(state->hits > 0);
			validate += ns(mark);
			mark = Clock::now();
			ScanDecode::Disable(ctx);
			state.reset();
			retire += ns(mark);
		}
		batch.reset();
		REQUIRE(pages->reserved == 0);
		REQUIRE(pages->compilations == (reuse ? 1 : 4));
		REQUIRE(pages->image_hits == (reuse ? 3 : 0));
		std::printf("FOOTER_BATCH,%d,%lld,%lld,%lld,%lld,%lld,%llu,%llu,%llu\n", int(reuse), (long long)observe,
		            (long long)compile, (long long)validate, (long long)retire, (long long)ns(start),
		            (unsigned long long)peak, (unsigned long long)pages->worker_cpu_ns.load(),
		            (unsigned long long)pages->last_worker_rss.load());
	}
}

#endif

TEST_CASE("Self evolution YihuDB adaptive pages", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	auto ids = std::getenv("YIHUDB_ADAPTIVE");
	if (!root || !ids) {
		return;
	}
	auto keys = StringUtil::Split(ids, ',');
	REQUIRE(keys.size() == 3);
	DuckDB db(nullptr);
	Connection con(db), reference(db), peer(db);
	REQUIRE_NO_FAIL(peer.Query("SET debug_enable_cbo=false"));
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(reference.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	using Clock = std::chrono::steady_clock;
	auto ns = [](Clock::time_point begin) {
		return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count();
	};
	auto fixed = std::getenv("YIHUDB_FIXED_WORD") != nullptr;
	auto reverse = std::getenv("YIHUDB_REVERSE") != nullptr;
	auto kind = fixed ? ScanDecode::Stream::FIXED_WORD : ScanDecode::Stream::VARIABLE_WORD;
	vector<string> queries;
	for (auto &key : keys) {
		auto sql = YihuDBQuery(root, key);
		REQUIRE(std::find(queries.begin(), queries.end(), sql) == queries.end());
		queries.push_back(sql);
		REQUIRE_NO_FAIL(reference.Query(sql));
	}
	auto begin = Clock::now();
	auto budget = make_shared_ptr<JitPageBudget>(8 << 20);
	auto state = ScanDecode::Start(*con.context, budget, kind);
	auto prep = ns(begin);
	REQUIRE_THROWS(ScanDecode::Enable(*reference.context, state));
	REQUIRE_FALSE(ScanDecode::Get(*reference.context));
	auto pair = [&](idx_t i, idx_t j) {
		auto before = state->matched_bytes.load();
		auto sql = i == 3 ? "SELECT count(*) FROM range(4096)" : queries[i];
		unique_ptr<QueryResult> result[2];
		int64_t cost[2];
		bool swap = reverse ^ (j % 2 != 0);
		for (idx_t pos = 0; pos < 2; ++pos) {
			auto arm = pos ^ swap;
			auto start = Clock::now();
			result[arm] = (arm ? (i ? peer : con) : reference).Query(sql);
			cost[arm] = ns(start);
			REQUIRE_FALSE(result[arm]->HasError());
		}
		REQUIRE(result[0]->Equals(*result[1]));
		auto bytes = state->matched_bytes.load() - before;
		std::printf("ADAPT,%s,%d,%lld,%lld,%llu,%llu,%llu,%llu\n", i == 3 ? "control" : keys[i].c_str(), int(swap),
		            (long long)cost[0], (long long)cost[1], (unsigned long long)bytes,
		            (unsigned long long)state->version.load(), (unsigned long long)state->samples.load(),
		            (unsigned long long)budget->reserved.load());
		std::fflush(stdout);
		REQUIRE((bytes > 0) == (i == 1 || i == 2));
		return cost[0] - cost[1];
	};
	auto observation = MaxValue<int64_t>(0, -pair(0, 0));
	REQUIRE(state->version == 1);
	begin = Clock::now();
	REQUIRE_THROWS(state->Transfer(*peer.context));
	ScanDecode::Disable(*con.context);
	state->Transfer(*peer.context);
	ScanDecode::Enable(*peer.context, state);
	prep += ns(begin);
	int64_t gross = 0, control = 0;
	for (idx_t i = 1; i <= 2; i++) {
		for (idx_t j = 0; j < 2; j++) {
			gross += pair(i, j);
		}
	}
	REQUIRE(state->retired == 0);
	for (idx_t j = 0; j < 2; j++) {
		control += pair(3, j);
	}
	REQUIRE(state->retired == 1);
	REQUIRE(state->version == 1);
	auto reserved = budget->reserved.load();
	begin = Clock::now();
	ScanDecode::Disable(*peer.context);
	state.reset();
	auto release = ns(begin);
	REQUIRE(budget->reserved == 0);
	REQUIRE_FALSE(ScanDecode::Get(*peer.context));
	std::printf("ADAPT_NET,%lld,%lld,%lld,%lld,%lld,%lld,%llu\n", (long long)observation, (long long)prep,
	            (long long)release, (long long)gross, (long long)(gross - observation - prep - release),
	            (long long)control, (unsigned long long)reserved);
}

TEST_CASE("Self evolution bounded page maintenance", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection a(db), b(db);
	using Stream = ScanDecode::Stream;
	auto pages = make_shared_ptr<JitPageBudget>(2 * sizeof(ScanDecode));
	auto left = ScanDecode::Start(*a.context, pages, Stream::FIXED_WORD);
	auto right = ScanDecode::Start(*b.context, pages, Stream::VARIABLE_WORD);
	REQUIRE(pages->reserved == pages->limit);
	REQUIRE_THROWS(ScanDecode::Start(*b.context, pages, Stream::FIXED_WORD));
	REQUIRE_THROWS(ScanDecode::Start(*a.context, pages, Stream::MANUAL));
	vector<uint8_t> compressed(1024, 0), result(65536, 0);
	auto unexpected = [](array_ptr<const uint8_t>, array_ptr<uint8_t>) -> bool {
		throw InternalException("Unexpected native call with exhausted page budget");
	};
	REQUIRE_FALSE(
	    left->AdaptivePage({compressed.data(), compressed.size()}, {result.data(), result.size()}, unexpected));
	REQUIRE(left->samples == 0);
	REQUIRE(right->samples == 0);
	REQUIRE(pages->reserved == pages->limit);
	ScanDecode::Disable(*a.context);
	left.reset();
	REQUIRE(pages->reserved == sizeof(ScanDecode));
	ScanDecode::Disable(*b.context);
	right.reset();
	REQUIRE(pages->reserved == 0);
}

TEST_CASE("Self evolution YihuDB page drift", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db), base(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(base.Query("SET debug_enable_cbo=false"));
	auto budget = make_shared_ptr<JitPageBudget>(8 << 20);
	auto state = ScanDecode::Start(*con.context, budget, ScanDecode::Stream::FIXED_WORD);
	auto query = [&](const string &sql) {
		auto hits = state->hits.load();
		auto expected = base.Query(sql);
		auto actual = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		return state->hits.load() - hits;
	};
	auto train = YihuDBQuery(root, "Q540");
	for (idx_t i = 1; i <= 2; i++) {
		REQUIRE(query(train) == 0);
		REQUIRE(state->version == i);
		REQUIRE(query(YihuDBQuery(root, "Q539")) > 0);
		REQUIRE(query("SELECT count(*) FROM test.orders WHERE id<0") == 0);
		REQUIRE(state->retired == i - 1);
		REQUIRE(query("SELECT count(*) FROM test.city") == 0);
		REQUIRE(state->retired == i);
		REQUIRE(budget->reserved == sizeof(ScanDecode));
	}
	ScanDecode::Disable(*con.context);
	state.reset();
	REQUIRE(budget->reserved == 0);
}

TEST_CASE("Self evolution sparse dictionary positions", "[.][selfevol]") {
	SparseSelection sparse;
	sparse.keys = {0, 37, 29, 37};
	SelectionVector ids(STANDARD_VECTOR_SIZE), hits(STANDARD_VECTOR_SIZE);
	for (idx_t j = 0; j < STANDARD_VECTOR_SIZE; j++) {
		ids.set_index(j, (j * 23) % 47);
	}
	for (idx_t n : {idx_t(0), idx_t(1), idx_t(15), idx_t(16), idx_t(17), idx_t(63), idx_t(2047), idx_t(2048)}) {
		auto count = sparse.Select(ids, hits, n);
		idx_t expected = 0;
		for (idx_t j = 0; j < n; j++) {
			auto v = ids.get_index(j);
			if (v == 0 || v == 37 || v == 29) {
				REQUIRE(hits.get_index(expected++) == j);
			}
		}
		REQUIRE(count == expected);
	}
	REQUIRE_THROWS(sparse.Select(ids, hits, STANDARD_VECTOR_SIZE + 1));
}
