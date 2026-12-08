#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/join_order/query_graph_manager.hpp"
#include "duckdb/optimizer/join_order/query_graph.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_extractor.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"

using namespace duckdb;

namespace {
const string JOIN_SQL =
    "SELECT a.k,a.v,b.k,b.v,c.k,c.v FROM cbo_ja a JOIN cbo_jb b ON a.k=b.k JOIN cbo_jc c ON b.k=c.k";

void JoinRuleTables(Connection &con) {
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE cbo_ja(k INTEGER,v VARCHAR); INSERT INTO cbo_ja VALUES (1,'a'),(1,'x'),(2,'b'),(NULL,'n')"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE cbo_jb(k INTEGER,v VARCHAR); INSERT INTO cbo_jb VALUES (1,'B'),(1,'D'),(3,'Z')"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE cbo_jc(k INTEGER,v VARCHAR); INSERT INTO cbo_jc VALUES (1,'C'),(NULL,'N')"));
}

unique_ptr<LogicalOperator> JoinRuleInput(Planner &planner, Connection &con, const string &sql = JOIN_SQL) {
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	plan->ResolveOperatorTypes();
	return plan;
}
} // namespace

TEST_CASE("CBO native query-graph preparation retains the input and builds enumeration edges",
          "[cbo][cbo_join_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto plan = JoinRuleInput(planner, con);
	auto bindings = plan->GetColumnBindings();
	QueryGraphManager graph(*con.context);
	RelationStatsExtractor extractor(*con.context);
	REQUIRE(graph.BuildForEnumeration(extractor, *plan));
	REQUIRE(graph.relation_manager.NumRelations() == 3);
	REQUIRE(plan->GetColumnBindings() == bindings);
	auto &left = graph.set_manager.GetJoinRelation(RelationIndex(0));
	auto &right = graph.set_manager.GetJoinRelation(RelationIndex(1));
	REQUIRE_FALSE(graph.GetQueryGraphEdges().GetConnections(left, right).empty());
	con.Rollback();
}

TEST_CASE("CBO native query graph submits multiple executable join orders", "[cbo][cbo_join_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	string sql = JOIN_SQL;
	idx_t expected_rows = 4;
	bool compound = false;
	SECTION("chain predicates") {
	}
	SECTION("a compound predicate becomes a residual filter") {
		sql = "SELECT a.k,a.v,b.k,b.v,c.k,c.v FROM cbo_ja a JOIN cbo_jb b ON a.k<>b.k "
		      "JOIN cbo_jc c ON b.k=c.k AND coalesce(a.k,b.k)=c.k";
		expected_rows = 0;
		compound = true;
	}
	auto expected = con.Query(sql + " ORDER BY ALL");
	REQUIRE_NO_FAIL(*expected);
	REQUIRE(expected->Collection().Count() == expected_rows);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto plan = JoinRuleInput(planner, con, sql);
	auto outputs = plan->GetColumnBindings();
	auto types = plan->types;
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto original = memo.GetLogicalGroupExpressions(root)[0];
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	SearchBudget budget(*con.context, 300000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	auto alternatives = memo.GetLogicalGroupExpressions(root);
	REQUIRE(alternatives.size() >= 4);
	REQUIRE(alternatives[0] == original);
	if (compound) {
		bool residual = false;
		for (auto expression : alternatives) {
			residual |= memo.GetOperatorSnapshot(expression).GetOperator().type == LogicalOperatorType::LOGICAL_FILTER;
		}
		REQUIRE(residual);
	}
	idx_t scans = 0;
	for (idx_t e = 0; e < memo.GetExpressionCount(); e++) {
		if (!memo.IsLogicalExpression(GroupExpressionId(e))) {
			continue;
		}
		scans += memo.GetOperatorSnapshot(GroupExpressionId(e)).GetOperator().type == LogicalOperatorType::LOGICAL_GET;
	}
	REQUIRE(scans == 3);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='join_order'"));
	for (auto expression : alternatives) {
		auto mapping = memo.GetGroupSlotMapping(root, memo.GetExpressionGroup(expression));
		auto selected = memo.ExtractLogicalPlan(expression, *planner.binder, budget);
		auto actual_bindings = selected->GetColumnBindings();
		vector<unique_ptr<Expression>> columns;
		for (idx_t i = 0; i < outputs.size(); i++) {
			REQUIRE(mapping[i] < actual_bindings.size());
			columns.push_back(make_uniq<BoundColumnRefExpression>(types[i], actual_bindings[mapping[i]]));
		}
		auto projection = make_uniq<LogicalProjection>(planner.binder->GenerateTableIndex(), std::move(columns));
		projection->children.push_back(std::move(selected));
		projection->ResolveOperatorTypes();
		vector<BoundOrderByNode> orders;
		auto projected = projection->GetColumnBindings();
		for (idx_t i = 0; i < projected.size(); i++) {
			orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
			                    make_uniq<BoundColumnRefExpression>(types[i], projected[i]));
		}
		auto sorted = make_uniq<LogicalOrder>(std::move(orders));
		sorted->children.push_back(std::move(projection));
		sorted->ResolveOperatorTypes();
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(sorted)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->GetTypes() == expected->GetTypes());
		REQUIRE(result->Collection().Count() == expected->Collection().Count());
		for (idx_t row = 0; row < result->Collection().Count(); row++) {
			for (idx_t col = 0; col < types.size(); col++) {
				REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                               expected->Collection().GetValue(col, row)));
			}
		}
	}
	con.Rollback();
}

TEST_CASE("CBO join generation preserves outer joins and respects disabled options", "[cbo][cbo_join_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	bool disabled = false;
	string sql = "SELECT * FROM cbo_ja a LEFT JOIN cbo_jb b ON a.k=b.k";
	SECTION("outer join boundary") {
	}
	SECTION("join ordering disabled") {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='join_order'"));
		disabled = true;
		sql = JOIN_SQL;
	}
	con.BeginTransaction();
	Planner planner(*con.context);
	auto input = JoinRuleInput(planner, con, sql);
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	SearchBudget budget(*con.context, disabled ? 0 : 1000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
	REQUIRE(search.GetCandidateRecords().empty());
	con.Rollback();
}

TEST_CASE("CBO join enumeration keeps budget exhaustion distinct from query cancellation", "[cbo][cbo_join_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto input = JoinRuleInput(planner, con);
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	auto version = memo.GetVersion();
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	SearchBudget budget(*con.context, 1);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::BUDGET_EXHAUSTED);
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
	con.Interrupt();
	REQUIRE_THROWS_WITH(search.Explore(), Catch::Contains("Interrupted!"));
	con.Rollback();
}
