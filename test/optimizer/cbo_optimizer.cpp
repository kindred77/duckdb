#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/cost_based_optimizer.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"
#include "duckdb/storage/statistics/node_statistics.hpp"
#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"

using namespace duckdb;

namespace {
struct OptimizerHookInfo : OptimizerExtensionInfo {
	idx_t calls = 0;
};

unique_ptr<LogicalOperator> BindOptimizerQuery(Connection &con, const string &sql, shared_ptr<Binder> &binder) {
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	binder = planner.binder;
	return std::move(planner.plan);
}

LogicalGet &OptimizerInputGet(LogicalOperator &plan) {
	reference<LogicalOperator> current(plan);
	while (current.get().type != LogicalOperatorType::LOGICAL_GET) {
		current = *current.get().children[0];
	}
	return current.get().Cast<LogicalGet>();
}

idx_t OptimizerPhysicalCount(const PhysicalOperator &plan, PhysicalOperatorType type) {
	idx_t count = plan.type == type;
	for (auto &child : plan.children) {
		count += OptimizerPhysicalCount(child, type);
	}
	return count;
}
} // namespace

TEST_CASE("CBO unified native optimizer returns an executable zero quota incumbent", "[cbo][cbo_optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT 42 answer", binder);
	CostBasedOptimizerOptions options;
	options.optional_work_limit = 0;
	CostBasedOptimizer optimizer(*binder, *con.context, options);
	auto physical = optimizer.Optimize(std::move(logical));
	REQUIRE(physical);
	REQUIRE(physical->Root().GetTypes() == vector<LogicalType> {LogicalType::INTEGER});
	REQUIRE(optimizer.GetInfo().had_incumbent);
	REQUIRE(optimizer.GetInfo().physical_built);
	REQUIRE(optimizer.GetInfo().outcome == SearchOutcome::BUDGET_WITH_PLAN);
	REQUIRE(optimizer.GetInfo().optional_work == 0);
	REQUIRE(optimizer.GetInfo().mandatory_work > 0);
	con.Rollback();
}

TEST_CASE("CBO unified search compares aggregate transformations with physical implementations",
          "[cbo][cbo_optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_fact(k INTEGER,v INTEGER); "
	                          "INSERT INTO co_fact SELECT i%10,i FROM range(10000) t(i); "
	                          "CREATE TABLE co_dim(k INTEGER); INSERT INTO co_dim SELECT i FROM range(10) t(i)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(
	    con, "SELECT d.k,sum(f.v) total FROM co_fact f JOIN co_dim d ON f.k=d.k GROUP BY d.k ORDER BY d.k", binder);
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
	CostBasedOptimizer optimizer(*binder, *con.context);
	auto physical = optimizer.Optimize(std::move(logical));
	REQUIRE(physical);
	const auto &info = optimizer.GetInfo();
	REQUIRE(info.had_incumbent);
	REQUIRE(info.logical_candidates > 0);
	REQUIRE(info.aggregate_candidates > 0);
	REQUIRE(info.selected_aggregate_alternatives > 0);
	REQUIRE(info.selected_cost < info.incumbent_cost);
	REQUIRE(info.contexts > 0);
	REQUIRE(info.physical_built);
	con.Rollback();
}

TEST_CASE("CBO unified optimizer distinguishes budget without plan from complete infeasibility",
          "[cbo][cbo_optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_memory(k INTEGER); INSERT INTO co_memory VALUES(1),(2)"));
	con.BeginTransaction();
	for (idx_t limit : {0, 100000}) {
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, "SELECT a.k FROM co_memory a JOIN co_memory b ON a.k=b.k", binder);
		CostBasedOptimizerOptions options;
		options.optional_work_limit = limit;
		options.environment.resources.require_known_memory = true;
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		REQUIRE_THROWS_WITH(optimizer.Optimize(std::move(logical)), Catch::Contains("feasible"));
		REQUIRE_FALSE(optimizer.GetInfo().had_incumbent);
		REQUIRE_FALSE(optimizer.GetInfo().physical_built);
		REQUIRE(optimizer.GetInfo().search_finished);
		REQUIRE(optimizer.GetInfo().outcome ==
		        (limit ? SearchOutcome::NO_FEASIBLE_PLAN : SearchOutcome::BUDGET_WITHOUT_PLAN));
	}
	con.Rollback();
}

TEST_CASE("CBO unsupported native input is rejected before entering search", "[cbo][cbo_optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT row_number() OVER () FROM range(3)", binder);
	REQUIRE_FALSE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
	CostBasedOptimizer optimizer(*binder, *con.context);
	REQUIRE_THROWS_WITH(optimizer.Optimize(std::move(logical)), Catch::Contains("outside"));
	REQUIRE_FALSE(optimizer.GetInfo().search_finished);
	REQUIRE_FALSE(optimizer.GetInfo().physical_built);
	con.Rollback();
}

TEST_CASE("CBO unified aggregate winners execute and reuse without the search session", "[cbo][cbo_optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE co_exec_fact(k INTEGER,v INTEGER); "
	              "INSERT INTO co_exec_fact SELECT i%10,i FROM range(1000) t(i); "
	              "INSERT INTO co_exec_fact VALUES(1,NULL),(NULL,5); "
	              "CREATE TABLE co_exec_dim(k INTEGER); INSERT INTO co_exec_dim SELECT i FROM range(10) t(i); "
	              "INSERT INTO co_exec_dim VALUES(1),(NULL)"));
	const string sql = "SELECT d.k key_name,sum(f.v) total_name FROM co_exec_fact f "
	                   "JOIN co_exec_dim d ON f.k=d.k GROUP BY d.k ORDER BY d.k";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	for (idx_t limit : {0, 300000}) {
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		optional_ptr<PhysicalOperator> selected_root;
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			CostBasedOptimizerOptions options;
			options.optional_work_limit = limit;
			CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
			auto physical = optimizer.Optimize(std::move(planner.plan));
			REQUIRE(optimizer.GetInfo().had_incumbent);
			if (limit) {
				REQUIRE(optimizer.GetInfo().selected_aggregate_alternatives > 0);
			} else {
				REQUIRE(optimizer.GetInfo().outcome == SearchOutcome::BUDGET_WITH_PLAN);
				REQUIRE(optimizer.GetInfo().optional_work == 0);
			}
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = std::move(physical);
			owner.names = planner.names;
			owner.types = planner.types;
			owner.properties = planner.properties;
			selected_root = owner.physical_plan->Root();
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
			REQUIRE(result->GetNames() == expected->GetNames());
			REQUIRE(result->GetTypes() == expected->GetTypes());
			REQUIRE(result->Collection().Count() == expected->Collection().Count());
			for (idx_t row = 0; row < result->Collection().Count(); row++) {
				for (idx_t column = 0; column < result->ColumnCount(); column++) {
					REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(column, row),
					                               expected->Collection().GetValue(column, row)));
				}
			}
		}
		config.get_result_collector = nullptr;
		REQUIRE(collections == 3);
	}
}

TEST_CASE("CBO unified logical inspection does not instantiate final native operators", "[cbo][cbo_optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_dependency(k INTEGER)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k FROM co_dependency", binder);
	OptimizerInputGet(*logical).function.dependency = [](LogicalDependencyList &, const FunctionData *) {
		throw InvalidInputException("unified dependency callback");
	};
	CostBasedOptimizerOptions options;
	options.optional_work_limit = 0;
	CostBasedOptimizer optimizer(*binder, *con.context, options);
	auto inspection = optimizer.OptimizeLogicalForInspection(std::move(logical));
	REQUIRE(inspection);
	REQUIRE(inspection->types == vector<LogicalType> {LogicalType::INTEGER});
	REQUIRE(optimizer.GetInfo().search_finished);
	REQUIRE_FALSE(optimizer.GetInfo().physical_built);
	shared_ptr<Binder> build_binder;
	auto build_logical = BindOptimizerQuery(con, "SELECT k FROM co_dependency", build_binder);
	OptimizerInputGet(*build_logical).function.dependency = [](LogicalDependencyList &, const FunctionData *) {
		throw InvalidInputException("unified dependency callback");
	};
	CostBasedOptimizer build_optimizer(*build_binder, *con.context, options);
	REQUIRE_THROWS_WITH(build_optimizer.Optimize(std::move(build_logical)),
	                    Catch::Contains("unified dependency callback"));
	REQUIRE_FALSE(build_optimizer.GetInfo().physical_built);
	con.Rollback();
}

TEST_CASE("CBO unified query rejects configuration changes from native metadata callbacks", "[cbo][cbo_optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_config(k INTEGER); INSERT INTO co_config VALUES(1)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k FROM co_config", binder);
	OptimizerInputGet(*logical).function.cardinality = [](ClientContext &context, const FunctionData *) {
		DBConfig::GetConfig(context).SetDisabledOptimizers({OptimizerType::JOIN_ORDER});
		return make_uniq<NodeStatistics>(1);
	};
	CostBasedOptimizer optimizer(*binder, *con.context);
	REQUIRE_THROWS_WITH(optimizer.Optimize(std::move(logical)), Catch::Contains("configuration changed"));
	REQUIRE_FALSE(optimizer.GetInfo().physical_built);
	con.Rollback();
}

TEST_CASE("CBO frozen rule policy is independent of subsequent global disable changes", "[cbo][cbo_optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_policy(k INTEGER); INSERT INTO co_policy VALUES(1),(2)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT a.k FROM co_policy a JOIN co_policy b ON a.k=b.k", binder);
	logical->ResolveOperatorTypes();
	Memo memo;
	memo.InsertLogicalPlan(std::move(logical));
	SearchBudget budget(*con.context, 100000);
	Optimizer native(*binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	NativeRulePolicy policy;
	NativeRuleSearch search(native, memo, budget, registry, policy);
	policy.disabled.insert(OptimizerType::JOIN_ORDER);
	DBConfig::GetConfig(*con.context).SetDisabledOptimizers({OptimizerType::JOIN_ORDER});
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE_FALSE(search.GetCandidateRecords().empty());
	con.Rollback();
}

TEST_CASE("CBO disabled logical rules leave native physical competition available", "[cbo][cbo_optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_disabled(k INTEGER); INSERT INTO co_disabled VALUES(1)"));
	DBConfig::GetConfig(*con.context)
	    .SetDisabledOptimizers({OptimizerType::JOIN_ORDER, OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN});
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT a.k FROM co_disabled a JOIN co_disabled b ON a.k=b.k", binder);
	CostBasedOptimizer optimizer(*binder, *con.context);
	auto plan = optimizer.Optimize(std::move(logical));
	REQUIRE(plan);
	REQUIRE(optimizer.GetInfo().logical_candidates == 0);
	REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::NESTED_LOOP_JOIN) == 1);
	con.Rollback();
}

TEST_CASE("CBO capability gate leaves optimizer extension callbacks to the native path", "[cbo][cbo_optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto info = make_shared_ptr<OptimizerHookInfo>();
	OptimizerExtension extension;
	extension.optimizer_info = info;
	extension.optimize_function = [](OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &) {
		static_cast<OptimizerHookInfo &>(*input.info).calls++;
	};
	OptimizerExtension::Register(DBConfig::GetConfig(*con.context), std::move(extension));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT 42", binder);
	REQUIRE_FALSE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
	CostBasedOptimizer optimizer(*binder, *con.context);
	REQUIRE_THROWS_WITH(optimizer.Optimize(std::move(logical)), Catch::Contains("outside"));
	REQUIRE(info->calls == 0);
	con.Rollback();
	REQUIRE_NO_FAIL(con.Query("SELECT 42"));
	REQUIRE(info->calls == 1);
}

TEST_CASE("CBO unified optimizer propagates native cancellation", "[cbo][cbo_optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT 42", binder);
	CostBasedOptimizer optimizer(*binder, *con.context);
	con.Interrupt();
	REQUIRE_THROWS_WITH(optimizer.Optimize(std::move(logical)), Catch::Contains("Interrupted!"));
	REQUIRE_FALSE(optimizer.GetInfo().physical_built);
	REQUIRE_FALSE(optimizer.GetInfo().search_finished);
	con.Rollback();
}
