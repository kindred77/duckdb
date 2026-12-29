#include "duckdb/optimizer/cbo/engine/physical_search_session.hpp"
#include "cbo_plan_fixture.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "catch.hpp"
#include "test_helpers.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/logical_plan_verifier.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/optimizer/projection_pullup.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/optimizer/filter_pullup.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/optimizer/multi_stage_aggregate_rewriter.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"

using namespace duckdb;

namespace {
unique_ptr<LogicalOperator> FragmentConstants(idx_t table, bool swapped = false) {
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(swapped ? 9 : 7)));
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(swapped ? 7 : 9)));
	auto result = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
	result->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	result->ResolveOperatorTypes();
	return std::move(result);
}

MemoPattern FragmentProjectionPattern() {
	return MemoPattern::CreateOperatorPattern(
	    LogicalOperatorType::LOGICAL_PROJECTION,
	    {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_DUMMY_SCAN)});
}

vector<MemoBinding> FragmentBindings(const Memo &memo, GroupId group, SearchBudget &budget,
                                     const MemoPattern &pattern) {
	vector<MemoBinding> bindings;
	REQUIRE(NativeRuleAdapter::EnumerateBindings(memo, group, pattern, budget, [&](const MemoBinding &binding) {
		        bindings.push_back(binding);
		        return true;
	        }) == MemoMatchResult::COMPLETED);
	return bindings;
}

string FragmentBindingTrace(LogicalOperator &op) {
	string trace = op.GetName() + " outputs:";
	for (auto binding : op.GetColumnBindings()) {
		trace += " " + binding.ToString();
	}
	for (auto &expression : op.expressions) {
		if (expression->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
			trace += " ref:" + expression->Cast<BoundColumnRefExpression>().Binding().ToString();
		}
	}
	trace += "\n";
	for (auto &child : op.children) {
		trace += FragmentBindingTrace(*child);
	}
	return trace;
}

void CheckUnaryCopy(const Memo &memo, const MemoBinding &binding, SearchBudget &budget, Binder &binder,
                    NativeRuleFragment &fragment, idx_t copy_work) {
	const auto before = budget.GetConsumedWork();
	NativeRuleFragment::CopyProgress progress;
	for (idx_t i = 0; i < copy_work; i++) {
		SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		auto resumed = NativeRuleFragment::ResumeBindingCopy(memo, binding, budget, binder, progress);
		REQUIRE(budget.GetConsumedWork() == before + i + 1);
		if (i + 1 == copy_work) {
			REQUIRE(resumed);
			CHECK(resumed->GetOutputBindings() == fragment.GetOutputBindings());
			CHECK(resumed->GetOutputMapping() == fragment.GetOutputMapping());
			CHECK(FragmentBindingTrace(*resumed->GetPlan()) == FragmentBindingTrace(*fragment.GetPlan()));
			optional_ptr<LogicalOperator> direct = *fragment.GetPlan();
			optional_ptr<LogicalOperator> sliced = *resumed->GetPlan();
			for (;;) {
				CHECK(direct->types == sliced->types);
				CHECK(Expression::ListEquals(direct->expressions, sliced->expressions));
				REQUIRE(direct->children.size() == sliced->children.size());
				if (direct->children.empty()) {
					break;
				}
				direct = *direct->children.at(0);
				sliced = *sliced->children.at(0);
			}
		} else {
			REQUIRE_FALSE(resumed);
			REQUIRE(scope.IsSearchStopped());
		}
	}
}

} // namespace

TEST_CASE("CBO recursive CTE extraction preserves working and recurring table identities",
          "[cbo][cbo_fragments][cbo_recursive_cte]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET max_execution_time=10000"));
	const vector<string> queries {
	    "WITH RECURSIVE t(k) AS (SELECT 1 UNION ALL SELECT k+1 FROM t WHERE k<4) SELECT k AS col0 FROM t ORDER BY k",
	    "WITH RECURSIVE t(k) AS (SELECT 1 UNION SELECT k FROM t) SELECT k AS col0 FROM t",
	    "WITH RECURSIVE t(k,s) USING KEY (k, sum(s)) AS (SELECT 0,1::BIGINT UNION "
	    "SELECT n.k,1::BIGINT FROM t n JOIN recurring.t r USING(k) WHERE r.s<4) SELECT k AS col0,s AS col1 FROM t",
	    "WITH RECURSIVE t(k,s) USING KEY (k, sum(s)) AS (SELECT 0,1::BIGINT UNION ALL "
	    "SELECT n.k,1::BIGINT FROM t n JOIN recurring.t r USING(k) WHERE r.s<4) SELECT k AS col0,s AS col1 FROM t"};
	for (auto &sql : queries) {
		CAPTURE(sql);
		auto expected = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		auto representative = memo.CopyRepresentativePlan(root);
		SearchBudget budget(*con.context, 0);
		auto selected = NativeRuleFragment::ExtractLogicalPlan(memo, root, {}, budget, *planner.binder);
		auto find_owner = [](LogicalOperator &plan) -> LogicalRecursiveCTE & {
			reference<LogicalOperator> node(plan);
			while (node.get().type != LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
				REQUIRE((node.get().children.size() == 1 ||
				         node.get().type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE));
				node = *node.get().children[0];
			}
			return node.get().Cast<LogicalRecursiveCTE>();
		};
		auto &original = find_owner(*representative);
		auto &cte = find_owner(*selected);
		CHECK(cte.table_index != original.table_index);
		CHECK(cte.union_all == original.union_all);
		CHECK(cte.internal_types == original.internal_types);
		CHECK(cte.types == original.types);
		CHECK(cte.ref_recurring == original.ref_recurring);
		idx_t working = 0;
		idx_t recurring = 0;
		vector<reference<LogicalOperator>> pending {*cte.children[1]};
		while (!pending.empty()) {
			auto &node = pending.back().get();
			pending.pop_back();
			if (node.type == LogicalOperatorType::LOGICAL_CTE_REF) {
				auto &ref = node.Cast<LogicalCTERef>();
				CHECK(ref.cte_index == cte.table_index);
				CHECK(ref.table_index != cte.table_index);
				if (ref.is_recurring) {
					recurring++;
					CHECK(ref.chunk_types == cte.types);
				} else {
					working++;
					CHECK(ref.chunk_types == (cte.union_all ? cte.internal_types : cte.types));
				}
			}
			for (auto &child : node.children) {
				pending.emplace_back(*child);
			}
		}
		CHECK(working == 1);
		CHECK(recurring == (cte.ref_recurring ? 1 : 0));
		if (cte.ref_recurring) {
			REQUIRE(cte.key_targets.size() == 1);
			CHECK(cte.key_targets[0]->Cast<BoundColumnRefExpression>().Binding().table_index == cte.table_index);
			CHECK(cte.internal_types[1] == LogicalType::BIGINT);
			CHECK(cte.types[1] == LogicalType::HUGEINT);
		}
		CHECK(budget.GetConsumedWork() == 0);
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(selected)));
		REQUIRE_NO_FAIL(*result);
		CHECK(result->Equals(*expected));
		con.Rollback();
	}
}

TEST_CASE("CBO rejects malformed recursive scopes before inserting Memo groups",
          "[cbo][cbo_fragments][cbo_recursive_cte]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("WITH RECURSIVE t(k) AS (SELECT 1 UNION ALL SELECT k+1 FROM t WHERE k<4) SELECT k FROM t");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto &cte = planner.plan->children.at(0)->Cast<LogicalRecursiveCTE>();
	auto &ref = cte.children[1]->children.at(0)->children.at(0)->Cast<LogicalCTERef>();
	SECTION("self reference in seed") {
		std::swap(cte.children[0], cte.children[1]);
	}
	SECTION("foreign correlation tuple") {
		ref.correlated_columns = 1;
	}
	SECTION("wrong working type") {
		ref.chunk_types[0] = LogicalType::VARCHAR;
	}
	SECTION("undeclared recurring reference") {
		ref.is_recurring = true;
	}
	SECTION("missing producer") {
		ref.cte_index = planner.binder->GenerateTableIndex();
	}
	Memo memo;
	auto version = memo.GetVersion();
	REQUIRE_THROWS_MATCHES(memo.InsertLogicalPlan(std::move(planner.plan)), std::exception,
	                       ExceptionMatches(ExceptionType::NOT_IMPLEMENTED, Catch::Contains("CTE")));
	CHECK(memo.GetVersion() == version);
	con.Rollback();
}

TEST_CASE("CBO owned fragments copy only explicit bindings and reuse leaf groups", "[cbo][cbo_fragments]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(FragmentConstants(1));
	SearchBudget budget(*con.context, 1000);
	auto bindings = FragmentBindings(memo, root, budget, FragmentProjectionPattern());
	REQUIRE(bindings.size() == 1);
	auto fragment = NativeRuleFragment::CopyBinding(memo, bindings[0], budget, *binder);
	REQUIRE(fragment);
	fragment->GetPlan()->Cast<LogicalProjection>().expressions[0] =
	    make_uniq<BoundConstantExpression>(Value::INTEGER(99));
	REQUIRE(memo.GetOperatorSnapshot(bindings[0].expression)
	            .GetOperator()
	            .expressions[0]
	            ->Cast<BoundConstantExpression>()
	            .GetValue() == Value::INTEGER(7));
	fragment->GetPlan()->Cast<LogicalProjection>().expressions[0] =
	    make_uniq<BoundConstantExpression>(Value::INTEGER(7));
	auto plan = fragment->CreateCandidatePlan();
	REQUIRE(plan);
	REQUIRE(plan->GetExpressionCount() == 1);
	NativeCandidateSink sink(memo, budget);
	REQUIRE(sink.InsertPlanCandidate(RuleId(0), bindings[0].expression, root, std::move(*plan)));
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
	REQUIRE(memo.GetGroupCount() == 2);
	REQUIRE(memo.GetOperatorSnapshot(bindings[0].expression)
	            .GetOperator()
	            .expressions[0]
	            ->Cast<BoundConstantExpression>()
	            .GetValue() == Value::INTEGER(7));
}

TEST_CASE("Unary capture retains the fragment until the last boundary lookup is paid",
          "[cbo][cbo_fragments][cbo_stats_capture]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(FragmentConstants(1));
	SearchBudget budget(*con.context, 1000);
	auto bindings = FragmentBindings(memo, root, budget, FragmentProjectionPattern());
	REQUIRE(bindings.size() == 1);
	auto fragment = NativeRuleFragment::CopyBinding(memo, bindings[0], budget, *binder);
	REQUIRE(fragment);
	const auto before = budget.GetConsumedWork();
	const auto version = memo.GetVersion();
	for (idx_t step = 1; step <= 4; step++) {
		SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		auto candidate = fragment->ResumeCandidateCapture();
		REQUIRE(budget.GetConsumedWork() == before + step);
		REQUIRE(memo.GetVersion() == version);
		if (step < 4) {
			REQUIRE_FALSE(candidate);
			REQUIRE(scope.IsSearchStopped());
			REQUIRE(fragment->GetPlan());
			REQUIRE(fragment->GetInputGroup(*fragment->GetPlan()->children.at(0)) == bindings[0].children[0].group);
		} else {
			REQUIRE(candidate);
			CHECK(candidate->GetExpressionCount() == 1);
			CHECK_FALSE(scope.IsSearchStopped());
		}
	}
}

TEST_CASE("CBO fragment layout copying avoids reconstructing unchanged output coordinates",
          "[cbo][cbo_fragments][cbo_fragment_identity_layout]") {
	const bool opaque = GENERATE(false, true);
	CAPTURE(opaque);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	const idx_t width = 64;
	vector<unique_ptr<Expression>> values;
	for (idx_t i = 0; i < width; i++) {
		values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(i)));
	}
	auto input = make_uniq<LogicalProjection>(TableIndex(2), std::move(values));
	input->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	vector<unique_ptr<Expression>> expressions;
	for (idx_t i = 0; i < width; i++) {
		expressions.push_back(make_uniq<BoundColumnRefExpression>(
		    LogicalType::INTEGER, ColumnBinding(TableIndex(2), ProjectionIndex((i * 7) % (width / 2)))));
	}
	auto plan = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
	plan->children.push_back(std::move(input));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	SearchBudget budget(*con.context, 100000);
	auto child_pattern = opaque ? MemoPattern::CreateGroupPattern() : FragmentProjectionPattern();
	auto pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION, {child_pattern});
	auto bindings = FragmentBindings(memo, root, budget, pattern);
	REQUIRE(bindings.size() == 1);
	auto copy = [&]() {
		const auto layout_work = opaque ? 2 * width + 2 : width + 7;
		SearchBudget::WorkScope scope(budget, layout_work);
		try {
			return NativeRuleFragment::CopyBinding(memo, bindings[0], budget, *binder);
		} catch (const SearchBudget::WorkLimitReached &stop) {
			if (!scope.OwnsLimit(stop)) {
				throw;
			}
			return optional<NativeRuleFragment>();
		}
	};
	const auto before = budget.GetConsumedWork();
	auto fragment = copy();
	REQUIRE(fragment);
	CheckUnaryCopy(memo, bindings[0], budget, *binder, *fragment, budget.GetConsumedWork() - before);
	const auto actual = fragment->GetPlan()->GetColumnBindings();
	const auto child = fragment->GetPlan()->children[0]->GetColumnBindings();
	REQUIRE(actual.size() == width);
	REQUIRE(child.size() == width);
	for (idx_t i = 0; i < width; i++) {
		CHECK(fragment->GetOutputMapping()[i] == i);
		CHECK(fragment->GetOutputBindings()[i] == actual[i]);
		CHECK(fragment->GetPlan()->expressions[i]->Cast<BoundColumnRefExpression>().Binding() ==
		      child[(i * 7) % (width / 2)]);
	}
	auto candidate = fragment->CreateCandidatePlan();
	REQUIRE(candidate);
	NativeCandidateSink sink(memo, budget);
	REQUIRE(sink.InsertPlanCandidate(RuleId(0), bindings[0].expression, root, std::move(*candidate)));
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto result = con.Query(make_uniq<LogicalPlanStatement>(memo.ExtractLogicalPlan(root, *binder, budget)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->ColumnCount() == width);
		REQUIRE(result->Collection().Count() == 1);
		for (idx_t i = 0; i < width; i++) {
			CHECK(result->Collection().GetValue(i, 0) == Value::INTEGER((i * 7) % (width / 2)));
		}
	}
}

TEST_CASE("CBO owned fragments preserve aliases and permuted output coordinates", "[cbo][cbo_fragments]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Memo memo;
	auto left = memo.InsertLogicalPlan(FragmentConstants(1));
	auto right = memo.InsertLogicalPlan(FragmentConstants(2, true));
	memo.MergeGroups(left, right, {1, 0});
	REQUIRE(memo.GetGroupSlotMapping(right, left) == vector<idx_t> {1, 0});
	auto predicate = BoundComparisonExpression::Create(
	    ExpressionType::COMPARE_EQUAL,
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(2), ProjectionIndex(0))),
	    make_uniq<BoundConstantExpression>(Value::INTEGER(9)));
	auto filter = make_uniq<LogicalFilter>(std::move(predicate));
	filter->children.push_back(FragmentConstants(2, true));
	filter->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(filter));
	SearchBudget budget(*con.context, 10000);
	auto bindings = FragmentBindings(
	    memo, root, budget,
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {FragmentProjectionPattern()}));
	REQUIRE(bindings.size() == 2);
	idx_t unchanged_filters = 0;
	idx_t rebound_filters = 0;
	for (auto &binding : bindings) {
		auto observe = [&](const MemoBinding &input, const LogicalOperator &copy, bool unchanged_inputs) {
			if (copy.type != LogicalOperatorType::LOGICAL_FILTER) {
				return;
			}
			const auto &source = memo.GetOperatorSnapshot(input.expression).GetOperator();
			CHECK(Expression::ListEquals(source.expressions, copy.expressions) == unchanged_inputs);
			if (unchanged_inputs) {
				unchanged_filters++;
			} else {
				rebound_filters++;
			}
		};
		const auto before = budget.GetConsumedWork();
		auto fragment = NativeRuleFragment::CopyBinding(memo, binding, budget, *binder, 64, 64, false, false, observe);
		REQUIRE(fragment);
		CheckUnaryCopy(memo, binding, budget, *binder, *fragment, budget.GetConsumedWork() - before);
		INFO(FragmentBindingTrace(*fragment->GetPlan()));
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(fragment->GetPlan())));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(result, 0, {9}));
		REQUIRE(CHECK_COLUMN(result, 1, {7}));
	}
	CHECK(unchanged_filters == 1);
	CHECK(rebound_filters == 1);
}

TEST_CASE("CBO resumable join copies isolate child aliases and retain cumulative node limits",
          "[cbo][cbo_fragments][cbo_join_copy_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Memo memo;
	auto join = make_uniq<LogicalComparisonJoin>(JoinType::INNER);
	join->children.push_back(FragmentConstants(1));
	join->children.push_back(FragmentConstants(2));
	auto key = [](idx_t table) {
		return make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER,
		                                           ColumnBinding(TableIndex(table), ProjectionIndex(0)));
	};
	join->conditions.emplace_back(key(1), key(2), ExpressionType::COMPARE_EQUAL);
	join->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(join));
	auto inputs = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root));
	for (idx_t i = 0; i < inputs.size(); i++) {
		memo.MergeGroups(inputs[i], memo.InsertLogicalPlan(FragmentConstants(3 + i, true)), {1, 0});
	}
	SearchBudget budget(*con.context, 10000);
	auto pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_COMPARISON_JOIN,
	                                                  {FragmentProjectionPattern(), FragmentProjectionPattern()});
	auto bindings = FragmentBindings(memo, root, budget, pattern);
	REQUIRE(bindings.size() == 4);
	for (auto &binding : bindings) {
		auto start = budget.GetConsumedWork();
		auto direct = NativeRuleFragment::CopyBinding(memo, binding, budget, *binder);
		REQUIRE(direct);
		auto work = budget.GetConsumedWork() - start;
		NativeRuleFragment::CopyProgress progress;
		unique_ptr<NativeRuleFragment> result;
		for (idx_t i = 0; i < work; i++) {
			SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			result = NativeRuleFragment::ResumeBindingCopy(memo, binding, budget, *binder, progress);
			REQUIRE(bool(result) == (i + 1 == work));
		}
		REQUIRE(result);
		CHECK(result->GetOutputBindings() == direct->GetOutputBindings());
		CHECK(result->GetOutputMapping() == direct->GetOutputMapping());
		auto &expected = direct->GetPlan()->Cast<LogicalComparisonJoin>();
		auto &actual = result->GetPlan()->Cast<LogicalComparisonJoin>();
		CHECK(actual.left_projection_map == expected.left_projection_map);
		CHECK(actual.right_projection_map == expected.right_projection_map);
		CHECK(actual.conditions[0].GetLHS().Equals(expected.conditions[0].GetLHS()));
		CHECK(actual.conditions[0].GetRHS().Equals(expected.conditions[0].GetRHS()));
	}
	NativeRuleFragment::CopyProgress paused;
	{
		SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE_FALSE(NativeRuleFragment::ResumeBindingCopy(memo, bindings[0], budget, *binder, paused, false, 64, 64));
	}
	auto resume = [&](idx_t nodes, idx_t depth) {
		return NativeRuleFragment::ResumeBindingCopy(memo, bindings[0], budget, *binder, paused, false, nodes, depth);
	};
	REQUIRE_THROWS_WITH(resume(1, 64), Catch::Contains("changed search context"));
	REQUIRE_THROWS_WITH(resume(64, 1), Catch::Contains("changed search context"));
	REQUIRE(resume(64, 64));

	NativeRuleFragment::CopyProgress limited;
	auto copy = [&]() {
		for (idx_t i = 0; i < 100; i++) {
			SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			if (NativeRuleFragment::ResumeBindingCopy(memo, bindings[0], budget, *binder, limited, false, 4)) {
				break;
			}
		}
	};
	REQUIRE_THROWS_WITH(copy(), Catch::Contains("node limit"));
}

TEST_CASE("Projection pullup preserves implicit root output permutations", "[cbo][cbo_root_layout]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	binder->GenerateTableIndex();
	auto projection = FragmentConstants(binder->GenerateTableIndex().index);
	auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	filter->projection_map = {ProjectionIndex(1), ProjectionIndex(0)};
	vector<int32_t> expected {9, 7};
	SECTION("permuted outputs") {
	}
	SECTION("repeated output") {
		filter->projection_map.push_back(ProjectionIndex(1));
		expected.push_back(9);
	}
	filter->children.push_back(std::move(projection));
	unique_ptr<LogicalOperator> logical = std::move(filter);
	Optimizer optimizer(*binder, *con.context);
	ProjectionPullup::Optimize(optimizer, logical);
	logical->ResolveOperatorTypes();
	INFO(FragmentBindingTrace(*logical));
	REQUIRE(logical->GetColumnBindings().size() == expected.size());
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(logical)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->RowCount() == 1);
	REQUIRE(result->ColumnCount() == expected.size());
	for (idx_t col = 0; col < expected.size(); col++) {
		REQUIRE(result->Collection().GetValue(col, 0) == Value::INTEGER(expected[col]));
	}
}

TEST_CASE("CBO owned fragment limits and opaque groups cannot trigger whole-plan extraction", "[cbo][cbo_fragments]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(FragmentConstants(1));
	SearchBudget matching(*con.context, 1000);
	auto bindings = FragmentBindings(memo, root, matching, FragmentProjectionPattern());
	SearchBudget empty(*con.context, 0);
	REQUIRE_FALSE(NativeRuleFragment::CopyBinding(memo, bindings[0], empty, *binder));
	REQUIRE_THROWS_WITH(NativeRuleFragment::CopyBinding(memo, bindings[0], matching, *binder, 1),
	                    Catch::Contains("fragment node limit"));
	auto opaque = FragmentBindings(memo, root, matching, MemoPattern::CreateGroupPattern());
	REQUIRE_THROWS_WITH(NativeRuleFragment::CopyBinding(memo, opaque[0], matching, *binder),
	                    Catch::Contains("opaque group"));
}

TEST_CASE("CBO owned fragments retain opaque child groups without materializing them", "[cbo][cbo_fragments]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Memo memo;
	auto plan = FragmentConstants(2);
	plan->children[0] = FragmentConstants(1);
	auto root = memo.InsertLogicalPlan(std::move(plan));
	SearchBudget budget(*con.context, 1000);
	auto pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                  {MemoPattern::CreateGroupPattern()});
	auto bindings = FragmentBindings(memo, root, budget, pattern);
	REQUIRE(bindings.size() == 1);
	auto fragment = NativeRuleFragment::CopyBinding(memo, bindings[0], budget, *binder, 2);
	REQUIRE(fragment);
	REQUIRE(fragment->GetPlan()->children[0]->children.empty());
	REQUIRE(fragment->GetPlan()->children[0]->types ==
	        vector<LogicalType>({LogicalType::INTEGER, LogicalType::INTEGER}));
	auto candidate = fragment->CreateCandidatePlan();
	REQUIRE(candidate);
	REQUIRE(candidate->GetExpressionCount() == 1);
	NativeCandidateSink sink(memo, budget);
	REQUIRE(sink.InsertPlanCandidate(RuleId(0), bindings[0].expression, root, std::move(*candidate)));
	REQUIRE(memo.GetGroupCount() == 3);
}

TEST_CASE("CBO opaque fragment layouts preserve permuted group aliases", "[cbo][cbo_fragments]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	auto mixed = [](idx_t table, bool swapped) {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundConstantExpression>(swapped ? Value("x") : Value::INTEGER(7)));
		expressions.push_back(make_uniq<BoundConstantExpression>(swapped ? Value::INTEGER(7) : Value("x")));
		auto result = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
		result->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		return result;
	};
	Memo memo;
	auto first = memo.InsertLogicalPlan(mixed(1, false));
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(TableIndex(3), ProjectionIndex(0))));
	expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(3), ProjectionIndex(1))));
	auto projection = make_uniq<LogicalProjection>(TableIndex(2), std::move(expressions));
	projection->children.push_back(mixed(3, true));
	auto root = memo.InsertLogicalPlan(std::move(projection));
	auto source = memo.GetRepresentativeExpressionId(root);
	auto alias = memo.GetChildGroups(source)[0];
	memo.MergeGroups(first, alias, {1, 0});
	SearchBudget budget(*con.context, 10000);
	auto pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                  {MemoPattern::CreateGroupPattern()});
	auto bindings = FragmentBindings(memo, root, budget, pattern);
	const auto before = budget.GetConsumedWork();
	auto fragment = NativeRuleFragment::CopyBinding(memo, bindings[0], budget, *binder, 2);
	REQUIRE(fragment);
	CheckUnaryCopy(memo, bindings[0], budget, *binder, *fragment, budget.GetConsumedWork() - before);
	REQUIRE(fragment->GetPlan()->children[0]->types ==
	        vector<LogicalType>({LogicalType::VARCHAR, LogicalType::INTEGER}));
	auto candidate = fragment->CreateCandidatePlan();
	REQUIRE(candidate);
	NativeCandidateSink sink(memo, budget);
	REQUIRE(sink.InsertPlanCandidate(RuleId(0), source, root, std::move(*candidate)));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(memo.ExtractLogicalPlan(root, *binder, budget)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {"x"}));
	REQUIRE(CHECK_COLUMN(result, 1, {7}));
}

TEST_CASE("CBO resumed scan fragments distinguish changed and unchanged join inputs",
          "[cbo][cbo_fragments][cbo_multi_capture]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE fragment_pair(k INTEGER); INSERT INTO fragment_pair VALUES (1),(2),(3)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT a.k FROM fragment_pair a JOIN fragment_pair b ON a.k=b.k WHERE a.k>=2");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 10000);
	auto bindings = FragmentBindings(memo, root, budget, MemoPattern::CreateFilterRegionPattern());
	REQUIRE(bindings.size() == 1);
	auto &binding = bindings.front();
	idx_t expected_work = 0;
	for (bool sliced : {false, true}) {
		NativeRuleFragment::CopyProgress progress;
		unique_ptr<NativeRuleFragment> fragment;
		vector<GroupExpressionId> observed;
		auto observe = [&](const MemoBinding &input, const LogicalOperator &copy, bool) {
			CHECK(memo.GetOperatorSnapshot(input.expression).GetOperator().type == copy.type);
			observed.push_back(input.expression);
		};
		for (idx_t i = 0; i < 256 && !fragment; i++) {
			SearchBudget::WorkScope scope(budget, sliced ? 1 : 1000, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			fragment = NativeRuleFragment::ResumeBindingCopy(memo, binding, budget, *planner.binder, progress, false,
			                                                 64, 64, true, observe);
		}
		REQUIRE(observed.size() == 5);
		REQUIRE(observed.back() == binding.expression);
		REQUIRE(fragment);
		auto &join = *fragment->GetPlan()->children.at(0)->children.at(0);
		REQUIRE(join.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
		auto &left = join.children[0]->Cast<LogicalGet>();
		left.table_filters.PushFilter(
		    ProjectionIndex(0),
		    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::INTEGER(2)));
		auto before = budget.GetConsumedWork();
		optional<NativeCandidatePlan> candidate;
		if (!sliced) {
			candidate = fragment->CreateCandidatePlan();
			expected_work = budget.GetConsumedWork() - before;
		} else {
			for (idx_t i = 0; i < expected_work && !candidate; i++) {
				SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				candidate = fragment->ResumeCandidateCapture();
				REQUIRE((candidate || scope.IsSearchStopped()));
			}
			CHECK(budget.GetConsumedWork() - before == expected_work);
		}
		REQUIRE(candidate);
		CHECK(candidate->GetExpressionCount() == 4);
		if (sliced) {
			auto inserted = memo.InsertEquivalentPlan(root, std::move(*candidate));
			REQUIRE(inserted);
			auto plan = memo.ExtractLogicalPlan(inserted->expression, *planner.binder, budget);
			REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
			auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().Count() == 2);
			auto first = result->Collection().GetValue(0, 0).GetValue<int32_t>();
			auto second = result->Collection().GetValue(0, 1).GetValue<int32_t>();
			CHECK(((first == 2 && second == 3) || (first == 3 && second == 2)));
		}
	}
	con.Rollback();
}

TEST_CASE("CBO fragment capture finds each boundary within linear work",
          "[cbo][cbo_fragments][cbo_fragment_boundary_work]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	const idx_t width = 16;
	vector<unique_ptr<LogicalOperator>> children;
	vector<MemoPattern> patterns;
	for (idx_t i = 0; i < width; i++) {
		children.push_back(FragmentConstants(i + 1));
		patterns.push_back(MemoPattern::CreateGroupPattern());
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalSetOperation>(TableIndex(width + 1), 2, std::move(children),
	                                                                  LogicalOperatorType::LOGICAL_UNION, true));
	SearchBudget budget(*con.context, 100000);
	auto pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_UNION, std::move(patterns));
	auto bindings = FragmentBindings(memo, root, budget, pattern);
	REQUIRE(bindings.size() == 1);
	NativeRuleFragment::CopyProgress progress;
	unique_ptr<NativeRuleFragment> resumed;
	for (idx_t i = 0; i < 512 && !resumed; i++) {
		SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		resumed = NativeRuleFragment::ResumeBindingCopy(memo, bindings[0], budget, *binder, progress);
	}
	REQUIRE(resumed);
	auto fragment = NativeRuleFragment::CopyBinding(memo, bindings[0], budget, *binder);
	REQUIRE(fragment);
	CHECK(FragmentBindingTrace(*resumed->GetPlan()) == FragmentBindingTrace(*fragment->GetPlan()));
	for (idx_t i = 0; i < width; i++) {
		CHECK(fragment->GetInputGroup(*fragment->GetPlan()->children[i]) == bindings[0].children[i].group);
	}
	optional<NativeCandidatePlan> candidate;
	{
		SearchBudget::WorkScope scope(budget, 2 * (width + 1), SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		candidate = fragment->CreateCandidatePlan();
	}
	REQUIRE(candidate);
	CHECK(candidate->GetExpressionCount() == 1);
	NativeCandidateSink sink(memo, budget);
	REQUIRE(sink.InsertPlanCandidate(RuleId(0), bindings[0].expression, root, std::move(*candidate)));
	CHECK(memo.GetLogicalGroupExpressions(root).size() == 1);
}

TEST_CASE("CBO owned fragments reject stale state and replaced native boundaries", "[cbo][cbo_fragments]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(FragmentConstants(1));
	SearchBudget budget(*con.context, 1000);
	auto bindings = FragmentBindings(memo, root, budget, FragmentProjectionPattern());
	auto fragment = NativeRuleFragment::CopyBinding(memo, bindings[0], budget, *binder);
	REQUIRE(fragment);
	SECTION("stale Memo version") {
		NativeRuleFragment::CopyProgress progress;
		{
			SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			REQUIRE_FALSE(NativeRuleFragment::ResumeBindingCopy(memo, bindings[0], budget, *binder, progress));
			REQUIRE(scope.IsSearchStopped());
		}
		memo.InsertLogicalPlan(FragmentConstants(3));
		REQUIRE_THROWS_WITH(NativeRuleFragment::ResumeBindingCopy(memo, bindings[0], budget, *binder, progress),
		                    Catch::Contains("stale native rule fragment"));
		REQUIRE_THROWS_WITH(fragment->CreateCandidatePlan(), Catch::Contains("stale native rule fragment"));
	}
	SECTION("a native pass replaces a boundary") {
		fragment->GetPlan()->children[0] = make_uniq<LogicalDummyScan>(TableIndex(0));
		fragment->GetPlan()->ResolveOperatorTypes();
		REQUIRE_THROWS_WITH(fragment->CreateCandidatePlan(), Catch::Contains("unregistered fragment boundary"));
	}
}

TEST_CASE("CBO fragment roots report mappings in requested group coordinates", "[cbo][cbo_fragments]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Memo memo;
	auto left = memo.InsertLogicalPlan(FragmentConstants(1));
	auto right = memo.InsertLogicalPlan(FragmentConstants(2, true));
	memo.MergeGroups(left, right, {1, 0});
	SearchBudget budget(*con.context, 10000);
	auto bindings = FragmentBindings(memo, left, budget, FragmentProjectionPattern());
	REQUIRE(bindings.size() == 2);
	for (auto &binding : bindings) {
		auto fragment = NativeRuleFragment::CopyBinding(memo, binding, budget, *binder);
		REQUIRE(fragment);
		auto actual = fragment->GetPlan()->GetColumnBindings();
		auto &mapping = fragment->GetOutputMapping();
		auto &outputs = fragment->GetOutputBindings();
		REQUIRE(mapping.size() == 2);
		for (idx_t i = 0; i < mapping.size(); i++) {
			REQUIRE(outputs[mapping[i]] == actual[i]);
			auto value = fragment->GetPlan()->expressions[i]->Cast<BoundConstantExpression>().GetValue();
			REQUIRE(value == Value::INTEGER(mapping[i] == 0 ? 7 : 9));
		}
	}
}

TEST_CASE("CBO repeated multirow groups preserve independent cross product columns", "[cbo][cbo_cross_layout]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT l.x,r.x FROM (SELECT unnest([1,2]) x) l CROSS JOIN (SELECT unnest([1,2]) x) r");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto binder = planner.binder;
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	bool merged = false;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
		auto id = GroupExpressionId(i);
		if (memo.GetOperatorSnapshot(id).GetOperator().type != LogicalOperatorType::LOGICAL_CROSS_PRODUCT) {
			continue;
		}
		auto children = memo.GetChildGroups(id);
		REQUIRE(children.size() == 2);
		memo.MergeGroups(children[0], children[1]);
		merged = true;
		break;
	}
	REQUIRE(merged);
	SearchBudget budget(*con.context, 0);
	auto check = [&](auto &result) {
		REQUIRE_NO_FAIL(result);
		REQUIRE(result.ColumnCount() == 2);
		vector<string> pairs;
		auto rows = result.Collection().GetRows();
		for (idx_t row = 0; row < result.RowCount(); row++) {
			pairs.push_back(rows.GetValue(0, row).ToString() + "," + rows.GetValue(1, row).ToString());
		}
		std::sort(pairs.begin(), pairs.end());
		REQUIRE(pairs == vector<string> {"1,1", "1,2", "2,1", "2,2"});
	};
	SECTION("logical export and reoptimization") {
		auto logical = NativeRuleFragment::ExtractLogicalPlan(memo, root, {}, budget, *binder);
		INFO(FragmentBindingTrace(*logical));
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(logical)));
		check(*result);
		con.Rollback();
	}
	SECTION("fixed physical export") {
		auto prepared = con.Prepare("SELECT 0::INTEGER a,0::INTEGER b");
		REQUIRE_FALSE(prepared->HasError());
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		auto best = engine.CreateIncumbent(root, required);
		REQUIRE(best);
		auto selected = NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, budget, *binder);
		auto physical = SealAndTranslate(*con.context, std::move(selected));
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = std::move(physical);
		owner.properties.always_require_rebind = false;
		optional_ptr<const PhysicalOperator> fixed_root = owner.physical_plan->Root();
		con.Commit();
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			REQUIRE(&data.physical_plan->Root() == fixed_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto result = prepared->Execute();
			check(*result);
		}
		config.get_result_collector = nullptr;
	}
}

TEST_CASE("CBO set operation extraction restores each child's output coordinates", "[cbo][cbo_setop_layout]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	binder->GenerateTableIndex();
	auto left_index = binder->GenerateTableIndex();
	auto right_index = binder->GenerateTableIndex();
	bool all = true;
	LogicalOperatorType type = LogicalOperatorType::LOGICAL_UNION;
	auto implementation = NativePhysicalImplementation::UNION_ALL;
	vector<string> expected {"7,9", "9,7"};
	SECTION("UNION ALL") {
	}
	SECTION("UNION DISTINCT") {
		all = false;
		implementation = NativePhysicalImplementation::UNION_DISTINCT;
	}
	SECTION("EXCEPT DISTINCT") {
		all = false;
		type = LogicalOperatorType::LOGICAL_EXCEPT;
		implementation = NativePhysicalImplementation::EXCEPT_DISTINCT;
		expected = {"7,9"};
	}
	SECTION("INTERSECT DISTINCT") {
		all = false;
		type = LogicalOperatorType::LOGICAL_INTERSECT;
		implementation = NativePhysicalImplementation::INTERSECT_DISTINCT;
		expected.clear();
	}
	SECTION("EXCEPT ALL") {
		type = LogicalOperatorType::LOGICAL_EXCEPT;
		implementation = NativePhysicalImplementation::EXCEPT_ALL;
		expected = {"7,9"};
	}
	SECTION("INTERSECT ALL") {
		type = LogicalOperatorType::LOGICAL_INTERSECT;
		implementation = NativePhysicalImplementation::INTERSECT_ALL;
		expected.clear();
	}
	Memo memo;
	auto left = memo.InsertLogicalPlan(FragmentConstants(left_index.index));
	auto right = memo.InsertLogicalPlan(FragmentConstants(right_index.index, true));
	memo.MergeGroups(left, right, {1, 0});
	auto logical = make_uniq<LogicalSetOperation>(binder->GenerateTableIndex(), 2, FragmentConstants(left_index.index),
	                                              FragmentConstants(right_index.index, true), type, all);
	logical->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(logical));
	SearchBudget budget(*con.context, 10000);
	auto bindings = FragmentBindings(memo, root, budget, MemoPattern::CreateFilterRegionPattern());
	bool restored = false;
	for (auto &binding : bindings) {
		if (binding.children[0].expression != binding.children[1].expression) {
			continue;
		}
		NativeRuleFragment::CopyProgress progress;
		unique_ptr<NativeRuleFragment> copy;
		for (idx_t i = 0; i < 256 && !copy; i++) {
			SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			copy = NativeRuleFragment::ResumeBindingCopy(
			    memo, binding, budget, *binder, progress, false, 6, 64, false,
			    [&](const MemoBinding &current, const LogicalOperator &, bool unchanged) {
				    if (current.expression == binding.expression) {
					    CHECK_FALSE(unchanged);
				    }
			    });
		}
		REQUIRE(copy);
		for (auto &child : copy->GetPlan()->children) {
			if (child->children[0]->type != LogicalOperatorType::LOGICAL_PROJECTION) {
				continue;
			}
			REQUIRE(child->expressions.size() == 2);
			auto columns = child->children[0]->GetColumnBindings();
			CHECK(child->expressions[0]->Cast<BoundColumnRefExpression>().Binding() == columns[1]);
			CHECK(child->expressions[1]->Cast<BoundColumnRefExpression>().Binding() == columns[0]);
			restored = true;
		}
	}
	REQUIRE(restored);
	auto selected = NativeRuleFragment::ExtractLogicalPlan(memo, root, {}, budget, *binder);
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(selected)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->ColumnCount() == 2);
	auto rows = result->Collection().GetRows();
	vector<string> actual;
	for (idx_t row = 0; row < result->Collection().Count(); row++) {
		actual.push_back(rows.GetValue(0, row).ToString() + "," + rows.GetValue(1, row).ToString());
	}
	std::sort(actual.begin(), actual.end());
	REQUIRE(actual == expected);

	auto prepared = con.Prepare("SELECT 0::INTEGER a,0::INTEGER b");
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	SearchBudget fixed_budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, fixed_budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, fixed_budget);
	SearchEngine engine(memo, statistics, fixed_budget, provider);
	auto best = engine.CreateIncumbent(root, required);
	REQUIRE(best);
	auto direct = NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, fixed_budget, *binder);
	CHECK(NativeBinding(*direct).implementation == implementation);
	REQUIRE(direct->children.size() == 2);
	for (auto &child : direct->children) {
		CHECK(child->output_positions == vector<idx_t> {0, 1});
	}
	const vector<LogicalType> types {LogicalType::INTEGER, LogicalType::INTEGER};
	direct = NativePlanSelection::WithLogicalView(
	    std::move(direct),
	    [&](LogicalOperator &exported) {
		    CHECK_FALSE(LogicalPlanVerifier::VerifyResolvedBindings(exported).HasError());
		    CHECK(exported.types == types);
	    },
	    [&]() { fixed_budget.RecordMandatoryWork(); });
	auto physical = SealAndTranslate(*con.context, std::move(direct));
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = std::move(physical);
	owner.properties.always_require_rebind = false;
	optional_ptr<const PhysicalOperator> fixed_root = owner.physical_plan->Root();
	con.Commit();
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == fixed_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	auto fixed = prepared->Execute();
	REQUIRE_NO_FAIL(*fixed);
	auto fixed_rows = fixed->Collection().GetRows();
	actual.clear();
	for (idx_t row = 0; row < fixed->Collection().Count(); row++) {
		actual.push_back(fixed_rows.GetValue(0, row).ToString() + "," + fixed_rows.GetValue(1, row).ToString());
	}
	std::sort(actual.begin(), actual.end());
	REQUIRE(actual == expected);
	REQUIRE(fixed_budget.GetConsumedWork() == 0);
	config.get_result_collector = nullptr;
}

TEST_CASE("CBO Window extraction restores the frozen input layout after group aliases",
          "[cbo][cbo_window_input_layout]") {
	const auto mixed = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT a,b,max(b) OVER () FROM (SELECT " + string(mixed ? "'x'" : "9::INTEGER") +
	                  " a,7::INTEGER b) t");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto window = std::move(planner.plan);
	while (window->type != LogicalOperatorType::LOGICAL_WINDOW) {
		REQUIRE(window->children.size() == 1);
		auto child = std::move(window->children[0]);
		window = std::move(child);
	}
	window->ResolveOperatorTypes();
	const auto input_types = window->children[0]->types;
	vector<unique_ptr<Expression>> constants;
	constants.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(7)));
	constants.push_back(make_uniq<BoundConstantExpression>(mixed ? Value("x") : Value::INTEGER(9)));
	auto permuted = make_uniq<LogicalProjection>(planner.binder->GenerateTableIndex(), std::move(constants));
	permuted->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	Memo memo;
	auto canonical = memo.InsertLogicalPlan(std::move(permuted));
	auto root = memo.InsertLogicalPlan(std::move(window));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto raw_child = memo.GetChildGroups(expression)[0];
	memo.MergeGroups(canonical, raw_child, {1, 0});
	SearchBudget budget(*con.context, 0);
	auto logical = NativeRuleFragment::ExtractLogicalPlan(memo, root, {}, budget, *planner.binder);
	REQUIRE(logical->type == LogicalOperatorType::LOGICAL_WINDOW);
	REQUIRE(logical->children.size() == 1);
	auto &layout = *logical->children[0];
	REQUIRE(layout.type == LogicalOperatorType::LOGICAL_PROJECTION);
	REQUIRE(layout.children.size() == 1);
	REQUIRE(layout.children[0]->type == LogicalOperatorType::LOGICAL_PROJECTION);
	CHECK(layout.types == input_types);
	auto &aggregate = logical->expressions[0]->Cast<BoundWindowExpression>();
	REQUIRE(aggregate.GetChildren().size() == 1);
	CHECK(aggregate.GetChildren()[0]->Cast<BoundColumnRefExpression>().Binding() == layout.GetColumnBindings()[1]);
	REQUIRE(budget.GetConsumedWork() == 0);
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(logical)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Collection().Count() == 1);
	if (mixed) {
		REQUIRE(CHECK_COLUMN(result, 0, {"x"}));
	} else {
		REQUIRE(CHECK_COLUMN(result, 0, {9}));
	}
	REQUIRE(CHECK_COLUMN(result, 1, {7}));
	REQUIRE(CHECK_COLUMN(result, 2, {7}));
	con.Rollback();
}

TEST_CASE("CBO generated CTE fragments validate consumer ownership and layout",
          "[cbo][cbo_fragments][cbo_a58_aggregate_cte_scope]") {
	const bool staged = GENERATE(false, true);
	CAPTURE(staged);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE fragment_distinct(v INTEGER,w INTEGER)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT count(DISTINCT v),count(DISTINCT w) FROM fragment_distinct");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto input = std::move(planner.plan);
	while (input->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		auto child = std::move(input->children[0]);
		input = std::move(child);
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	SearchBudget budget(*con.context, 10000);
	auto pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
	                                                  {MemoPattern::CreateGroupPattern()});
	auto bindings = FragmentBindings(memo, root, budget, pattern);
	REQUIRE(bindings.size() == 1);
	auto fragment = NativeRuleFragment::CopyBinding(memo, bindings[0], budget, *planner.binder);
	REQUIRE(fragment);
	Optimizer optimizer(*planner.binder, *con.context);
	MultiStageAggregateRewriter generator(optimizer, AggregateRewritePolicy::UNCONDITIONAL, true);
	generator.VisitOperator(fragment->GetPlan());
	REQUIRE(generator.WasChanged());
	fragment->GetPlan()->ResolveOperatorTypes();
	REQUIRE(fragment->GetPlan()->type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
	auto &cte = fragment->GetPlan()->Cast<LogicalMaterializedCTE>();
	vector<reference<LogicalCTERef>> consumers;
	vector<reference<LogicalOperator>> pending {*cte.children[1]};
	while (!pending.empty()) {
		auto &op = pending.back().get();
		pending.pop_back();
		if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			consumers.emplace_back(op.Cast<LogicalCTERef>());
		}
		for (auto &child : op.children) {
			pending.emplace_back(*child);
		}
	}
	REQUIRE(consumers.size() == 2);
	bool valid = false;
	SECTION("owned consumers") {
		valid = true;
	}
	SECTION("consumer has a different owner") {
		consumers[0].get().cte_index = planner.binder->GenerateTableIndex();
	}
	SECTION("consumer has incompatible column types") {
		consumers[0].get().chunk_types[0] = LogicalType::VARCHAR;
	}
	SECTION("recurring consumer") {
		consumers[0].get().is_recurring = true;
	}
	SECTION("producer is outside the fragment") {
		auto query = std::move(cte.children[1]);
		fragment->GetPlan() = std::move(query);
	}
	SECTION("consumer is in its own producer") {
		std::swap(cte.children[0], cte.children[1]);
	}
	auto version = memo.GetVersion();
	auto capture = [&]() -> optional<NativeCandidatePlan> {
		if (!staged) {
			return fragment->CreateCandidatePlan();
		}
		for (idx_t stage = 0; stage < 128; stage++) {
			SearchBudget::WorkScope stop(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			auto result = fragment->ResumeCandidateCapture();
			if (result) {
				return result;
			}
			REQUIRE(memo.GetVersion() == version);
		}
		return nullopt;
	};
	if (valid) {
		auto candidate = capture();
		REQUIRE(candidate);
		REQUIRE(memo.InsertEquivalentPlan(root, std::move(*candidate)));
		REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 2);
	} else {
		REQUIRE_THROWS_WITH(capture(), Catch::Contains("generated producer"));
		REQUIRE(memo.GetVersion() == version);
	}
	con.Rollback();
}

TEST_CASE("Filter pullup reports only dismantled joins before it moves their conditions",
          "[cbo][cbo_filter_region][cbo_join_decomposition]") {
	const bool nested = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE keys_table(k INTEGER)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	string sql = "SELECT a.k FROM keys_table a JOIN keys_table b ON a.k=b.k";
	if (nested) {
		sql += " JOIN keys_table c ON b.k<c.k";
	}
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	auto root = std::move(planner.plan->children[0]);
	REQUIRE(root->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
	vector<ExpressionType> comparisons;
	FilterPullup::JoinDecomposition observe = [&](const LogicalComparisonJoin &join) {
		REQUIRE(join.conditions.size() == 1);
		REQUIRE(join.conditions.front().IsComparison());
		comparisons.push_back(join.conditions.front().GetComparisonType());
	};
	FilterPullup pullup(*con.context, false, false, observe);
	root = pullup.Rewrite(std::move(root));
	if (nested) {
		CHECK(comparisons == vector<ExpressionType> {ExpressionType::COMPARE_EQUAL, ExpressionType::COMPARE_LESSTHAN});
		CHECK(root->type == LogicalOperatorType::LOGICAL_FILTER);
	} else {
		CHECK(comparisons.empty());
		CHECK(root->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
	}
	con.Rollback();
}

TEST_CASE("Opaque fragment inputs survive native projection and set rewrites without becoming empty relations",
          "[cbo][cbo_opaque_input]") {
	const auto mode = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3), idx_t(4), idx_t(5), idx_t(6), idx_t(7));
	CAPTURE(mode);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE opaque_a(k INTEGER); INSERT INTO opaque_a VALUES (1),(1),(2),(NULL); "
	                          "CREATE TABLE opaque_b(k INTEGER); INSERT INTO opaque_b VALUES (1),(3),(NULL)"));
	con.BeginTransaction();
	const vector<string> queries {"SELECT k FROM opaque_a",
	                              "SELECT k FROM opaque_a WHERE k>0",
	                              "SELECT k FROM opaque_a UNION ALL SELECT k FROM opaque_b",
	                              "SELECT k FROM opaque_a UNION SELECT k FROM opaque_b",
	                              "SELECT k FROM opaque_a EXCEPT ALL SELECT k FROM opaque_b",
	                              "SELECT k FROM opaque_a EXCEPT SELECT k FROM opaque_b",
	                              "SELECT k FROM opaque_a INTERSECT ALL SELECT k FROM opaque_b",
	                              "SELECT k FROM opaque_a INTERSECT SELECT k FROM opaque_b"};
	const vector<vector<Value>> expected {{1, 1, 2, Value()}, {1, 1, 2},   {1, 1, 1, 2, 3, Value(), Value()},
	                                      {1, 2, 3, Value()}, {1, 2},      {2},
	                                      {1, Value()},       {1, Value()}};
	Parser parser(*con.context);
	parser.ParseQuery(queries[mode]);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	if (mode >= 2) {
		while (planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			REQUIRE(planner.plan->children.size() == 1);
			auto child = std::move(planner.plan->children[0]);
			planner.plan = std::move(child);
		}
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto source = memo.GetRepresentativeExpressionId(root);
	const auto type = memo.GetOperatorSnapshot(source).GetOperator().type;
	auto inputs = memo.GetChildGroups(source);
	vector<MemoPattern> leaves(inputs.size(), MemoPattern::CreateGroupPattern());
	auto pattern = MemoPattern::CreateOperatorPattern(type, std::move(leaves));
	SearchBudget budget(*con.context, 10000);
	auto bindings = FragmentBindings(memo, root, budget, pattern);
	REQUIRE(bindings.size() == 1);
	auto fragment = NativeRuleFragment::CopyBinding(memo, bindings[0], budget, *planner.binder, 3);
	REQUIRE(fragment);
	Optimizer optimizer(*planner.binder, *con.context);
	FilterPullup pullup(*con.context);
	fragment->GetPlan() = pullup.Rewrite(std::move(fragment->GetPlan()));
	FilterPushdown pushdown(optimizer, FilterPushdown::ProjectionMode::PRESERVE_COMPUTED_EXPRESSIONS);
	fragment->GetPlan() = pushdown.Rewrite(std::move(fragment->GetPlan()));
	REQUIRE(fragment->GetPlan()->type == type);
	REQUIRE(fragment->GetPlan()->children.size() == inputs.size());
	auto candidate = fragment->CreateCandidatePlan();
	REQUIRE(candidate);
	REQUIRE(candidate->GetExpressionCount() == 1);
	auto inserted = memo.InsertEquivalentPlan(root, std::move(*candidate));
	REQUIRE(inserted);
	const auto &actual_inputs = memo.GetChildGroups(inserted->expression);
	REQUIRE(actual_inputs.size() == inputs.size());
	for (idx_t i = 0; i < inputs.size(); i++) {
		REQUIRE(memo.ResolveGroup(actual_inputs[i]) == memo.ResolveGroup(inputs[i]));
	}
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto selected = memo.ExtractLogicalPlan(inserted->expression, *planner.binder, budget);
		const auto types = selected->types;
		auto columns = selected->GetColumnBindings();
		REQUIRE(columns.size() == 1);
		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundColumnRefExpression>(types[0], columns[0]));
		auto sorted = make_uniq<LogicalOrder>(std::move(orders));
		sorted->children.push_back(std::move(selected));
		sorted->ResolveOperatorTypes();
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(sorted)));
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(actual->GetTypes() == types);
		REQUIRE(CHECK_COLUMN(actual, 0, expected[mode]));
	}
	con.Rollback();
}

TEST_CASE("Opaque fragment layouts cannot provide cardinality or become physical input plans",
          "[cbo][cbo_opaque_input]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	auto input = FragmentConstants(2);
	input->children[0] = FragmentConstants(1);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	SearchBudget budget(*con.context, 1000);
	auto pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                  {MemoPattern::CreateGroupPattern()});
	auto binding = FragmentBindings(memo, root, budget, pattern);
	REQUIRE(binding.size() == 1);
	auto fragment = NativeRuleFragment::CopyBinding(memo, binding[0], budget, *binder, 2);
	REQUIRE(fragment);
	CHECK_THROWS_WITH(fragment->GetPlan()->children[0]->EstimateCardinality(*con.context),
	                  Catch::Contains("opaque native fragment input"));
	PhysicalPlanGenerator generator(*con.context);
	CHECK_THROWS_WITH(generator.Plan(std::move(fragment->GetPlan()->children[0])),
	                  Catch::Contains("opaque native fragment input"));
	con.Rollback();
}

TEST_CASE("Native filter input properties infer above opaque groups and are scoped across failures",
          "[cbo][cbo_filter_input_properties]") {
	const auto mode = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3), idx_t(4));
	CAPTURE(mode);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE input_props_l(k INTEGER); INSERT INTO input_props_l VALUES "
	                          "(1),(8),(9),(NULL); CREATE TABLE input_props_r(k INTEGER); "
	                          "INSERT INTO input_props_r VALUES (1),(8),(9),(NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT l.k FROM input_props_l l SEMI JOIN "
	                  "(SELECT k FROM input_props_r WHERE k>=8) r ON l.k=r.k");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	while (mode != 4 && planner.plan->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		REQUIRE(planner.plan->children.size() == 1);
		auto child = std::move(planner.plan->children[0]);
		planner.plan = std::move(child);
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 100000);
	auto join_pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_COMPARISON_JOIN,
	                                       {MemoPattern::CreateGroupPattern(), MemoPattern::CreateGroupPattern()});
	auto pattern = mode == 4
	                   ? MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION, {join_pattern})
	                   : join_pattern;
	auto bindings = FragmentBindings(memo, root, budget, pattern);
	REQUIRE(bindings.size() == 1);
	auto make_fragment = [&]() {
		return NativeRuleFragment::CopyBinding(memo, bindings[0], budget, *planner.binder, mode == 4 ? 4 : 3);
	};
	auto fragment = make_fragment();
	REQUIRE(fragment);
	auto &input_join = mode == 4 ? *fragment->GetPlan()->children[0] : *fragment->GetPlan();
	optional_ptr<LogicalOperator> left = *input_join.children[0];
	optional_ptr<LogicalOperator> right = *input_join.children[1];
	idx_t guarantee_calls = 0;
	idx_t volatility_calls = 0;
	auto guarantees = [&](LogicalOperator &op, const BoundColumnRefExpression &column,
	                      vector<unique_ptr<Expression>> &result) {
		guarantee_calls++;
		if (mode == 3) {
			throw InvalidInputException("input properties interrupted");
		}
		if (&op != right.get()) {
			return false;
		}
		REQUIRE(op.GetColumnBindings() == vector<ColumnBinding> {column.Binding()});
		if (mode != 2) {
			auto filter = ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO,
			                                                       Value::INTEGER(8));
			result.push_back(filter->ToExpression(column));
		}
		return true;
	};
	auto volatility = [&](const LogicalOperator &op) -> optional<bool> {
		volatility_calls++;
		if (&op == left.get() && mode != 1) {
			return false;
		}
		return nullopt;
	};
	Optimizer optimizer(*planner.binder, *con.context);
	FilterPushdown pushdown(optimizer, FilterPushdown::ProjectionMode::PRESERVE_COMPUTED_EXPRESSIONS);
	const auto version = memo.GetVersion();
	if (mode == 3) {
		CHECK_THROWS_WITH(pushdown.RewriteWithProperties(std::move(fragment->GetPlan()), guarantees, volatility),
		                  Catch::Contains("input properties interrupted"));
		CHECK(guarantee_calls > 0);
		CHECK(memo.GetVersion() == version);
	} else {
		fragment->GetPlan() = pushdown.RewriteWithProperties(std::move(fragment->GetPlan()), guarantees, volatility);
		CHECK(guarantee_calls > 0);
		auto &join = mode == 4 ? *fragment->GetPlan()->children[0] : *fragment->GetPlan();
		CHECK((join.children[0]->type == LogicalOperatorType::LOGICAL_FILTER) == (mode == 0 || mode == 4));
		if (mode != 2) {
			CHECK(volatility_calls > 0);
		}
		fragment->GetPlan()->ResolveOperatorTypes();
		auto candidate = fragment->CreateCandidatePlan();
		REQUIRE(candidate);
		auto inserted = memo.InsertEquivalentPlan(root, std::move(*candidate));
		REQUIRE(inserted);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto join_plan = memo.ExtractLogicalPlan(inserted->expression, *planner.binder, budget);
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(join_plan)));
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(CHECK_COLUMN(actual, 0, {8, 9}));
		auto join_expression = inserted->expression;
		if (mode == 4) {
			join_expression = memo.GetRepresentativeExpressionId(memo.GetChildGroups(join_expression)[0]);
		}
		auto child_group = memo.GetChildGroups(join_expression)[0];
		auto input = memo.ExtractLogicalPlan(child_group, *planner.binder, budget);
		auto input_rows = con.Query(make_uniq<LogicalPlanStatement>(std::move(input)));
		REQUIRE_NO_FAIL(*input_rows);
		if (mode == 0 || mode == 4) {
			REQUIRE(CHECK_COLUMN(input_rows, 0, {8, 9}));
		} else {
			REQUIRE(CHECK_COLUMN(input_rows, 0, {1, 8, 9, Value()}));
		}
	}
	// A later ordinary rewrite must not consult the expired property provider.
	auto previous_guarantees = guarantee_calls;
	auto previous_volatility = volatility_calls;
	SearchBudget fresh_budget(*con.context, 10000);
	auto fresh_bindings = FragmentBindings(memo, root, fresh_budget, pattern);
	REQUIRE_FALSE(fresh_bindings.empty());
	auto fresh =
	    NativeRuleFragment::CopyBinding(memo, fresh_bindings[0], fresh_budget, *planner.binder, mode == 4 ? 4 : 3);
	REQUIRE(fresh);
	fresh->GetPlan() = pushdown.Rewrite(std::move(fresh->GetPlan()));
	CHECK(guarantee_calls == previous_guarantees);
	CHECK(volatility_calls == previous_volatility);
	auto &fresh_join = mode == 4 ? *fresh->GetPlan()->children[0] : *fresh->GetPlan();
	CHECK(fresh_join.children[0]->type != LogicalOperatorType::LOGICAL_FILTER);
	con.Rollback();
}
