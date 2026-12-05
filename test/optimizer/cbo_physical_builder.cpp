#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/execution/native_physical_plan_builder.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"

using namespace duckdb;

namespace {
unique_ptr<LogicalOperator> BindPhysicalQuery(Connection &con, const string &sql) {
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	return std::move(planner.plan);
}

void CollectPhysicalRecipes(LogicalOperator &op, vector<NativePhysicalPlanRecipe> &recipes,
                            NativePhysicalImplementation join, vector<idx_t> path = {}) {
	NativePhysicalImplementation implementation;
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_GET:
		implementation = NativePhysicalImplementation::TABLE_SCAN;
		break;
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		implementation = NativePhysicalImplementation::DUMMY_SCAN;
		break;
	case LogicalOperatorType::LOGICAL_PROJECTION:
		implementation = NativePhysicalImplementation::PROJECTION;
		break;
	case LogicalOperatorType::LOGICAL_FILTER:
		implementation = NativePhysicalImplementation::FILTER;
		break;
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		implementation = join;
		break;
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		implementation = op.Cast<LogicalAggregate>().groups.empty() ? NativePhysicalImplementation::UNGROUPED_AGGREGATE
		                                                            : NativePhysicalImplementation::HASH_AGGREGATE;
		break;
	case LogicalOperatorType::LOGICAL_ORDER_BY:
		implementation = NativePhysicalImplementation::ORDER;
		break;
	case LogicalOperatorType::LOGICAL_LIMIT:
		implementation = NativePhysicalImplementation::STREAMING_LIMIT;
		break;
	default:
		throw InternalException("Unexpected physical builder test operator");
	}
	recipes.push_back({path, implementation});
	for (idx_t i = 0; i < op.children.size(); i++) {
		auto child_path = path;
		child_path.push_back(i);
		CollectPhysicalRecipes(*op.children[i], recipes, join, std::move(child_path));
	}
}

optional_ptr<LogicalOperator> FindLogicalType(LogicalOperator &op, LogicalOperatorType type) {
	if (op.type == type) {
		return op;
	}
	for (auto &child : op.children) {
		auto result = FindLogicalType(*child, type);
		if (result) {
			return result;
		}
	}
	return nullptr;
}

optional_ptr<const PhysicalOperator> FindPhysicalType(const PhysicalOperator &op, PhysicalOperatorType type) {
	if (op.type == type) {
		return op;
	}
	for (auto &child : op.children) {
		auto result = FindPhysicalType(child, type);
		if (result) {
			return result;
		}
	}
	return nullptr;
}

idx_t CountPhysicalType(const PhysicalOperator &op, PhysicalOperatorType type) {
	idx_t count = op.type == type;
	for (auto &child : op.children) {
		count += CountPhysicalType(child.get(), type);
	}
	return count;
}
} // namespace

TEST_CASE("CBO builder constructs the fixed join algorithm without legacy reselection", "[cbo][cbo_physical_builder]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cb_left(k INTEGER,v VARCHAR); CREATE TABLE cb_right(k INTEGER)"));
	con.BeginTransaction();
	for (auto implementation :
	     {NativePhysicalImplementation::HASH_JOIN, NativePhysicalImplementation::NESTED_LOOP_JOIN}) {
		auto logical = BindPhysicalQuery(con, "SELECT a.v,b.k FROM cb_left a JOIN cb_right b ON a.k=b.k");
		auto join = FindLogicalType(*logical, LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
		REQUIRE(join);
		join->Cast<LogicalComparisonJoin>().left_projection_map = {ProjectionIndex(1)};
		vector<NativePhysicalPlanRecipe> recipes;
		CollectPhysicalRecipes(*logical, recipes, implementation);
		LogicalDependencyList dependencies;
		auto plan = NativePhysicalPlanBuilder::Plan(*con.context, std::move(logical), recipes, dependencies);
		REQUIRE(dependencies.Set().size() == 2);
		auto expected = implementation == NativePhysicalImplementation::HASH_JOIN
		                    ? PhysicalOperatorType::HASH_JOIN
		                    : PhysicalOperatorType::NESTED_LOOP_JOIN;
		REQUIRE(CountPhysicalType(plan->Root(), expected) == 1);
		auto physical_join = FindPhysicalType(plan->Root(), expected);
		REQUIRE(physical_join);
		REQUIRE(physical_join->children[0].get().GetTypes() ==
		        vector<LogicalType> {LogicalType::INTEGER, LogicalType::VARCHAR});
		REQUIRE(physical_join->children[1].get().GetTypes() == vector<LogicalType> {LogicalType::INTEGER});
		REQUIRE(plan->Root().GetTypes() == vector<LogicalType> {LogicalType::VARCHAR, LogicalType::INTEGER});
		plan->Root().Verify();
	}
	con.Rollback();
}

TEST_CASE("CBO builder rejects incomplete or mismatched recipes before construction", "[cbo][cbo_physical_builder]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto logical = BindPhysicalQuery(con, "SELECT 42");
	REQUIRE_THROWS_WITH(NativePhysicalPlanBuilder::Plan(*con.context, std::move(logical), {}),
	                    Catch::Contains("recipe"));
	logical = BindPhysicalQuery(con, "SELECT 42");
	vector<NativePhysicalPlanRecipe> recipes;
	CollectPhysicalRecipes(*logical, recipes, NativePhysicalImplementation::HASH_JOIN);
	recipes[0].implementation = NativePhysicalImplementation::HASH_JOIN;
	REQUIRE_THROWS_WITH(NativePhysicalPlanBuilder::Plan(*con.context, std::move(logical), recipes),
	                    Catch::Contains("implementation"));
	con.Rollback();
}

TEST_CASE("CBO fixed native graphs execute and reuse after binder destruction", "[cbo][cbo_physical_builder]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cb_exec_left(k INTEGER,v INTEGER,p INTEGER[]); "
	                          "INSERT INTO cb_exec_left VALUES(1,10,[1,NULL]),(1,20,[]),(2,NULL,NULL),(3,7,[3]); "
	                          "CREATE TABLE cb_exec_right(k INTEGER); "
	                          "INSERT INTO cb_exec_right VALUES(1),(1),(2),(3),(NULL)"));
	const vector<string> queries {
	    "SELECT a.k,a.p FROM cb_exec_left a JOIN cb_exec_right b ON a.k=b.k ORDER BY a.k,a.p NULLS LAST LIMIT 4",
	    "SELECT a.k,sum(a.v) total FROM cb_exec_left a JOIN cb_exec_right b ON a.k=b.k "
	    "WHERE a.k<3 GROUP BY a.k ORDER BY a.k LIMIT 2 OFFSET 0",
	    "SELECT sum(v) total FROM cb_exec_left WHERE k<3"};
	for (auto implementation :
	     {NativePhysicalImplementation::HASH_JOIN, NativePhysicalImplementation::NESTED_LOOP_JOIN}) {
		for (auto &sql : queries) {
			CAPTURE(sql, implementation);
			auto expected = con.Query(sql);
			REQUIRE_NO_FAIL(*expected);
			auto prepared = con.Prepare(sql);
			REQUIRE_FALSE(prepared->HasError());
			optional_ptr<PhysicalOperator> selected;
			con.BeginTransaction();
			{
				Parser parser(*con.context);
				parser.ParseQuery(sql);
				Planner planner(*con.context);
				planner.CreatePlan(std::move(parser.statements[0]));
				vector<NativePhysicalPlanRecipe> recipes;
				CollectPhysicalRecipes(*planner.plan, recipes, implementation);
				auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
				owner.physical_plan = NativePhysicalPlanBuilder::Plan(*con.context, std::move(planner.plan), recipes);
				owner.names = planner.names;
				owner.types = planner.types;
				// The legacy optimizer forces data-source prepares to rebind; use this bound tree's properties.
				owner.properties = planner.properties;
				selected = owner.physical_plan->Root();
			}
			con.Commit();
			idx_t collections = 0;
			auto &config = ClientConfig::GetConfig(*con.context);
			config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
				collections++;
				REQUIRE(&data.physical_plan->Root() == selected.get());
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
}

TEST_CASE("CBO fixed native builder rejects illegal join algorithms and paths", "[cbo][cbo_physical_builder]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cb_illegal_left(k INTEGER); CREATE TABLE cb_illegal_right(k INTEGER)"));
	con.BeginTransaction();
	auto logical = BindPhysicalQuery(con, "SELECT * FROM cb_illegal_left a JOIN cb_illegal_right b ON a.k<b.k");
	vector<NativePhysicalPlanRecipe> recipes;
	CollectPhysicalRecipes(*logical, recipes, NativePhysicalImplementation::HASH_JOIN);
	REQUIRE_THROWS_WITH(NativePhysicalPlanBuilder::Plan(*con.context, std::move(logical), recipes),
	                    Catch::Contains("requires equality"));
	logical = BindPhysicalQuery(con, "SELECT 42");
	recipes.clear();
	CollectPhysicalRecipes(*logical, recipes, NativePhysicalImplementation::HASH_JOIN);
	recipes.push_back(recipes[0]);
	REQUIRE_THROWS_WITH(NativePhysicalPlanBuilder::Plan(*con.context, std::move(logical), recipes),
	                    Catch::Contains("Duplicate"));
	logical = BindPhysicalQuery(con, "SELECT 42");
	recipes.pop_back();
	recipes.back().path = {99};
	REQUIRE_THROWS_WITH(NativePhysicalPlanBuilder::Plan(*con.context, std::move(logical), recipes),
	                    Catch::Contains("path"));
	con.Rollback();
}

TEST_CASE("CBO native builder validates all recipes before dependency callbacks", "[cbo][cbo_physical_builder]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cb_preflight(k INTEGER)"));
	con.BeginTransaction();
	auto logical = BindPhysicalQuery(con, "SELECT * FROM cb_preflight");
	auto get = FindLogicalType(*logical, LogicalOperatorType::LOGICAL_GET);
	REQUIRE(get);
	get->Cast<LogicalGet>().function.dependency = [](LogicalDependencyList &, const FunctionData *) {
		throw InvalidInputException("dependency callback must not run before validation");
	};
	vector<NativePhysicalPlanRecipe> recipes;
	CollectPhysicalRecipes(*logical, recipes, NativePhysicalImplementation::HASH_JOIN);
	recipes.pop_back();
	REQUIRE_THROWS_WITH(NativePhysicalPlanBuilder::Plan(*con.context, std::move(logical), recipes),
	                    Catch::Contains("Missing native physical recipe"));
	logical = BindPhysicalQuery(con, "SELECT 42");
	recipes.clear();
	CollectPhysicalRecipes(*logical, recipes, NativePhysicalImplementation::HASH_JOIN);
	con.Interrupt();
	REQUIRE_THROWS_WITH(NativePhysicalPlanBuilder::Plan(*con.context, std::move(logical), recipes),
	                    Catch::Contains("Interrupted!"));
	con.Rollback();
}

TEST_CASE("CBO native builder retains the native debug vector wrapper", "[cbo][cbo_physical_builder]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_verify_vector='dictionary_operator'"));
	con.BeginTransaction();
	auto logical = BindPhysicalQuery(con, "SELECT 42");
	vector<NativePhysicalPlanRecipe> recipes;
	CollectPhysicalRecipes(*logical, recipes, NativePhysicalImplementation::HASH_JOIN);
	auto plan = NativePhysicalPlanBuilder::Plan(*con.context, std::move(logical), recipes);
	REQUIRE(plan->Root().type == PhysicalOperatorType::VERIFY_VECTOR);
	REQUIRE(plan->Root().GetTypes() == vector<LogicalType> {LogicalType::INTEGER});
	con.Rollback();
}
