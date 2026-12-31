#include "catch.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/partial_aggregate_pushdown.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_delim_get.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_subquery_expression.hpp"

using namespace duckdb;

namespace {
struct AggregateCandidateInput {
	shared_ptr<Binder> binder;
	unique_ptr<LogicalOperator> plan;
};

AggregateCandidateInput BindAggregateCandidate(Connection &con, const string &aggregate,
                                               const string &input = "cbo_fact f JOIN cbo_dimension d",
                                               const string &groups = "d.k", const string &condition = "f.k=d.k") {
	Parser parser(*con.context);
	parser.ParseQuery("SELECT d.k," + aggregate + " FROM " + input + " ON " + condition + " GROUP BY " + groups);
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

TEST_CASE("Partial aggregation rejects nonlocal inputs and preserves the original binding",
          "[cbo][cbo_aggregate][cbo_partial_delim]") {
	DuckDB db(nullptr);
	Connection con(db);
	CreateAggregateCandidateTables(con);
	con.BeginTransaction();
	const auto side = GENERATE(0, 1, 2);
	const auto both = GENERATE(false, true);
	CAPTURE(side, both);
	auto input = BindAggregateCandidate(con, "count(f.v)");
	Optimizer optimizer(*input.binder, *con.context);
	PartialAggregatePushdown generator(optimizer);
	auto generate = [&]() {
		return both ? generator.TryGenerateDoubleEagerCandidate(input.plan)
		            : generator.TryGenerateSingleSideCandidate(input.plan);
	};
	if (side < 2) {
		auto &child = input.plan->children.at(0)->children.at(side);
		auto scan = std::move(child);
		child = make_uniq<LogicalDelimGet>(scan->GetColumnBindings().at(0).table_index, scan->types);
		child->ResolveOperatorTypes();
		REQUIRE_FALSE(generate());
		child = std::move(scan);
	} else {
		auto &arg = input.plan->expressions.at(0)->Cast<BoundAggregateExpression>().GetChildrenMutable().at(0);
		auto original = std::move(arg);
		arg = original->Cast<BoundColumnRefExpression>().WithDepth(1);
		REQUIRE_FALSE(generate());
		arg = make_uniq<BoundReferenceExpression>(original->GetReturnType(), 0);
		REQUIRE_FALSE(generate());
		arg = make_uniq<BoundSubqueryExpression>(original->GetReturnType());
		REQUIRE_FALSE(generate());
		arg = std::move(original);
	}
	REQUIRE(generate());
	con.Rollback();
}

TEST_CASE("Rejected partial aggregate finalization keeps the original join reusable",
          "[cbo][cbo_aggregate][cbo_partial_rejection]") {
	DuckDB db(nullptr);
	Connection con(db);
	CreateAggregateCandidateTables(con);
	con.BeginTransaction();
	auto input = BindAggregateCandidate(con, "count(f.v),sum(f.v)");
	Optimizer optimizer(*input.binder, *con.context);
	PartialAggregatePushdown generator(optimizer);
	auto &measure = *input.plan->expressions.back();
	auto original_type = measure.GetReturnType();
	// Inject a mismatch between the required result and the exported state's finalizer.
	measure.SetReturnType(LogicalType::VARCHAR);
	REQUIRE_FALSE(generator.TryGenerateSingleSideCandidate(input.plan));
	auto &join = input.plan->children.at(0)->Cast<LogicalComparisonJoin>();
	REQUIRE(join.children.at(0));
	REQUIRE(join.children.at(1));
	measure.SetReturnType(original_type);
	REQUIRE(generator.TryGenerateSingleSideCandidate(input.plan));
	con.Rollback();
}

TEST_CASE("Double eager aggregation counts only inputs that repeat opposite states",
          "[cbo][cbo_aggregate][cbo_double_eager][cbo_eager_counts]") {
	DuckDB db(nullptr);
	Connection con(db);
	CreateAggregateCandidateTables(con);
	con.BeginTransaction();
	const string measures = GENERATE("sum(f.v)", "sum(d.k)", "count(*)", "sum(f.v),sum(d.k)");
	CAPTURE(measures);
	auto input = BindAggregateCandidate(con, measures);
	Optimizer optimizer(*input.binder, *con.context);
	PartialAggregatePushdown generator(optimizer);
	REQUIRE(generator.TryGenerateDoubleEagerCandidate(input.plan));
	auto &upper = input.plan->children.at(0)->Cast<LogicalAggregate>();
	auto &join = *upper.children.at(0);
	REQUIRE(join.children.size() == 2);
	const idx_t expected = measures == "sum(f.v),sum(d.k)" ? 2 : 1;
	for (auto &child : join.children) {
		auto &lower = child->Cast<LogicalAggregate>();
		CHECK(lower.expressions.size() == expected);
	}
	con.Rollback();
}

TEST_CASE("Partial aggregate multiplicity respects disabled column pruning", "[cbo][cbo_aggregate][cbo_eager_counts]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=false;"
	                          "CREATE TABLE facts AS SELECT 0 k, 0 g, 1 i FROM range(128);"
	                          "CREATE TABLE copies AS SELECT 0 k FROM range(3)"));
	// The extra COUNT enables clustered updates when the CASE folds to a constant.
	for (bool prune : {true, false}) {
		CAPTURE(prune);
		REQUIRE_NO_FAIL(con.Query(prune ? "SET disabled_optimizers=''" : "SET disabled_optimizers='unused_columns'"));
		auto result = con.Query("SELECT g, sum(CASE WHEN i=1 THEN 0.1::DOUBLE ELSE 0.2::DOUBLE END) s "
		                        "FROM facts JOIN copies USING(k) GROUP BY g HAVING s>38.4::DOUBLE");
		REQUIRE_NO_FAIL(*result);
		CHECK(result->RowCount() == (prune ? 0 : 1));
	}
}

TEST_CASE("CBO one-sided aggregate generation bypasses only profitability thresholds", "[cbo][cbo_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	CreateAggregateCandidateTables(con);
	con.BeginTransaction();
	const string expression = GENERATE("sum(f.v)", "sum(f.v) FILTER (WHERE f.k=1)");
	CAPTURE(expression);
	auto legacy = BindAggregateCandidate(con, expression);
	Optimizer legacy_optimizer(*legacy.binder, *con.context);
	PartialAggregatePushdown legacy_pass(legacy_optimizer);
	legacy_pass.VisitOperator(legacy.plan);
	REQUIRE(legacy.plan->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);

	auto input = BindAggregateCandidate(con, expression);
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

TEST_CASE("Partial aggregation keeps a reversed dimension expression on a repeated join key",
          "[cbo][cbo_aggregate][cbo_pushdown_keys]") {
	DuckDB db(nullptr);
	Connection con(db);
	CreateAggregateCandidateTables(con);
	con.BeginTransaction();
	const bool fact_first = GENERATE(true, false);
	const string source = fact_first ? "cbo_fact f JOIN cbo_dimension d" : "cbo_dimension d JOIN cbo_fact f";
	auto input = BindAggregateCandidate(con, "sum(f.v)", source, "d.k", "f.k=d.k AND f.k=d.k%10");
	auto &join = input.plan->children.at(0)->Cast<LogicalComparisonJoin>();
	REQUIRE(join.conditions.size() == 2);
	auto &key = join.conditions.back();
	std::swap(key.LeftReference(), key.RightReference());
	Optimizer optimizer(*input.binder, *con.context);
	PartialAggregatePushdown generator(optimizer);
	REQUIRE_FALSE(generator.TryGenerateDoubleEagerCandidate(input.plan));
	REQUIRE(generator.TryGenerateSingleSideCandidate(input.plan));
	auto &rewritten = input.plan->children.at(0)->children.at(0)->Cast<LogicalComparisonJoin>();
	REQUIRE(rewritten.conditions.size() == 2);
	auto &lower = rewritten.children.at(fact_first ? 0 : 1)->Cast<LogicalAggregate>();
	REQUIRE(lower.groups.size() == 1);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown'"));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(input.plan)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->RowCount() == 2);
	for (idx_t row = 0; row < result->RowCount(); row++) {
		auto group = result->Collection().GetValue(0, row);
		auto sum = result->Collection().GetValue(1, row);
		CHECK(
		    Value::NotDistinctFrom(sum, group == Value::INTEGER(1) ? Value::HUGEINT(60) : Value(LogicalType::HUGEINT)));
	}
	con.Rollback();
}

TEST_CASE("CBO one-sided partial aggregation preserves duplicate grouping sets and empty totals",
          "[cbo][cbo_aggregate][cbo_partial_sets]") {
	const auto empty = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	CreateAggregateCandidateTables(con);
	if (empty) {
		REQUIRE_NO_FAIL(con.Query("DELETE FROM cbo_dimension"));
	}
	con.BeginTransaction();
	const string join = "cbo_fact f JOIN cbo_dimension d";
	auto bind = [&]() {
		return BindAggregateCandidate(con, "sum(f.v),count(f.v)", join, "GROUPING SETS ((d.k),(),(d.k))");
	};
	auto eager = bind();
	Optimizer eager_optimizer(*eager.binder, *con.context);
	PartialAggregatePushdown eager_generator(eager_optimizer);
	REQUIRE_FALSE(eager_generator.TryGenerateDoubleEagerCandidate(eager.plan));
	auto input = bind();
	Optimizer optimizer(*input.binder, *con.context);
	PartialAggregatePushdown generator(optimizer);
	auto sets = input.plan->Cast<LogicalAggregate>().grouping_sets;
	REQUIRE(generator.TryGenerateSingleSideCandidate(input.plan));
	auto &upper = input.plan->children.at(0)->Cast<LogicalAggregate>();
	REQUIRE(upper.grouping_sets == sets);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown,grouping_sets'"));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(input.plan)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->RowCount() == (empty ? 1 : 5));
	idx_t totals = 0, ones = 0, twos = 0;
	for (idx_t row = 0; row < result->RowCount(); row++) {
		auto key = result->Collection().GetValue(0, row);
		auto sum = result->Collection().GetValue(1, row);
		auto count = result->Collection().GetValue(2, row);
		totals += key.IsNull();
		ones += !key.IsNull() && key == Value::INTEGER(1);
		twos += !key.IsNull() && key == Value::INTEGER(2);
		const bool has_values = !empty && (key.IsNull() || key == Value::INTEGER(1));
		CHECK(Value::NotDistinctFrom(sum, has_values ? Value::HUGEINT(60) : Value(LogicalType::HUGEINT)));
		CHECK(count == Value::BIGINT(has_values ? 4 : 0));
	}
	CHECK(totals == 1);
	CHECK(ones == (empty ? 0 : 2));
	CHECK(twos == (empty ? 0 : 2));
	con.Rollback();
}

TEST_CASE("CBO outer count candidate preserves unmatched owners and repeated keys", "[cbo][cbo_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	CreateAggregateCandidateTables(con);
	REQUIRE_NO_FAIL(con.Query("INSERT INTO cbo_dimension VALUES (3),(3)"));
	con.BeginTransaction();
	for (auto join : {"cbo_fact f RIGHT JOIN cbo_dimension d", "cbo_dimension d LEFT JOIN cbo_fact f"}) {
		for (bool star : {false, true}) {
			CAPTURE(join, star);
			auto input = BindAggregateCandidate(con, star ? "count(*)" : "count(f.v)", join);
			Optimizer optimizer(*input.binder, *con.context);
			PartialAggregatePushdown generator(optimizer);
			auto types = input.plan->types;
			REQUIRE(generator.TryGenerateSingleSideCandidate(input.plan));
			REQUIRE(input.plan->types == types);
			auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(input.plan)));
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->GetTypes() == types);
			REQUIRE(result->RowCount() == 4);
			unordered_set<int32_t> seen;
			for (idx_t row = 0; row < 4; row++) {
				auto key = result->Collection().GetValue(0, row);
				auto k = key.IsNull() ? 0 : key.GetValue<int32_t>();
				REQUIRE(k >= 0);
				REQUIRE(k <= 3);
				REQUIRE(seen.insert(k).second);
				auto expected = k == 1 ? 4 : (star ? (k == 3 ? 2 : 1) : 0);
				CHECK(result->Collection().GetValue(1, row) == Value::BIGINT(expected));
			}
		}
	}
	con.Rollback();
}

TEST_CASE("CBO one-sided aggregate generation retains native semantic barriers", "[cbo][cbo_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	CreateAggregateCandidateTables(con);
	con.BeginTransaction();
	for (const auto &aggregate : {"sum(DISTINCT f.v)", "sum(f.v) FILTER (WHERE d.k=1)", "list(f.v ORDER BY f.v)",
	                              "sum(f.v+random())", "sum(CAST(f.s AS INTEGER))", "sum(f.v),grouping(d.k)"}) {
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
