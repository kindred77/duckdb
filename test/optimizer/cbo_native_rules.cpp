#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"

using namespace duckdb;

namespace {
struct NativeAggregateInput {
	shared_ptr<Binder> binder;
	unique_ptr<LogicalOperator> plan;
};

NativeAggregateInput BindNativeAggregate(Connection &con, const string &expression,
                                         const string &condition = "f.k=d.k") {
	Parser parser(*con.context);
	parser.ParseQuery("SELECT d.k," + expression + " FROM native_fact f JOIN native_dim d ON " + condition +
	                  " GROUP BY d.k");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		REQUIRE(plan->children.size() == 1);
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	plan->ResolveOperatorTypes();
	return {planner.binder, std::move(plan)};
}

void NativeAggregateTables(Connection &con) {
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE native_fact(k INTEGER, v INTEGER, s VARCHAR)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO native_fact VALUES (1,10,'10'),(1,20,'20'),(2,NULL,NULL),(99,100,'bad')"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE native_dim(k INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO native_dim VALUES (1),(1),(2),(NULL)"));
}
} // namespace

TEST_CASE("CBO registered aggregate alternatives converge and execute with original scans", "[cbo][cbo_native_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	con.BeginTransaction();
	auto input = BindNativeAggregate(con, "sum(f.v)");
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	auto original = memo.GetGroupExpressions(root)[0];
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetGroupExpressions(root).size() == 2);
	REQUIRE(memo.GetGroupExpressions(root)[0] == original);
	REQUIRE(search.GetCandidateRecords().size() == 1);
	idx_t scans = 0;
	for (idx_t e = 0; e < memo.GetExpressionCount(); e++) {
		scans += memo.GetOperatorSnapshot(GroupExpressionId(e)).GetOperator().type == LogicalOperatorType::LOGICAL_GET;
	}
	REQUIRE(scans == 2);
	auto version = memo.GetVersion();
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(search.GetCandidateRecords().size() == 1);
	auto selected = memo.ExtractLogicalPlan(search.GetCandidateRecords()[0].insertion.expression);
	auto types = selected->types;
	auto bindings = selected->GetColumnBindings();
	vector<BoundOrderByNode> orders;
	orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
	                    make_uniq<BoundColumnRefExpression>(types[0], bindings[0]));
	auto sorted = make_uniq<LogicalOrder>(std::move(orders));
	sorted->children.push_back(std::move(selected));
	sorted->ResolveOperatorTypes();
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown'"));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(sorted)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->GetTypes() == types);
	REQUIRE(CHECK_COLUMN(result, 0, {1, 2}));
	REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(1, 0), Value::HUGEINT(60)));
	REQUIRE(result->Collection().GetValue(1, 1).IsNull());
	con.Rollback();
}

TEST_CASE("CBO registered aggregates preserve semantic barriers", "[cbo][cbo_native_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	con.BeginTransaction();
	for (const auto &expression : {"sum(DISTINCT f.v)", "sum(f.v) FILTER (WHERE f.k=1)", "list(f.v ORDER BY f.v)",
	                               "sum(f.v+random())", "sum(CAST(f.s AS INTEGER))"}) {
		INFO(expression);
		auto input = BindNativeAggregate(con, expression);
		Optimizer optimizer(*input.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		SearchBudget budget(*con.context, 20000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
		REQUIRE(memo.GetGroupExpressions(root).size() == 1);
		REQUIRE(search.GetCandidateRecords().empty());
	}
	con.Rollback();
}

TEST_CASE("CBO registered aggregate generation obeys native disabled options at zero quota",
          "[cbo][cbo_native_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown'"));
	con.BeginTransaction();
	auto input = BindNativeAggregate(con, "sum(f.v)");
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 0);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetGroupExpressions(root).size() == 1);
	REQUIRE(search.GetCandidateRecords().empty());
	REQUIRE(budget.GetConsumedWork() == 0);
	con.Rollback();
}

TEST_CASE("CBO aggregate rules preserve correlated expression scope", "[cbo][cbo_native_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	con.BeginTransaction();
	auto input = BindNativeAggregate(con, "sum(f.v)");
	auto &argument = input.plan->expressions[0]->Cast<BoundAggregateExpression>().GetChildrenMutable()[0];
	auto &ref = argument->Cast<BoundColumnRefExpression>();
	argument = make_uniq<BoundColumnRefExpression>(ref.GetReturnType(), ref.Binding(), 1);
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(search.GetCandidateRecords().empty());
	REQUIRE(memo.GetGroupExpressions(root).size() == 1);
	auto copy = memo.ExtractLogicalPlan(root);
	REQUIRE(copy->expressions[0]
	            ->Cast<BoundAggregateExpression>()
	            .GetChildren()[0]
	            ->Cast<BoundColumnRefExpression>()
	            .Depth() == 1);
	con.Rollback();
}

TEST_CASE("CBO aggregate generation does not expose overflow from rows discarded by the join",
          "[cbo][cbo_native_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE native_fact(k INTEGER,v HUGEINT); "
	              "INSERT INTO native_fact VALUES (1,1),(99,'170141183460469231731687303715884105727'),(99,1)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE native_dim(k INTEGER); INSERT INTO native_dim VALUES (1)"));
	auto expected = con.Query("SELECT d.k,sum(f.v) FROM native_fact f JOIN native_dim d ON f.k=d.k GROUP BY d.k");
	REQUIRE_NO_FAIL(*expected);
	REQUIRE(expected->Collection().GetValue(1, 0) == Value::HUGEINT(1));
	con.BeginTransaction();
	auto input = BindNativeAggregate(con, "sum(f.v)");
	SECTION("declared fallible aggregate") {
	}
	SECTION("the upper input already has a no-error proof") {
		input.plan->expressions[0]->Cast<BoundAggregateExpression>().FunctionMutable().SetErrorMode(
		    FunctionErrors::CANNOT_ERROR);
	}
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	CHECK(search.GetCandidateRecords().empty());
	if (!search.GetCandidateRecords().empty()) {
		auto selected = memo.ExtractLogicalPlan(search.GetCandidateRecords()[0].insertion.expression);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(selected)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().GetValue(1, 0) == Value::HUGEINT(1));
	}
	con.Rollback();
}

TEST_CASE("CBO aggregate generation preserves inequality and null-safe join predicates", "[cbo][cbo_native_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	REQUIRE_NO_FAIL(con.Query("INSERT INTO native_fact VALUES (NULL,7,'7')"));
	string condition;
	SECTION("inequality") {
		condition = "f.k<d.k";
	}
	SECTION("null-safe equality") {
		condition = "f.k IS NOT DISTINCT FROM d.k";
	}
	auto sql = "SELECT d.k,sum(f.v) FROM native_fact f JOIN native_dim d ON " + condition + " GROUP BY d.k ORDER BY 1";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	con.BeginTransaction();
	auto input = BindNativeAggregate(con, "sum(f.v)", condition);
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	CHECK(search.GetCandidateRecords().empty());
	if (!search.GetCandidateRecords().empty()) {
		auto selected = memo.ExtractLogicalPlan(search.GetCandidateRecords()[0].insertion.expression);
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown'"));
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(selected)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == expected->Collection().Count());
	}
	con.Rollback();
}
