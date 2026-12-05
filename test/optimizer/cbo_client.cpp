#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/optimizer/cbo/cost_based_optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/execution/column_binding_resolver.hpp"
#include "duckdb/planner/logical_plan_verifier.hpp"

using namespace duckdb;

namespace {
idx_t client_dependency_calls = 0;

unique_ptr<LogicalOperator> ClientInspectLogicalPlan(Connection &con, const string &query) {
	unique_ptr<LogicalOperator> result;
	con.context->RunFunctionInTransaction([&]() {
		Parser parser(*con.context);
		parser.ParseQuery(query);
		REQUIRE(parser.statements.size() == 1);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizer optimizer(*planner.binder, *con.context);
		result = optimizer.OptimizeLogicalForInspection(std::move(planner.plan));
		LogicalPlanVerifier::Verify(*con.context, *result);
		result->ResolveOperatorTypes();
		ColumnBindingResolver resolver;
		resolver.VisitOperator(*result);
	});
	return result;
}
struct ClientOptimizerHookInfo : OptimizerExtensionInfo {
	idx_t calls = 0;
};

idx_t ClientPhysicalCount(const PhysicalOperator &op, PhysicalOperatorType type) {
	idx_t count = op.type == type;
	for (auto &child : op.children) {
		count += ClientPhysicalCount(child, type);
	}
	return count;
}
} // namespace

TEST_CASE("CBO development setting selects the actual client compiler before legacy RBO", "[cbo][cbo_client]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cc_one(k INTEGER); INSERT INTO cc_one VALUES(1)"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	idx_t nested = 0;
	idx_t hash = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		if (data.statement_type == StatementType::SELECT_STATEMENT) {
			nested = ClientPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::NESTED_LOOP_JOIN);
			hash = ClientPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::HASH_JOIN);
		}
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	auto result = con.Query("SELECT a.k first_key,b.k second_key FROM cc_one a JOIN cc_one b ON a.k=b.k");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(nested == 1);
	REQUIRE(hash == 0);
	REQUIRE(result->ColumnName(0) == "first_key");
	REQUIRE(result->ColumnName(1) == "second_key");
	REQUIRE_NO_FAIL(con.Query("SET debug_cbo_budget=0"));
	REQUIRE_NO_FAIL(con.Query("SELECT a.k,b.k FROM cc_one a JOIN cc_one b ON a.k=b.k"));
	REQUIRE(hash == 1);
	REQUIRE(nested == 0);
	config.get_result_collector = nullptr;
}

TEST_CASE("CBO client EXPLAIN reports the same selected physical algorithm", "[cbo][cbo_client]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cc_explain(k INTEGER); INSERT INTO cc_explain VALUES(1)"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	auto result = con.Query("EXPLAIN SELECT a.k,b.k FROM cc_explain a JOIN cc_explain b ON a.k=b.k");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Collection().Count() == 1);
	auto plan = result->Collection().GetValue(1, 0).ToString();
	INFO(plan);
	REQUIRE(plan.find("Nested Loop Join") != string::npos);
	REQUIRE(plan.find("Hash Join") == string::npos);
	REQUIRE(plan.find("~0 rows") == string::npos);
	REQUIRE_NO_FAIL(con.Query("EXPLAIN (SQL) SELECT a.k FROM cc_explain a JOIN cc_explain b ON a.k=b.k"));
	REQUIRE_NO_FAIL(con.Query("EXPLAIN ANALYZE SELECT a.k FROM cc_explain a JOIN cc_explain b ON a.k=b.k"));
}

TEST_CASE("CBO client cached PREPARE keeps the chosen algorithm and parameter values", "[cbo][cbo_client]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	REQUIRE_NO_FAIL(
	    con.Query("PREPARE cc_cached AS SELECT a.k,b.k FROM (SELECT 7 k) a JOIN (SELECT 7 k) b ON a.k=b.k"));
	idx_t nested = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		if (data.statement_type == StatementType::EXECUTE_STATEMENT) {
			nested = ClientPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::NESTED_LOOP_JOIN);
		}
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		REQUIRE_NO_FAIL(con.Query("EXECUTE cc_cached"));
		REQUIRE(nested == 1);
	}
	config.get_result_collector = nullptr;
	REQUIRE_NO_FAIL(con.Query("PREPARE cc_parameter AS SELECT $1::INTEGER+1 answer"));
	for (idx_t value : {2, 9, 41}) {
		auto result = con.Query("EXECUTE cc_parameter(" + std::to_string(value) + ")");
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().GetValue(0, 0) == Value::INTEGER(value + 1));
	}
}

TEST_CASE("CBO client rebinds data source prepares and supports logical inspection", "[cbo][cbo_client]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cc_rebind(k INTEGER); INSERT INTO cc_rebind VALUES(1)"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	REQUIRE_NO_FAIL(con.Query("PREPARE cc_data AS SELECT count(*) n FROM cc_rebind"));
	auto first = con.Query("EXECUTE cc_data");
	REQUIRE_NO_FAIL(*first);
	REQUIRE(first->Collection().GetValue(0, 0) == Value::BIGINT(1));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO cc_rebind VALUES(2),(3)"));
	auto next = con.Query("EXECUTE cc_data");
	REQUIRE_NO_FAIL(*next);
	REQUIRE(next->Collection().GetValue(0, 0) == Value::BIGINT(3));
	auto logical = ClientInspectLogicalPlan(con, "SELECT k FROM cc_rebind ORDER BY k LIMIT 2");
	REQUIRE(logical);
	REQUIRE(logical->types == vector<LogicalType> {LogicalType::INTEGER});
	REQUIRE_NO_FAIL(con.Query("SELECT row_number() OVER () FROM cc_rebind"));
}

TEST_CASE("CBO logical EXPLAIN and inspection avoid query physical construction", "[cbo][cbo_client]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cc_factory(k INTEGER); INSERT INTO cc_factory VALUES(1)"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	client_dependency_calls = 0;
	PlannerExtension extension;
	extension.post_bind_function = [](PlannerExtensionInput &, BoundStatement &statement) {
		if (!statement.plan) {
			return;
		}
		vector<reference<LogicalOperator>> pending {*statement.plan};
		while (!pending.empty()) {
			auto &node = pending.back().get();
			pending.pop_back();
			if (node.type == LogicalOperatorType::LOGICAL_GET) {
				node.Cast<LogicalGet>().function.dependency = [](LogicalDependencyList &, const FunctionData *) {
					client_dependency_calls++;
					throw InvalidInputException("client-selected factory failure");
				};
			}
			for (auto &child : node.children) {
				pending.emplace_back(*child);
			}
		}
	};
	PlannerExtension::Register(DBConfig::GetConfig(*con.context), std::move(extension));
	REQUIRE_NO_FAIL(con.Query("SET explain_output='optimized_only'"));
	REQUIRE_NO_FAIL(con.Query("EXPLAIN SELECT k FROM cc_factory"));
	REQUIRE_NO_FAIL(con.Query("EXPLAIN (SQL) SELECT k FROM cc_factory"));
	REQUIRE(ClientInspectLogicalPlan(con, "SELECT k FROM cc_factory"));
	REQUIRE(client_dependency_calls == 0);
	REQUIRE_NO_FAIL(con.Query("SET explain_output='physical_only'"));
	auto explain = con.Query("EXPLAIN SELECT k FROM cc_factory");
	REQUIRE(explain->HasError());
	REQUIRE(explain->GetError().find("client-selected factory failure") != string::npos);
	REQUIRE(client_dependency_calls == 1);
}

TEST_CASE("CBO client executes the jointly selected aggregate alternative", "[cbo][cbo_client]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cc_fact(k INTEGER,v INTEGER); "
	                          "INSERT INTO cc_fact SELECT i%10,i FROM range(1000) t(i); "
	                          "CREATE TABLE cc_dim(k INTEGER); INSERT INTO cc_dim SELECT i FROM range(10) t(i)"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	idx_t aggregates = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		if (data.statement_type == StatementType::SELECT_STATEMENT) {
			aggregates = ClientPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::HASH_GROUP_BY);
			aggregates += ClientPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::PERFECT_HASH_GROUP_BY);
		}
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	auto result = con.Query(
	    "SELECT d.k key_name,sum(f.v) total_name FROM cc_fact f JOIN cc_dim d ON f.k=d.k GROUP BY d.k ORDER BY d.k");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(aggregates >= 2);
	REQUIRE(result->GetTypes() == vector<LogicalType> {LogicalType::INTEGER, LogicalType::HUGEINT});
	REQUIRE(result->ColumnName(1) == "total_name");
	REQUIRE(result->Collection().GetValue(1, 0) == Value::HUGEINT(49500));
	config.get_result_collector = nullptr;
}

TEST_CASE("CBO client chooses the native extension path before entering search", "[cbo][cbo_client]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cc_hook(k INTEGER); INSERT INTO cc_hook VALUES(1)"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	auto info = make_shared_ptr<ClientOptimizerHookInfo>();
	OptimizerExtension extension;
	extension.optimizer_info = info;
	extension.optimize_function = [](OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &) {
		static_cast<ClientOptimizerHookInfo &>(*input.info).calls++;
	};
	OptimizerExtension::Register(DBConfig::GetConfig(*con.context), std::move(extension));
	idx_t hash = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		hash = ClientPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::HASH_JOIN);
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	REQUIRE_NO_FAIL(con.Query("SELECT a.k,b.k FROM cc_hook a JOIN cc_hook b ON a.k=b.k"));
	REQUIRE(info->calls == 1);
	REQUIRE(hash == 1);
	config.get_result_collector = nullptr;
}

TEST_CASE("CBO client rejects scans without registered bind data copy support before entry", "[cbo][cbo_client]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto expected = con.Query("SELECT name FROM duckdb_settings() ORDER BY name LIMIT 1");
	REQUIRE_NO_FAIL(*expected);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	auto result = con.Query("SELECT name FROM duckdb_settings() ORDER BY name LIMIT 1");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Collection().GetValue(0, 0) == expected->Collection().GetValue(0, 0));
}

TEST_CASE("CBO client routes mandatory aggregate DAG lowering before entry", "[cbo][cbo_client]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cc_mandatory(k INTEGER); INSERT INTO cc_mandatory VALUES(1),(2),(3)"));
	const string sql = "SELECT approx_count_distinct(k),histogram(k) FROM cc_mandatory";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	auto result = con.Query(sql);
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->GetTypes() == expected->GetTypes());
	for (idx_t col = 0; col < result->ColumnCount(); col++) {
		REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(col, 0), expected->Collection().GetValue(col, 0)));
	}
}
