#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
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
} // namespace

TEST_CASE("CBO owned fragments copy only explicit bindings and reuse leaf groups", "[cbo][cbo_fragments]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(FragmentConstants(1));
	SearchBudget budget(*con.context, 1000);
	auto bindings = FragmentBindings(memo, root, budget, FragmentProjectionPattern());
	REQUIRE(bindings.size() == 1);
	auto fragment = NativeRuleFragment::CopyBinding(memo, bindings[0], budget);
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
	REQUIRE(memo.GetGroupExpressions(root).size() == 1);
	REQUIRE(memo.GetGroupCount() == 2);
	REQUIRE(memo.GetOperatorSnapshot(bindings[0].expression)
	            .GetOperator()
	            .expressions[0]
	            ->Cast<BoundConstantExpression>()
	            .GetValue() == Value::INTEGER(7));
}

TEST_CASE("CBO owned fragments preserve aliases and permuted output coordinates", "[cbo][cbo_fragments]") {
	DuckDB db(nullptr);
	Connection con(db);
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
	for (auto &binding : bindings) {
		auto fragment = NativeRuleFragment::CopyBinding(memo, binding, budget);
		REQUIRE(fragment);
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(fragment->GetPlan())));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(result, 0, {9}));
		REQUIRE(CHECK_COLUMN(result, 1, {7}));
	}
}

TEST_CASE("CBO owned fragment limits and opaque groups cannot trigger whole-plan extraction", "[cbo][cbo_fragments]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(FragmentConstants(1));
	SearchBudget matching(*con.context, 1000);
	auto bindings = FragmentBindings(memo, root, matching, FragmentProjectionPattern());
	SearchBudget empty(*con.context, 0);
	REQUIRE_FALSE(NativeRuleFragment::CopyBinding(memo, bindings[0], empty));
	REQUIRE_THROWS_WITH(NativeRuleFragment::CopyBinding(memo, bindings[0], matching, 1),
	                    Catch::Contains("fragment node limit"));
	auto opaque = FragmentBindings(memo, root, matching, MemoPattern::CreateGroupPattern());
	REQUIRE_THROWS_WITH(NativeRuleFragment::CopyBinding(memo, opaque[0], matching), Catch::Contains("opaque group"));
}

TEST_CASE("CBO owned fragments retain opaque child groups without materializing them", "[cbo][cbo_fragments]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto plan = FragmentConstants(2);
	plan->children[0] = FragmentConstants(1);
	auto root = memo.InsertLogicalPlan(std::move(plan));
	SearchBudget budget(*con.context, 1000);
	auto pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                  {MemoPattern::CreateGroupPattern()});
	auto bindings = FragmentBindings(memo, root, budget, pattern);
	REQUIRE(bindings.size() == 1);
	auto fragment = NativeRuleFragment::CopyBinding(memo, bindings[0], budget, 2);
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
	auto fragment = NativeRuleFragment::CopyBinding(memo, bindings[0], budget, 2);
	REQUIRE(fragment);
	REQUIRE(fragment->GetPlan()->children[0]->types ==
	        vector<LogicalType>({LogicalType::VARCHAR, LogicalType::INTEGER}));
	auto candidate = fragment->CreateCandidatePlan();
	REQUIRE(candidate);
	NativeCandidateSink sink(memo, budget);
	REQUIRE(sink.InsertPlanCandidate(RuleId(0), source, root, std::move(*candidate)));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(memo.ExtractLogicalPlan(root)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {"x"}));
	REQUIRE(CHECK_COLUMN(result, 1, {7}));
}

TEST_CASE("CBO owned fragments reject stale state and replaced native boundaries", "[cbo][cbo_fragments]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(FragmentConstants(1));
	SearchBudget budget(*con.context, 1000);
	auto bindings = FragmentBindings(memo, root, budget, FragmentProjectionPattern());
	auto fragment = NativeRuleFragment::CopyBinding(memo, bindings[0], budget);
	REQUIRE(fragment);
	SECTION("stale Memo version") {
		memo.InsertLogicalPlan(FragmentConstants(3));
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
	Memo memo;
	auto left = memo.InsertLogicalPlan(FragmentConstants(1));
	auto right = memo.InsertLogicalPlan(FragmentConstants(2, true));
	memo.MergeGroups(left, right, {1, 0});
	SearchBudget budget(*con.context, 10000);
	auto bindings = FragmentBindings(memo, left, budget, FragmentProjectionPattern());
	REQUIRE(bindings.size() == 2);
	for (auto &binding : bindings) {
		auto fragment = NativeRuleFragment::CopyBinding(memo, binding, budget);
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
