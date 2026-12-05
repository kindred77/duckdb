#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/partial_aggregate_pushdown.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"

using namespace duckdb;

namespace {
struct AggregateCandidateInput {
	shared_ptr<Binder> binder;
	unique_ptr<LogicalOperator> plan;
};

AggregateCandidateInput BindAggregateCandidate(Connection &con, const string &aggregate) {
	Parser parser(*con.context);
	parser.ParseQuery("SELECT d.k," + aggregate + " FROM cbo_fact f JOIN cbo_dimension d ON f.k=d.k GROUP BY d.k");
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

void CreateAggregateCandidateTables(Connection &con) {
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_fact(k INTEGER, v INTEGER, s VARCHAR)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO cbo_fact VALUES (1,10,'10'),(1,20,'20'),(2,NULL,NULL),(99,100,'bad')"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_dimension(k INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO cbo_dimension VALUES (1),(1),(2),(NULL)"));
}
} // namespace

TEST_CASE("CBO one-sided aggregate generation bypasses only profitability thresholds", "[cbo][cbo_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	CreateAggregateCandidateTables(con);
	con.BeginTransaction();
	auto legacy = BindAggregateCandidate(con, "sum(f.v)");
	Optimizer legacy_optimizer(*legacy.binder, *con.context);
	PartialAggregatePushdown legacy_pass(legacy_optimizer);
	legacy_pass.VisitOperator(legacy.plan);
	REQUIRE(legacy.plan->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);

	auto input = BindAggregateCandidate(con, "sum(f.v)");
	Optimizer optimizer(*input.binder, *con.context);
	PartialAggregatePushdown generator(optimizer);
	auto output_types = input.plan->types;
	REQUIRE(generator.TryGenerateSingleSideCandidate(input.plan));
	REQUIRE(input.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	REQUIRE(input.plan->types == output_types);
	REQUIRE(input.plan->children[0]->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);

	auto bindings = input.plan->GetColumnBindings();
	vector<BoundOrderByNode> orders;
	orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
	                    make_uniq<BoundColumnRefExpression>(output_types[0], bindings[0]));
	auto sorted = make_uniq<LogicalOrder>(std::move(orders));
	sorted->children.push_back(std::move(input.plan));
	sorted->ResolveOperatorTypes();
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown'"));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(sorted)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->GetTypes() == output_types);
	REQUIRE(CHECK_COLUMN(result, 0, {1, 2}));
	REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(1, 0), Value::HUGEINT(60)));
	REQUIRE(result->Collection().GetValue(1, 1).IsNull());
	con.Rollback();
}

TEST_CASE("CBO one-sided aggregate generation retains native semantic barriers", "[cbo][cbo_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	CreateAggregateCandidateTables(con);
	con.BeginTransaction();
	for (const auto &aggregate : {"sum(DISTINCT f.v)", "sum(f.v) FILTER (WHERE f.k=1)", "list(f.v ORDER BY f.v)",
	                              "sum(f.v+random())", "sum(CAST(f.s AS INTEGER))"}) {
		INFO(aggregate);
		auto input = BindAggregateCandidate(con, aggregate);
		Optimizer optimizer(*input.binder, *con.context);
		PartialAggregatePushdown generator(optimizer);
		auto bindings = input.plan->GetColumnBindings();
		REQUIRE_FALSE(generator.TryGenerateSingleSideCandidate(input.plan));
		REQUIRE(input.plan->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
		REQUIRE(input.plan->GetColumnBindings() == bindings);
	}
	con.Rollback();
}

TEST_CASE("CBO aggregate candidate generation respects the native optimizer option", "[cbo][cbo_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	CreateAggregateCandidateTables(con);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown'"));
	con.BeginTransaction();
	auto input = BindAggregateCandidate(con, "sum(f.v)");
	Optimizer optimizer(*input.binder, *con.context);
	PartialAggregatePushdown generator(optimizer);
	REQUIRE_FALSE(generator.TryGenerateSingleSideCandidate(input.plan));
	REQUIRE(input.plan->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
	con.Rollback();
}
