#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"

using namespace duckdb;

namespace {
GroupId BindSelectedQuery(Connection &con, Memo &memo, const string &sql, shared_ptr<Binder> &binder) {
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	binder = planner.binder;
	return memo.InsertLogicalPlan(std::move(planner.plan));
}

idx_t SelectedPhysicalCount(const PhysicalOperator &op, PhysicalOperatorType type) {
	idx_t result = op.type == type;
	for (auto &child : op.children) {
		result += SelectedPhysicalCount(child, type);
	}
	return result;
}

const BestPlan &SelectedJoin(const Memo &memo, const BestPlan &plan) {
	if (!plan.enforcer &&
	    memo.GetOperatorSnapshot(plan.expression).GetOperator().type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		return plan;
	}
	for (auto &child : plan.children) {
		if (!child->enforcer && memo.GetOperatorSnapshot(child->expression).GetOperator().type ==
		                            LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			return *child;
		}
	}
	throw InternalException("Missing selected test join");
}
} // namespace

TEST_CASE("CBO full native selection constructs the actual searched join winner", "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_one(k INTEGER); INSERT INTO cs_one VALUES(1); "
	                          "CREATE TABLE cs_many(k INTEGER); INSERT INTO cs_many SELECT i FROM range(32) t(i)"));
	con.BeginTransaction();
	for (auto table : {string("cs_one"), string("cs_many")}) {
		Memo memo;
		shared_ptr<Binder> binder;
		auto root =
		    BindSelectedQuery(con, memo, "SELECT a.k,b.k FROM " + table + " a JOIN " + table + " b ON a.k=b.k", binder);
		SearchBudget budget(*con.context, 200000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		auto implementation = provider.GetRecipe(SelectedJoin(memo, *result.best).implementation).implementation;
		auto selected = NativePlanSelection::Extract(memo, root, *result.best, provider, budget, *binder);
		REQUIRE(selected.logical);
		REQUIRE(selected.logical->types == vector<LogicalType> {LogicalType::INTEGER, LogicalType::INTEGER});
		auto physical = NativePhysicalPlanBuilder::Plan(*con.context, std::move(selected.logical), selected.recipes);
		auto expected = implementation == NativePhysicalImplementation::HASH_JOIN
		                    ? PhysicalOperatorType::HASH_JOIN
		                    : PhysicalOperatorType::NESTED_LOOP_JOIN;
		REQUIRE(SelectedPhysicalCount(physical->Root(), expected) == 1);
		REQUIRE(SelectedPhysicalCount(physical->Root(), expected == PhysicalOperatorType::HASH_JOIN
		                                                    ? PhysicalOperatorType::NESTED_LOOP_JOIN
		                                                    : PhysicalOperatorType::HASH_JOIN) == 0);
	}
	con.Rollback();
}

TEST_CASE("CBO selected sort enforcer extracts and builds with zero optional quota", "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	auto root = BindSelectedQuery(con, memo, "SELECT 42 x", binder);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	required.order.keys = {{0, OrderType::DESCENDING, OrderByNullType::NULLS_FIRST, ""}};
	required.order.scope = PropertyScope::GLOBAL;
	SearchEngine engine(memo, statistics, budget, provider);
	auto best = engine.CreateIncumbent(root, required);
	REQUIRE(best);
	REQUIRE(best->enforcer);
	auto selected = NativePlanSelection::Extract(memo, root, *best, provider, budget, *binder);
	REQUIRE(selected.logical->type == LogicalOperatorType::LOGICAL_ORDER_BY);
	REQUIRE(budget.GetConsumedWork() == 0);
	auto physical = NativePhysicalPlanBuilder::Plan(*con.context, std::move(selected.logical), selected.recipes);
	REQUIRE(SelectedPhysicalCount(physical->Root(), PhysicalOperatorType::ORDER_BY) == 1);
	con.Rollback();
}

TEST_CASE("CBO extraction rejects a selection registered by another native provider", "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	auto root = BindSelectedQuery(con, memo, "SELECT 42 x", binder);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider first(*con.context, memo, statistics);
	NativePhysicalCandidateProvider other(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = first.GetOutputColumns(root, budget);
	SearchEngine first_engine(memo, statistics, budget, first);
	SearchEngine other_engine(memo, statistics, budget, other);
	auto best = first_engine.CreateIncumbent(root, required);
	REQUIRE(best);
	REQUIRE(other_engine.CreateIncumbent(root, required));
	REQUIRE_THROWS_WITH(NativePlanSelection::Extract(memo, root, *best, other, budget, *binder),
	                    Catch::Contains("provider"));
	con.Rollback();
}

TEST_CASE("CBO selected enforcer and root layout respect typed group aliases", "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	auto root = BindSelectedQuery(con, memo, "SELECT 7::INTEGER a,'z'::VARCHAR b", binder);
	auto alias = BindSelectedQuery(con, memo, "SELECT 'z'::VARCHAR b,7::INTEGER a", binder);
	memo.MergeGroups(root, alias, {1, 0});
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	required.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
	required.order.scope = PropertyScope::GLOBAL;
	SearchEngine engine(memo, statistics, budget, provider);
	auto best = engine.CreateIncumbent(root, required);
	REQUIRE(best);
	auto selected = NativePlanSelection::Extract(memo, alias, *best, provider, budget, *binder);
	REQUIRE(selected.logical->type == LogicalOperatorType::LOGICAL_PROJECTION);
	REQUIRE(selected.logical->types == vector<LogicalType> {LogicalType::VARCHAR, LogicalType::INTEGER});
	auto &order = selected.logical->children[0]->Cast<LogicalOrder>();
	REQUIRE(order.orders[0].expression->GetReturnType() == LogicalType::INTEGER);
	REQUIRE(order.orders[0].expression->Cast<BoundColumnRefExpression>().Binding() ==
	        order.children[0]->GetColumnBindings()[0]);
	auto physical = NativePhysicalPlanBuilder::Plan(*con.context, std::move(selected.logical), selected.recipes);
	REQUIRE(physical->Root().GetTypes() == vector<LogicalType> {LogicalType::VARCHAR, LogicalType::INTEGER});
	REQUIRE(SelectedPhysicalCount(physical->Root(), PhysicalOperatorType::ORDER_BY) == 1);
	REQUIRE(budget.GetConsumedWork() == 0);
	con.Rollback();
}

TEST_CASE("CBO logical inspection does not run final native dependency callbacks", "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_dependency(k INTEGER)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k FROM cs_dependency");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	reference<LogicalOperator> get(*planner.plan);
	while (get.get().type != LogicalOperatorType::LOGICAL_GET) {
		get = *get.get().children[0];
	}
	get.get().Cast<LogicalGet>().function.dependency = [](LogicalDependencyList &, const FunctionData *) {
		throw InvalidInputException("selected dependency callback");
	};
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto best = engine.CreateIncumbent(root, required);
	REQUIRE(best);
	auto selected = NativePlanSelection::Extract(memo, root, *best, provider, budget, *planner.binder);
	REQUIRE(selected.logical);
	REQUIRE_THROWS_WITH(NativePhysicalPlanBuilder::Plan(*con.context, std::move(selected.logical), selected.recipes),
	                    Catch::Contains("selected dependency callback"));
	con.Rollback();
}

TEST_CASE("CBO native selection rejects malformed or stale graphs and preserves cancellation",
          "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	auto root = BindSelectedQuery(con, memo, "SELECT 42 x", binder);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto best = engine.CreateIncumbent(root, required);
	REQUIRE(best);
	auto malformed = *best;
	malformed.children.clear();
	REQUIRE_THROWS_WITH(NativePlanSelection::Extract(memo, root, malformed, provider, budget, *binder),
	                    Catch::Contains("child arity"));
	BindSelectedQuery(con, memo, "SELECT 99 x", binder);
	REQUIRE_THROWS_WITH(NativePlanSelection::Extract(memo, root, *best, provider, budget, *binder),
	                    Catch::Contains("provider"));
	con.Interrupt();
	REQUIRE_THROWS_WITH(NativePlanSelection::Extract(memo, root, *best, provider, budget, *binder),
	                    Catch::Contains("Interrupted!"));
	con.Rollback();
}

TEST_CASE("CBO searched native graphs execute after Memo and Binder destruction", "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE cs_exec(k INTEGER,v INTEGER,p INTEGER[]); "
	              "INSERT INTO cs_exec VALUES(1,10,[1,NULL]),(1,20,[]),(2,NULL,NULL),(3,7,[3]),(NULL,9,[NULL]); "
	              "CREATE TABLE cs_dim(k INTEGER); INSERT INTO cs_dim VALUES(1),(1),(2),(3),(NULL)"));
	const vector<string> queries {
	    "SELECT a.k,a.p FROM cs_exec a JOIN cs_dim b ON a.k=b.k ORDER BY a.k,a.p NULLS LAST LIMIT 4",
	    "SELECT a.k,sum(a.v) total FROM cs_exec a JOIN cs_dim b ON a.k=b.k "
	    "WHERE a.k<3 GROUP BY a.k ORDER BY a.k LIMIT 2",
	    "SELECT k,p FROM cs_exec", "SELECT k,p,p p_again FROM cs_exec"};
	for (idx_t query = 0; query < queries.size(); query++) {
		const auto &sql = queries[query];
		CAPTURE(sql);
		const bool enforce = query >= 2;
		auto expected = con.Query(sql + (enforce ? " ORDER BY k DESC NULLS FIRST,p ASC NULLS LAST" : ""));
		REQUIRE_NO_FAIL(*expected);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		optional_ptr<PhysicalOperator> selected_root;
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			SearchBudget budget(*con.context, query == 2 ? 0 : 200000);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			if (enforce) {
				required.order.keys = {{0, OrderType::DESCENDING, OrderByNullType::NULLS_FIRST, ""},
				                       {1, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
				required.order.scope = PropertyScope::GLOBAL;
			}
			SearchEngine engine(memo, statistics, budget, provider);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			auto selected = NativePlanSelection::Extract(memo, root, *result.best, provider, budget, *planner.binder);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan =
			    NativePhysicalPlanBuilder::Plan(*con.context, std::move(selected.logical), selected.recipes);
			owner.names = planner.names;
			owner.types = planner.types;
			owner.properties = planner.properties;
			selected_root = owner.physical_plan->Root();
			if (enforce) {
				REQUIRE(SelectedPhysicalCount(*selected_root, PhysicalOperatorType::ORDER_BY) == 1);
				if (query == 2) {
					REQUIRE(budget.GetConsumedWork() == 0);
				} else {
					REQUIRE_FALSE(result.best->enforcer);
					REQUIRE(result.best->children.size() == 1);
					REQUIRE(result.best->children[0]->enforcer);
				}
			}
		}
		con.Commit();
		idx_t collections = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			collections++;
			REQUIRE(&data.physical_plan->Root() == selected_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 3; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->GetTypes() == expected->GetTypes());
			REQUIRE(result->GetNames() == expected->GetNames());
			REQUIRE(result->Collection().Count() == expected->Collection().Count());
			for (idx_t row = 0; row < result->Collection().Count(); row++) {
				for (idx_t col = 0; col < result->ColumnCount(); col++) {
					REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
					                               expected->Collection().GetValue(col, row)));
				}
			}
		}
		config.get_result_collector = nullptr;
		REQUIRE(collections == 3);
	}
}

TEST_CASE("CBO final extraction callbacks preserve output types and the immutable Memo", "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	auto root = BindSelectedQuery(con, memo, "SELECT 42 x", binder);
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	MemoBinding binding;
	binding.group = root;
	binding.expression = expression;
	binding.memo_version = memo.GetVersion();
	binding.children.push_back({child, memo.GetRepresentativeExpressionId(child), memo.GetVersion(), {}});
	SearchBudget budget(*con.context, 0);
	REQUIRE_THROWS_WITH(NativeRuleFragment::ExtractLogicalPlan(
	                        memo, binding, budget, *binder,
	                        [](const MemoBinding &, unique_ptr<LogicalOperator> &node, const vector<idx_t> &) {
		                        if (!node->types.empty()) {
			                        node->types[0] = LogicalType::VARCHAR;
		                        }
	                        }),
	                    Catch::Contains("changed output types"));
	REQUIRE(memo.GetOperatorSnapshot(expression).GetOperator().types == vector<LogicalType> {LogicalType::INTEGER});
	auto unchanged = NativeRuleFragment::ExtractLogicalPlan(memo, binding, budget, *binder);
	REQUIRE(unchanged->types == vector<LogicalType> {LogicalType::INTEGER});
	REQUIRE(budget.GetConsumedWork() == 0);
	con.Rollback();
}

TEST_CASE("CBO selected collation enforcers execute native string ordering", "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_collation(s VARCHAR); "
	                          "INSERT INTO cs_collation VALUES ('Z'),('a'),('B'),('á'),(NULL),('a')"));
	for (auto collation : {string("nocase"), string("noaccent"), string("nocase.noaccent")}) {
		CAPTURE(collation);
		const string sql = "SELECT s FROM cs_collation";
		auto expected =
		    con.Query(sql + " ORDER BY s COLLATE " + collation + " DESC NULLS FIRST, s COLLATE \"binary\" ASC");
		REQUIRE_NO_FAIL(*expected);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		optional_ptr<PhysicalOperator> selected_root;
		con.BeginTransaction();
		{
			Memo memo;
			shared_ptr<Binder> binder;
			auto root = BindSelectedQuery(con, memo, sql, binder);
			SearchBudget budget(*con.context, 0);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			required.order.keys = {{0, OrderType::DESCENDING, OrderByNullType::NULLS_FIRST, collation},
			                       {0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, "binary"}};
			required.order.scope = PropertyScope::GLOBAL;
			SearchEngine engine(memo, statistics, budget, provider);
			auto best = engine.CreateIncumbent(root, required);
			REQUIRE(best);
			REQUIRE(best->enforcer);
			REQUIRE(best->properties.order.Satisfies(required.order));
			auto selected = NativePlanSelection::Extract(memo, root, *best, provider, budget, *binder);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan =
			    NativePhysicalPlanBuilder::Plan(*con.context, std::move(selected.logical), selected.recipes);
			owner.properties.always_require_rebind = false;
			selected_root = owner.physical_plan->Root();
			REQUIRE(budget.GetConsumedWork() == 0);
		}
		con.Commit();
		idx_t collections = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			collections++;
			REQUIRE(&data.physical_plan->Root() == selected_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 3; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().Count() == expected->Collection().Count());
			for (idx_t row = 0; row < result->Collection().Count(); row++) {
				CAPTURE(row, result->Collection().GetValue(0, row).ToString(),
				        expected->Collection().GetValue(0, row).ToString());
				REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(0, row),
				                               expected->Collection().GetValue(0, row)));
			}
		}
		config.get_result_collector = nullptr;
		REQUIRE(collections == 3);
	}
}

TEST_CASE("CBO selected enforcers preserve native normalized type ordering", "[cbo][cbo_plan_selection]") {
	const vector<pair<string, string>> inputs {
	    {"INTERVAL", "(INTERVAL '1 month'),(INTERVAL '31 days'),(NULL)"},
	    {"VARCHAR COLLATE nocase", "('B'),('a'),(NULL)"},
	    {"VARCHAR[]", "(['B']),(['a']),(NULL)"},
	    {"TIME WITH TIME ZONE", "(TIMETZ '12:00:00+01:00'),(TIMETZ '11:30:00+00:00'),(NULL)"},
	    {"BIT", "('01'),('1'),('00'),('0'),(NULL)"}};
	for (auto &input : inputs) {
		CAPTURE(input.first);
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("SET default_collation=nocase; CREATE TABLE cs_normalized(v " + input.first +
		                          "); INSERT INTO cs_normalized VALUES " + input.second));
		const string sql = "SELECT v FROM cs_normalized";
		auto expected = con.Query(sql + " ORDER BY v ASC NULLS LAST");
		REQUIRE_NO_FAIL(*expected);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		optional_ptr<PhysicalOperator> selected_root;
		con.BeginTransaction();
		{
			Memo memo;
			shared_ptr<Binder> binder;
			auto root = BindSelectedQuery(con, memo, sql, binder);
			SearchBudget budget(*con.context, 0);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			required.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
			required.order.scope = PropertyScope::GLOBAL;
			SearchEngine engine(memo, statistics, budget, provider);
			auto best = engine.CreateIncumbent(root, required);
			REQUIRE(best);
			REQUIRE(best->enforcer);
			REQUIRE(best->properties.order.Satisfies(required.order));
			auto selected = NativePlanSelection::Extract(memo, root, *best, provider, budget, *binder);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan =
			    NativePhysicalPlanBuilder::Plan(*con.context, std::move(selected.logical), selected.recipes);
			owner.properties.always_require_rebind = false;
			selected_root = owner.physical_plan->Root();
			REQUIRE(budget.GetConsumedWork() == 0);
		}
		con.Commit();
		idx_t collections = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			collections++;
			REQUIRE(&data.physical_plan->Root() == selected_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 3; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().Count() == expected->Collection().Count());
			for (idx_t row = 0; row < result->Collection().Count(); row++) {
				CAPTURE(row, result->Collection().GetValue(0, row).ToString(),
				        expected->Collection().GetValue(0, row).ToString());
				REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(0, row),
				                               expected->Collection().GetValue(0, row)));
			}
		}
		config.get_result_collector = nullptr;
		REQUIRE(collections == 3);
	}
}
