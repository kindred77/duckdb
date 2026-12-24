#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"

using namespace duckdb;

namespace {
unique_ptr<LogicalOperator> ExtractionConstant(idx_t table) {
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
	auto result = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
	result->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	result->ResolveOperatorTypes();
	return std::move(result);
}
} // namespace

TEST_CASE("CBO representative IDs follow merged group identity", "[cbo][cbo_extraction]") {
	Memo memo;
	auto a = memo.InsertLogicalPlan(ExtractionConstant(1));
	auto b = memo.InsertLogicalPlan(ExtractionConstant(2));
	auto expr = memo.GetLogicalGroupExpressions(b)[0];
	memo.MergeGroups(b, a);
	REQUIRE(memo.GetRepresentativeExpressionId(a) == expr);
	REQUIRE(memo.GetRepresentativeExpressionId(b) == expr);
}

TEST_CASE("CBO final logical extraction does not require optional quota", "[cbo][cbo_extraction]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Memo memo;
	auto group = memo.InsertLogicalPlan(ExtractionConstant(1));
	SearchBudget budget(*con.context, 0);
	REQUIRE_FALSE(budget.TryConsumeWork(SearchWork::MATCH));
	auto plan = NativeRuleFragment::ExtractLogicalPlan(
	    memo, group, [](GroupId) { return GroupExpressionId(); }, budget, *binder);
	REQUIRE(plan->expressions[0]->Cast<BoundConstantExpression>().GetValue() == Value::INTEGER(42));
	REQUIRE(budget.GetConsumedWork() == 0);
	REQUIRE(budget.GetMandatoryWorkCount() > 0);
	REQUIRE(budget.IsExhausted());
	con.Interrupt();
	REQUIRE_THROWS_WITH(NativeRuleFragment::ExtractLogicalPlan(
	                        memo, group, [](GroupId) { return GroupExpressionId(); }, budget, *binder),
	                    Catch::Contains("Interrupted!"));
}

TEST_CASE("CBO final extraction rejects a selection from a foreign equivalence group", "[cbo][cbo_extraction]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Memo memo;
	auto group = memo.InsertLogicalPlan(ExtractionConstant(1));
	auto dummy = memo.GetChildGroups(memo.GetLogicalGroupExpressions(group)[0])[0];
	auto foreign = memo.GetLogicalGroupExpressions(dummy)[0];
	SearchBudget budget(*con.context, 0);
	REQUIRE_THROWS_WITH(NativeRuleFragment::ExtractLogicalPlan(
	                        memo, group, [foreign](GroupId) { return foreign; }, budget, *binder),
	                    Catch::Contains("selection does not belong"));
}

TEST_CASE("CBO full-query extraction composes aggregate and join alternatives", "[cbo][cbo_extraction]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ef(k INTEGER,v INTEGER); INSERT INTO ef VALUES(1,10),(1,20),(2,NULL)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ed(k INTEGER); INSERT INTO ed VALUES(1),(1),(2)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE er(k INTEGER,v VARCHAR); INSERT INTO er VALUES(1,'x'),(2,'y')"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE es(k INTEGER); INSERT INTO es VALUES(1),(1),(2)"));
	const string sql = "SELECT q.k,q.total,r.v FROM "
	                   "(SELECT d.k,sum(f.v) total FROM ef f JOIN ed d ON f.k=d.k GROUP BY d.k) q "
	                   "JOIN (SELECT a.k,a.v FROM er a JOIN es b ON a.k=b.k) r ON q.k=r.k ORDER BY ALL";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	RegisterNativeJoinRules(registry);
	SearchBudget budget(*con.context, 300000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	idx_t aggregate_choices = 0;
	idx_t join_choices = 0;
	auto selected = [&](GroupId group) {
		for (auto it = search.GetCandidateRecords().rbegin(); it != search.GetCandidateRecords().rend(); ++it) {
			if (memo.ResolveGroup(it->target) == group && it->invalidates_all) {
				auto type = memo.GetOperatorSnapshot(it->source).GetOperator().type;
				aggregate_choices += type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
				join_choices += type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN;
				return it->insertion.expression;
			}
		}
		return GroupExpressionId();
	};
	auto plan = NativeRuleFragment::ExtractLogicalPlan(memo, root, selected, budget, *planner.binder);
	REQUIRE(aggregate_choices > 0);
	REQUIRE(join_choices > 0);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown,join_order'"));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->GetTypes() == expected->GetTypes());
	REQUIRE(result->Collection().Count() == expected->Collection().Count());
	for (idx_t row = 0; row < result->Collection().Count(); row++) {
		for (idx_t col = 0; col < result->ColumnCount(); col++) {
			REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
			                               expected->Collection().GetValue(col, row)));
		}
	}
	con.Rollback();
}

TEST_CASE("CBO final extraction restores the requested root output order", "[cbo][cbo_extraction]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Memo memo;
	auto constants = [](idx_t table, bool swapped) {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(swapped ? 9 : 7)));
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(swapped ? 7 : 9)));
		auto plan = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
		plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		return plan;
	};
	binder->GenerateTableIndex();
	binder->GenerateTableIndex();
	binder->GenerateTableIndex();
	auto root = memo.InsertLogicalPlan(constants(1, false));
	auto other = memo.InsertLogicalPlan(constants(2, true));
	auto selected = memo.GetRepresentativeExpressionId(other);
	memo.MergeGroups(root, other, {1, 0});
	SearchBudget budget(*con.context, 0);
	REQUIRE_FALSE(budget.TryConsumeWork(SearchWork::GENERATE));
	auto plan = NativeRuleFragment::ExtractLogicalPlan(
	    memo, root, [&](GroupId group) { return group == root ? selected : GroupExpressionId(); }, budget, *binder);
	REQUIRE(budget.IsExhausted());
	REQUIRE(budget.GetConsumedWork() == 0);
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {7}));
	REQUIRE(CHECK_COLUMN(result, 1, {9}));
}

TEST_CASE("CBO final extraction rejects changing selection state", "[cbo][cbo_extraction]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(ExtractionConstant(1));
	SearchBudget budget(*con.context, 0);
	REQUIRE_THROWS_WITH(NativeRuleFragment::ExtractLogicalPlan(
	                        memo, root,
	                        [&](GroupId) {
		                        memo.InsertLogicalPlan(ExtractionConstant(3));
		                        return GroupExpressionId();
	                        },
	                        budget, *binder),
	                    Catch::Contains("Memo changed during logical selection"));
}
