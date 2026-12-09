#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/optimizer/row_number_rewriter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/binder.hpp"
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
	auto original = memo.GetLogicalGroupExpressions(root)[0];
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 2);
	REQUIRE(memo.GetLogicalGroupExpressions(root)[0] == original);
	REQUIRE(search.GetCandidateRecords().size() == 1);
	idx_t scans = 0;
	for (idx_t e = 0; e < memo.GetExpressionCount(); e++) {
		if (!memo.IsLogicalExpression(GroupExpressionId(e))) {
			continue;
		}
		scans += memo.GetOperatorSnapshot(GroupExpressionId(e)).GetOperator().type == LogicalOperatorType::LOGICAL_GET;
	}
	REQUIRE(scans == 2);
	auto version = memo.GetVersion();
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(search.GetCandidateRecords().size() == 1);
	auto selected =
	    memo.ExtractLogicalPlan(search.GetCandidateRecords()[0].insertion.expression, *input.binder, budget);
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

TEST_CASE("CBO aggregate promise rejects ordered input before enumerating bindings",
          "[cbo][cbo_native_rules][cbo_rule_promise]") {
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	con.BeginTransaction();
	auto input = BindNativeAggregate(con, "sum(f.v)");
	input.plan->Cast<LogicalAggregate>().preserve_input_order = true;
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 0);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(memo.GetLogicalGroupExpressions(root)[0], RuleId(0)) == NativeRuleResult::COMPLETED);
	REQUIRE(budget.GetConsumedWork() == 0);
	REQUIRE_FALSE(budget.IsExhausted());
	REQUIRE(search.GetRuleTriggers().empty());
	REQUIRE(search.GetCandidateRecords().empty());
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
		REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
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
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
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
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
	auto copy = memo.CopyRepresentativePlan(root);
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
		auto selected =
		    memo.ExtractLogicalPlan(search.GetCandidateRecords()[0].insertion.expression, *input.binder, budget);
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
		auto selected =
		    memo.ExtractLogicalPlan(search.GetCandidateRecords()[0].insertion.expression, *input.binder, budget);
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown'"));
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(selected)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == expected->Collection().Count());
	}
	con.Rollback();
}

TEST_CASE("CBO native row-number scan proof preserves values and rejects ordinary schema changes",
          "[cbo][cbo_row_number_proof]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE rn_proof(i INTEGER,s VARCHAR); INSERT INTO rn_proof VALUES (5,'x'),(NULL,'y'),(8,NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT s,i,row_number() OVER () FROM rn_proof");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type != LogicalOperatorType::LOGICAL_WINDOW) {
		REQUIRE(plan->children.size() == 1);
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto window = memo.GetRepresentativeExpressionId(root);
	auto get = memo.GetRepresentativeExpressionId(memo.GetChildGroups(window)[0]);
	auto version = memo.GetVersion();
	auto expression_count = memo.GetExpressionCount();
	SECTION("approved bounded native rewrite executes with the original output layout") {
		auto candidate =
		    NativeCandidatePlan::CreateRowNumberScan(memo, window, get, planner.binder->GenerateTableIndex());
		REQUIRE(candidate);
		REQUIRE(candidate->GetExpressionCount() == 2);
		auto result = memo.InsertEquivalentPlan(root, std::move(*candidate));
		REQUIRE(result);
		SearchBudget budget(*con.context, 0);
		auto selected = memo.ExtractLogicalPlan(result->expression, *planner.binder, budget);
		REQUIRE(selected->type == LogicalOperatorType::LOGICAL_PROJECTION);
		REQUIRE(selected->children[0]->type == LogicalOperatorType::LOGICAL_GET);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(selected)));
		REQUIRE_NO_FAIL(*actual);
		const auto &source_types = memo.GetOperatorSnapshot(window).GetOperator().types;
		const idx_t integers = source_types[0] == LogicalType::INTEGER ? 0 : 1;
		REQUIRE(CHECK_COLUMN(actual, integers, {5, Value(), 8}));
		REQUIRE(CHECK_COLUMN(actual, 1 - integers, {"x", "y", Value()}));
		REQUIRE(CHECK_COLUMN(actual, 2, {1, 2, 3}));
	}
	SECTION("partial insertion rolls back source occurrence and layout changes") {
		auto candidate =
		    NativeCandidatePlan::CreateRowNumberScan(memo, window, get, planner.binder->GenerateTableIndex());
		REQUIRE(candidate);
		idx_t calls = 0;
		REQUIRE_FALSE(memo.InsertEquivalentPlan(root, std::move(*candidate), {}, [&]() { return calls++ == 0; }));
		REQUIRE(calls == 2);
		REQUIRE(memo.GetVersion() == version);
		REQUIRE(memo.GetExpressionCount() == expression_count);
	}
	SECTION("the proof cannot be transferred to another Memo") {
		auto candidate =
		    NativeCandidatePlan::CreateRowNumberScan(memo, window, get, planner.binder->GenerateTableIndex());
		REQUIRE(candidate);
		Memo other;
		auto target = other.InsertLogicalPlan(memo.CopyRepresentativePlan(root));
		auto other_version = other.GetVersion();
		REQUIRE_THROWS_WITH(other.InsertEquivalentPlan(target, std::move(*candidate)),
		                    Catch::Contains("different Memo"));
		REQUIRE(other.GetVersion() == other_version);
	}
	SECTION("a changed root expression invalidates the native proof") {
		auto candidate =
		    NativeCandidatePlan::CreateRowNumberScan(memo, window, get, planner.binder->GenerateTableIndex());
		REQUIRE(candidate);
		candidate->GetRootSnapshot().GetOperator().expressions.back()->SetReturnType(LogicalType::VARCHAR);
		REQUIRE_THROWS_WITH(memo.InsertEquivalentPlan(root, std::move(*candidate)), Catch::Contains("native rewrite"));
		REQUIRE(memo.GetVersion() == version);
		REQUIRE(memo.GetExpressionCount() == expression_count);
	}
	SECTION("interrupting proof replay leaves the Memo unchanged") {
		auto candidate =
		    NativeCandidatePlan::CreateRowNumberScan(memo, window, get, planner.binder->GenerateTableIndex());
		REQUIRE(candidate);
		REQUIRE_THROWS_MATCHES(
		    memo.InsertEquivalentPlan(root, std::move(*candidate), {}, {}, []() { throw InterruptException(); }),
		    std::exception, ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
		REQUIRE(memo.GetVersion() == version);
		REQUIRE(memo.GetExpressionCount() == expression_count);
	}
	SECTION("ordinary scan candidates cannot append the virtual output") {
		auto original = memo.CopyRepresentativePlan(root);
		RowNumberRewriter rewriter;
		auto rewritten = rewriter.Optimize(std::move(original));
		REQUIRE(rewritten->type == LogicalOperatorType::LOGICAL_GET);
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(rewritten));
		NativeCandidatePlan candidate;
		candidate.AddScanExpression(std::move(captured.snapshot), get);
		REQUIRE_THROWS_WITH(memo.InsertEquivalentPlan(root, std::move(candidate)), Catch::Contains("output layout"));
		REQUIRE(memo.GetVersion() == version);
		REQUIRE(memo.GetExpressionCount() == expression_count);
	}
	con.Rollback();
}

TEST_CASE("CBO row-number scan generation retains native semantic barriers", "[cbo][cbo_row_number_proof]") {
	const auto variant = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3), idx_t(4), idx_t(5));
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE rn_barrier(i INTEGER); INSERT INTO rn_barrier VALUES (1),(2),(NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	const string window = variant == 0 ? "PARTITION BY i" : variant == 1 ? "ORDER BY i" : "";
	parser.ParseQuery("SELECT i,row_number() OVER (" + window + ") FROM rn_barrier");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type != LogicalOperatorType::LOGICAL_WINDOW) {
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	auto &op = plan->Cast<LogicalWindow>();
	auto &get = op.children[0]->Cast<LogicalGet>();
	if (variant == 2) {
		op.partition_limit = optional_idx(1);
	} else if (variant == 3) {
		get.virtual_columns.erase(COLUMN_IDENTIFIER_ROW_NUMBER);
	} else if (variant == 4) {
		get.table_filters.PushFilter(ProjectionIndex(0), ExpressionFilter::CreateComparisonFilter(
		                                                     ExpressionType::COMPARE_GREATERTHAN, Value::INTEGER(1)));
	} else if (variant == 5) {
		op.expressions.push_back(op.expressions[0]->Copy());
	}
	REQUIRE_FALSE(RowNumberRewriter::CanRewrite(op, get));
	plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto source = memo.GetRepresentativeExpressionId(root);
	auto scan = memo.GetRepresentativeExpressionId(memo.GetChildGroups(source)[0]);
	REQUIRE_FALSE(NativeCandidatePlan::CreateRowNumberScan(memo, source, scan, planner.binder->GenerateTableIndex()));
	con.Rollback();
}

TEST_CASE("CBO row-number rules converge and respect disabled policy and zero work", "[cbo][cbo_row_number_rule]") {
	const auto mode = GENERATE(idx_t(0), idx_t(1), idx_t(2));
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE rn_rule(i INTEGER); INSERT INTO rn_rule VALUES (1),(2),(3)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT row_number() OVER () FROM rn_rule");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type != LogicalOperatorType::LOGICAL_WINDOW) {
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeRowNumberRules(registry);
	NativeRulePolicy policy;
	if (mode == 1) {
		policy.disabled.insert(OptimizerType::ROW_NUMBER_REWRITER);
	}
	SearchBudget budget(*con.context, mode == 2 ? 0 : 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry, policy);
	auto result = search.Explore();
	REQUIRE(result == (mode == 2 ? SchedulerResult::BUDGET_EXHAUSTED : SchedulerResult::COMPLETED));
	REQUIRE(search.GetCandidateRecords().size() == (mode == 0 ? 1 : 0));
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == (mode == 0 ? 2 : 1));
	if (mode == 0) {
		auto version = memo.GetVersion();
		REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
		REQUIRE(memo.GetVersion() == version);
	}
	con.Rollback();
}

TEST_CASE("CBO row-number scan proofs preserve projected and aliased output coordinates",
          "[cbo][cbo_row_number_proof]") {
	const auto alias = GENERATE(false, true);
	const auto scan_projection = GENERATE(false, true);
	CAPTURE(alias, scan_projection);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE rn_layout(i INTEGER,s VARCHAR,h INTEGER); INSERT INTO rn_layout VALUES "
	                          "(7,'a',10),(NULL,'b',20),(9,NULL,30)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT i,s,row_number() OVER () FROM rn_layout");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type != LogicalOperatorType::LOGICAL_WINDOW) {
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	auto &scan = plan->children[0]->Cast<LogicalGet>();
	if (scan_projection) {
		scan.AddColumnId(2);
		scan.projection_ids = {ProjectionIndex(1), ProjectionIndex(0)};
	}
	plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto window = memo.GetRepresentativeExpressionId(root);
	auto scan_group = memo.GetChildGroups(window)[0];
	auto get = memo.GetRepresentativeExpressionId(scan_group);
	vector<idx_t> mapping;
	if (alias) {
		auto sibling = memo.GetOperatorSnapshot(window).CopyOperatorWithoutChildren();
		sibling->Cast<LogicalWindow>().window_index = planner.binder->GenerateTableIndex();
		sibling->children.push_back(memo.GetOperatorSnapshot(get).CopyOperatorWithoutChildren());
		sibling->ResolveOperatorTypes();
		auto bindings = sibling->GetColumnBindings();
		vector<unique_ptr<Expression>> refs;
		for (auto index : {idx_t(1), idx_t(0), idx_t(2)}) {
			refs.push_back(make_uniq<BoundColumnRefExpression>(sibling->types[index], bindings[index]));
		}
		auto reordered = make_uniq<LogicalProjection>(planner.binder->GenerateTableIndex(), std::move(refs));
		reordered->children.push_back(std::move(sibling));
		reordered->ResolveOperatorTypes();
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(reordered));
		auto captured_window = NativeOperatorSnapshot::CaptureOperator(std::move(captured.children[0]));
		auto other = memo.InsertGroupExpression(std::move(captured_window.snapshot), {scan_group});
		auto permuted = memo.InsertGroupExpression(std::move(captured.snapshot), {other.group});
		memo.MergeGroups(permuted.group, root, {1, 0, 2});
		root = permuted.group;
		mapping = memo.GetGroupSlotMapping(root, memo.GetExpressionGroup(window));
	}
	auto candidate = NativeCandidatePlan::CreateRowNumberScan(memo, window, get, planner.binder->GenerateTableIndex());
	REQUIRE(candidate);
	auto inserted = memo.InsertEquivalentPlan(root, std::move(*candidate), std::move(mapping));
	REQUIRE(inserted);
	SearchBudget budget(*con.context, 0);
	auto selected = NativeRuleFragment::ExtractLogicalPlan(
	    memo, root,
	    [&](GroupId group) { return group == memo.ResolveGroup(root) ? inserted->expression : GroupExpressionId(); },
	    budget, *planner.binder);
	auto types = memo.GetOperatorSnapshot(window).GetOperator().types;
	if (alias) {
		std::swap(types[0], types[1]);
	}
	REQUIRE(selected->types == types);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(selected)));
	REQUIRE_NO_FAIL(*result);
	const idx_t integers = types[0] == LogicalType::INTEGER ? 0 : 1;
	REQUIRE(CHECK_COLUMN(result, integers, {7, Value(), 9}));
	REQUIRE(CHECK_COLUMN(result, 1 - integers, {"a", "b", Value()}));
	REQUIRE(CHECK_COLUMN(result, 2, {1, 2, 3}));
	con.Rollback();
}

TEST_CASE("CBO row-number native legality rejects a table function even with a virtual row number",
          "[cbo][cbo_row_number_proof]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT row_number() OVER () FROM range(3)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type != LogicalOperatorType::LOGICAL_WINDOW) {
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	auto &window = plan->Cast<LogicalWindow>();
	auto &get = window.children[0]->Cast<LogicalGet>();
	get.virtual_columns.emplace(COLUMN_IDENTIFIER_ROW_NUMBER, TableColumn("row_number", LogicalType::BIGINT));
	REQUIRE_FALSE(get.GetTable());
	REQUIRE_FALSE(RowNumberRewriter::CanRewrite(window, get));
	con.Rollback();
}

TEST_CASE("CBO row-number rule maps three-cycle output aliases in candidate-to-target direction",
          "[cbo][cbo_row_number_alias_cycle]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE rn_cycle(i INTEGER,s VARCHAR); INSERT INTO rn_cycle VALUES (7,'a'),(NULL,'b'),(9,NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT i,s,row_number() OVER () FROM rn_cycle");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type != LogicalOperatorType::LOGICAL_WINDOW) {
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	plan->ResolveOperatorTypes();
	Memo memo;
	auto original = memo.InsertLogicalPlan(std::move(plan));
	auto window = memo.GetRepresentativeExpressionId(original);
	auto scan_group = memo.GetChildGroups(window)[0];
	auto scan = memo.GetRepresentativeExpressionId(scan_group);
	auto sibling = memo.GetOperatorSnapshot(window).CopyOperatorWithoutChildren();
	sibling->Cast<LogicalWindow>().window_index = planner.binder->GenerateTableIndex();
	sibling->children.push_back(memo.GetOperatorSnapshot(scan).CopyOperatorWithoutChildren());
	sibling->ResolveOperatorTypes();
	auto bindings = sibling->GetColumnBindings();
	vector<unique_ptr<Expression>> refs;
	for (auto index : {idx_t(1), idx_t(2), idx_t(0)}) {
		refs.push_back(make_uniq<BoundColumnRefExpression>(sibling->types[index], bindings[index]));
	}
	auto reordered = make_uniq<LogicalProjection>(planner.binder->GenerateTableIndex(), std::move(refs));
	reordered->children.push_back(std::move(sibling));
	reordered->ResolveOperatorTypes();
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(reordered));
	auto captured_window = NativeOperatorSnapshot::CaptureOperator(std::move(captured.children[0]));
	auto other = memo.InsertGroupExpression(std::move(captured_window.snapshot), {scan_group});
	auto permuted = memo.InsertGroupExpression(std::move(captured.snapshot), {other.group});
	memo.MergeGroups(permuted.group, original, {2, 0, 1});
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeRowNumberRules(registry);
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE_FALSE(search.GetCandidateRecords().empty());
	GroupExpressionId selected_id;
	for (const auto &record : search.GetCandidateRecords()) {
		if (memo.ResolveGroup(record.target) == memo.ResolveGroup(permuted.group)) {
			selected_id = record.insertion.expression;
		}
	}
	REQUIRE(selected_id.IsValid());
	auto selected = NativeRuleFragment::ExtractLogicalPlan(
	    memo, permuted.group,
	    [&](GroupId group) { return group == memo.ResolveGroup(permuted.group) ? selected_id : GroupExpressionId(); },
	    budget, *planner.binder);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(selected)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {"a", "b", Value()}));
	REQUIRE(CHECK_COLUMN(result, 1, {1, 2, 3}));
	REQUIRE(CHECK_COLUMN(result, 2, {7, Value(), 9}));
	con.Rollback();
}
