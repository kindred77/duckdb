#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/cost_based_optimizer.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/storage/statistics/node_statistics.hpp"
#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/optimizer/cbo/physical_candidate.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/common/multi_file/table_function_multi_file.hpp"

#include <limits>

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
	    .SetDisabledOptimizers({OptimizerType::JOIN_ORDER, OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN,
	                            OptimizerType::COMPRESSED_MATERIALIZATION});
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

TEST_CASE("CBO compares TopN with its executable sort limit incumbent", "[cbo][cbo_topn]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_topn(k INTEGER); "
	                          "INSERT INTO co_topn SELECT i FROM range(10000) t(i)"));
	for (idx_t quota : {0, 300000}) {
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, "SELECT k FROM co_topn ORDER BY k DESC LIMIT 5 OFFSET 2", binder);
		CostBasedOptimizerOptions options;
		options.optional_work_limit = quota;
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		auto plan = optimizer.Optimize(std::move(logical));
		REQUIRE(optimizer.GetInfo().had_incumbent);
		if (quota) {
			REQUIRE(optimizer.GetInfo().logical_candidates > 0);
			REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::TOP_N) == 1);
			REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::ORDER_BY) == 0);
			REQUIRE(optimizer.GetInfo().selected_cost < optimizer.GetInfo().incumbent_cost);
		} else {
			REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::TOP_N) == 0);
			REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::ORDER_BY) == 1);
		}
		con.Rollback();
	}
}

TEST_CASE("CBO TopN rule respects the native optimizer setting", "[cbo][cbo_topn]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_no_topn(k INTEGER); INSERT INTO co_no_topn VALUES(3),(1),(2)"));
	DBConfig::GetConfig(*con.context).SetDisabledOptimizers({OptimizerType::TOP_N});
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k FROM co_no_topn ORDER BY k LIMIT 1", binder);
	CostBasedOptimizer optimizer(*binder, *con.context);
	auto plan = optimizer.Optimize(std::move(logical));
	REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::TOP_N) == 0);
	REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::ORDER_BY) == 1);
	con.Rollback();
}

TEST_CASE("CBO TopN retains hidden ordering columns below the output projection", "[cbo][cbo_topn]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_hidden(k INTEGER, v VARCHAR); "
	                          "INSERT INTO co_hidden SELECT i,'v' FROM range(10000) t(i)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT v FROM co_hidden ORDER BY k DESC LIMIT 5 OFFSET 2", binder);
	CostBasedOptimizer optimizer(*binder, *con.context);
	auto plan = optimizer.Optimize(std::move(logical));
	REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::TOP_N) == 1);
	REQUIRE(plan->Root().types == vector<LogicalType> {LogicalType::VARCHAR});
	con.Rollback();
}

TEST_CASE("CBO TopN rejects an overflowing heap size before native construction", "[cbo][cbo_topn]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_topn_overflow(k INTEGER)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k FROM co_topn_overflow ORDER BY k LIMIT 1", binder);
	auto &order = logical->children[0]->Cast<LogicalOrder>();
	auto topn = make_uniq<LogicalTopN>(std::move(order.orders), std::numeric_limits<idx_t>::max(), 1);
	topn->children.push_back(std::move(order.children[0]));
	topn->ResolveOperatorTypes();
	REQUIRE_FALSE(CostBasedOptimizer::CanOptimize(*con.context, *topn));
	con.Rollback();
}

TEST_CASE("CBO full sorting remains competitive with a large TopN heap", "[cbo][cbo_topn]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_large_topn(k INTEGER); "
	                          "INSERT INTO co_large_topn SELECT i FROM range(10000) t(i)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k FROM co_large_topn ORDER BY k LIMIT 9000", binder);
	CostBasedOptimizer optimizer(*binder, *con.context);
	auto plan = optimizer.Optimize(std::move(logical));
	REQUIRE(optimizer.GetInfo().logical_candidates > 0);
	REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::TOP_N) == 0);
	REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::ORDER_BY) == 1);
	con.Rollback();
}

TEST_CASE("CBO TopN selected through the client executes and reuses its fixed plan", "[cbo][cbo_topn]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_run_topn(k INTEGER); "
	                          "INSERT INTO co_run_topn SELECT i FROM range(10000) t(i); "
	                          "SET debug_enable_cbo=true"));
	auto prepared = con.Prepare("SELECT k FROM co_run_topn ORDER BY k DESC LIMIT 5 OFFSET 2");
	REQUIRE_FALSE(prepared->HasError());
	idx_t collections = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		REQUIRE(OptimizerPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::TOP_N) == 1);
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 5);
		for (idx_t row = 0; row < 5; row++) {
			REQUIRE(result->Collection().GetValue(0, row) == Value::INTEGER(9997 - int32_t(row)));
		}
	}
	config.get_result_collector = nullptr;
	REQUIRE(collections == 3);
}

TEST_CASE("CBO constructs the native cross product with a zero budget", "[cbo][cbo_fixed_relations]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_cross(k INTEGER); INSERT INTO co_cross VALUES(1),(2)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT a.k,b.k FROM co_cross a CROSS JOIN co_cross b", binder);
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
	CostBasedOptimizerOptions options;
	options.optional_work_limit = 0;
	CostBasedOptimizer optimizer(*binder, *con.context, options);
	auto plan = optimizer.Optimize(std::move(logical));
	REQUIRE(optimizer.GetInfo().had_incumbent);
	REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::CROSS_PRODUCT) == 1);
	con.Rollback();
}

TEST_CASE("CBO constructs an empty native relation without scanning", "[cbo][cbo_fixed_relations]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto unused = BindOptimizerQuery(con, "SELECT 1", binder);
	auto logical =
	    make_uniq<LogicalEmptyResult>(vector<LogicalType> {LogicalType::INTEGER},
	                                  vector<ColumnBinding> {ColumnBinding(TableIndex(0), ProjectionIndex(0))});
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
	CostBasedOptimizerOptions options;
	options.optional_work_limit = 0;
	CostBasedOptimizer optimizer(*binder, *con.context, options);
	auto plan = optimizer.Optimize(std::move(logical));
	REQUIRE(optimizer.GetInfo().had_incumbent);
	REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::EMPTY_RESULT) == 1);
	REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::TABLE_SCAN) == 0);
	REQUIRE(plan->Root().types == vector<LogicalType> {LogicalType::INTEGER});
	con.Rollback();
}

TEST_CASE("CBO TopN restores a pruned ordering output layout", "[cbo][cbo_topn]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_pruned_topn(k INTEGER, v VARCHAR); "
	                          "INSERT INTO co_pruned_topn SELECT i,i::VARCHAR FROM range(10000) t(i)"));
	auto prepared = con.Prepare("SELECT v FROM co_pruned_topn ORDER BY k DESC LIMIT 5");
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k,v FROM co_pruned_topn ORDER BY k DESC LIMIT 5", binder);
	auto &order = logical->children[0]->Cast<LogicalOrder>();
	order.projection_map = {ProjectionIndex(1)};
	logical->ResolveOperatorTypes();
	CostBasedOptimizer optimizer(*binder, *con.context);
	auto plan = optimizer.Optimize(std::move(logical));
	REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::TOP_N) == 1);
	REQUIRE(plan->Root().types == vector<LogicalType> {LogicalType::VARCHAR});
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = std::move(plan);
	con.Commit();
	auto result = prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->ColumnCount() == 1);
	REQUIRE(result->Collection().Count() == 5);
	for (idx_t row = 0; row < 5; row++) {
		REQUIRE(result->Collection().GetValue(0, row) == Value(std::to_string(9999 - row)));
	}
}

TEST_CASE("CBO TopN explores through pure projections above ordering", "[cbo][cbo_topn]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_topn_projection(k INTEGER); "
	                          "INSERT INTO co_topn_projection SELECT i FROM range(10000) t(i)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(
	    con, "SELECT k IS NULL FROM (SELECT k FROM co_topn_projection ORDER BY k DESC) q LIMIT 5", binder);
	CostBasedOptimizer optimizer(*binder, *con.context);
	auto plan = optimizer.Optimize(std::move(logical));
	REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::TOP_N) == 1);
	REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::ORDER_BY) == 0);
	con.Rollback();
}

TEST_CASE("CBO TopN preserves volatile and throwing projection barriers", "[cbo][cbo_topn]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_topn_barrier(k INTEGER); "
	                          "INSERT INTO co_topn_barrier SELECT i FROM range(10000) t(i)"));
	for (const auto &expression :
	     vector<string> {"random()", "CASE WHEN k=0 THEN error('projection barrier') ELSE k END"}) {
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(
		    con, "SELECT " + expression + " FROM (SELECT k FROM co_topn_barrier ORDER BY k DESC) q LIMIT 5", binder);
		CostBasedOptimizer optimizer(*binder, *con.context);
		auto plan = optimizer.Optimize(std::move(logical));
		REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::TOP_N) == 0);
		REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::ORDER_BY) == 1);
		con.Rollback();
	}
}

TEST_CASE("CBO native hash recipes cover outer semi and anti join semantics", "[cbo][cbo_join_types]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_join_types(k INTEGER); INSERT INTO co_join_types VALUES(1),(2),(NULL); "
	                          "CREATE TABLE co_join_rhs(k INTEGER); INSERT INTO co_join_rhs VALUES(2),(3),(NULL)"));
	for (const auto &join : vector<string> {"LEFT", "RIGHT", "FULL OUTER", "SEMI", "ANTI"}) {
		DYNAMIC_SECTION(join) {
			con.BeginTransaction();
			shared_ptr<Binder> binder;
			auto logical = BindOptimizerQuery(
			    con, "SELECT a.k FROM co_join_types a " + join + " JOIN co_join_rhs b ON a.k=b.k", binder);
			REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
			CostBasedOptimizerOptions options;
			options.optional_work_limit = 0;
			CostBasedOptimizer optimizer(*binder, *con.context, options);
			auto plan = optimizer.Optimize(std::move(logical));
			REQUIRE(optimizer.GetInfo().had_incumbent);
			REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::HASH_JOIN) == 1);
			con.Rollback();
		}
	}
}

TEST_CASE("CBO outer join can choose a legal native nested loop implementation", "[cbo][cbo_join_types]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_outer_probe(k INTEGER); "
	                          "INSERT INTO co_outer_probe VALUES(1),(2),(2),(NULL); "
	                          "CREATE TABLE co_outer_build(k INTEGER); INSERT INTO co_outer_build VALUES(2)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical =
	    BindOptimizerQuery(con, "SELECT a.k,b.k FROM co_outer_probe a LEFT JOIN co_outer_build b ON a.k=b.k", binder);
	CostBasedOptimizer optimizer(*binder, *con.context);
	auto plan = optimizer.Optimize(std::move(logical));
	REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::NESTED_LOOP_JOIN) == 1);
	con.Rollback();
}

TEST_CASE("CBO ordinary MARK joins enter native physical search", "[cbo][cbo_join_types]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_mark_probe(k INTEGER); INSERT INTO co_mark_probe VALUES(1),(2),(NULL); "
	                          "CREATE TABLE co_mark_build(k INTEGER); INSERT INTO co_mark_build VALUES(2),(NULL)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k IN (SELECT k FROM co_mark_build) FROM co_mark_probe", binder);
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
	CostBasedOptimizerOptions options;
	options.optional_work_limit = 0;
	CostBasedOptimizer optimizer(*binder, *con.context, options);
	auto plan = optimizer.Optimize(std::move(logical));
	REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::HASH_JOIN) == 1);
	con.Rollback();
}

TEST_CASE("CBO native UNNEST retains input columns with a zero budget", "[cbo][cbo_unnest]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_unnest(k INTEGER,a INTEGER[]); "
	                          "INSERT INTO co_unnest VALUES(1,[10,NULL]),(2,[]),(3,NULL),(4,[40,41])"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k,unnest(a) FROM co_unnest", binder);
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
	CostBasedOptimizerOptions options;
	options.optional_work_limit = 0;
	CostBasedOptimizer optimizer(*binder, *con.context, options);
	auto plan = optimizer.Optimize(std::move(logical));
	REQUIRE(optimizer.GetInfo().had_incumbent);
	REQUIRE(OptimizerPhysicalCount(plan->Root(), PhysicalOperatorType::UNNEST) == 1);
	REQUIRE(plan->Root().types == vector<LogicalType>({LogicalType::INTEGER, LogicalType::INTEGER}));
	con.Rollback();
}

TEST_CASE("CBO competes native perfect hash aggregation against hash aggregation",
          "[cbo][cbo_optimizer][cbo_perfect_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_perfect(k INTEGER, v INTEGER); "
	                          "INSERT INTO co_perfect SELECT (i%4)::INTEGER,i::INTEGER FROM range(10000) t(i)"));
	con.BeginTransaction();
	for (idx_t quota : {0, 300000}) {
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, "SELECT k,sum(v),count(*) FROM co_perfect GROUP BY k", binder);
		CostBasedOptimizerOptions options;
		options.optional_work_limit = quota;
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(logical));
		REQUIRE(physical);
		REQUIRE(optimizer.GetInfo().had_incumbent);
		REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::PERFECT_HASH_GROUP_BY) ==
		        (quota ? 1 : 0));
		REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::HASH_GROUP_BY) == (quota ? 0 : 1));
	}
	con.Rollback();
}

TEST_CASE("CBO perfect hash eligibility keeps sparse distinct and grouping sets on hash",
          "[cbo][cbo_optimizer][cbo_perfect_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_sparse(k BIGINT,v INTEGER); "
	                          "INSERT INTO co_sparse VALUES(-9000000000,1),(9000000000,2); "
	                          "CREATE TABLE co_sparse_legal(k INTEGER); INSERT INTO co_sparse_legal VALUES(0),(1000)"));
	con.BeginTransaction();
	for (auto sql : {"SELECT k,sum(v) FROM co_sparse GROUP BY k", "SELECT k,count(*) FROM co_sparse_legal GROUP BY k",
	                 "SELECT v,count(DISTINCT k) FROM co_sparse GROUP BY v",
	                 "SELECT v,count(*) FROM co_sparse GROUP BY GROUPING SETS((v),())"}) {
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, sql, binder);
		CostBasedOptimizer optimizer(*binder, *con.context);
		auto physical = optimizer.Optimize(std::move(logical));
		REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::PERFECT_HASH_GROUP_BY) == 0);
		REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::HASH_GROUP_BY) == 1);
	}
	con.Rollback();
}

TEST_CASE("CBO perfect hash winner executes ordered aggregate state after search destruction",
          "[cbo][cbo_optimizer][cbo_perfect_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_perfect_exec(k INTEGER,v INTEGER); "
	                          "INSERT INTO co_perfect_exec SELECT (i%4)-2,i%11 FROM range(10000) t(i); "
	                          "INSERT INTO co_perfect_exec VALUES(NULL,12),(-2,NULL),(NULL,NULL)"));
	const string sql = "SELECT k,sum(v),count(*),list(v ORDER BY v DESC NULLS FIRST) "
	                   "FROM co_perfect_exec GROUP BY k ORDER BY k NULLS FIRST";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	{
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, sql, binder);
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
		CostBasedOptimizer optimizer(*binder, *con.context);
		auto physical = optimizer.Optimize(std::move(logical));
		REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::PERFECT_HASH_GROUP_BY) == 1);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = std::move(physical);
	}
	con.Commit();
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->GetTypes() == expected->GetTypes());
		REQUIRE(result->Collection().Count() == expected->Collection().Count());
		for (idx_t row = 0; row < result->Collection().Count(); row++) {
			for (idx_t col = 0; col < result->ColumnCount(); col++) {
				REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                               expected->Collection().GetValue(col, row)));
			}
		}
	}
}

TEST_CASE("CBO searches and executes native partitioned aggregation from Hive files",
          "[cbo][cbo_optimizer][cbo_partitioned_aggregate]") {
	DuckDB db(nullptr);
	if (ExtensionHelper::LoadExtension(db, "parquet") != ExtensionLoadResult::LOADED_EXTENSION) {
		SKIP_TEST("require parquet");
	}
	Connection con(db);
	auto path = TestCreatePath("cbo_partitioned_aggregate");
	TestDeleteDirectory(path);
	auto quoted = StringUtil::Replace(path, "'", "''");
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT CASE WHEN i%2=0 THEN 'east' ELSE 'west' END region,i::INTEGER v "
	                          "FROM range(10000) t(i)) TO '" +
	                          quoted + "' (FORMAT parquet,PARTITION_BY(region))"));
	const string sql = "SELECT region,sum(v),count(*) FROM read_parquet('" + quoted +
	                   "/*/*.parquet',hive_partitioning=true) GROUP BY region ORDER BY region";
	for (idx_t quota : {0, 300000}) {
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		optional_ptr<PhysicalOperator> selected_root;
		con.BeginTransaction();
		{
			shared_ptr<Binder> binder;
			auto logical = BindOptimizerQuery(con, sql, binder);
			REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
			CostBasedOptimizerOptions options;
			options.optional_work_limit = quota;
			if (quota) {
				shared_ptr<Binder> probe_binder;
				Memo memo;
				memo.InsertLogicalPlan(BindOptimizerQuery(con, sql, probe_binder));
				GroupId source_alias;
				vector<PropertyColumn> alias_columns;
				idx_t alias_partition = 0;
				for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
					auto id = GroupExpressionId(i);
					const auto &snapshot = memo.GetOperatorSnapshot(id);
					if (snapshot.GetOperator().type != LogicalOperatorType::LOGICAL_GET) {
						continue;
					}
					const auto &get = snapshot.GetOperator();
					REQUIRE(get.types.size() == 2);
					auto original = memo.GetExpressionGroup(id);
					auto project = [&](bool reverse) {
						auto projection = make_uniq<LogicalProjection>(probe_binder->GenerateTableIndex(),
						                                               vector<unique_ptr<Expression>> {});
						for (idx_t slot = 0; slot < get.types.size(); slot++) {
							auto input = reverse ? get.types.size() - slot - 1 : slot;
							projection->expressions.push_back(make_uniq<BoundColumnRefExpression>(
							    get.types[input], snapshot.GetOutputBindings()[input]));
							if (reverse) {
								alias_columns.push_back({slot, get.types[input]});
								if (get.types[input].id() == LogicalTypeId::VARCHAR) {
									alias_partition = slot;
								}
							}
						}
						projection->children.push_back(
						    make_uniq<LogicalEmptyResult>(get.types, snapshot.GetOutputBindings()));
						projection->ResolveOperatorTypes();
						auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(projection));
						return memo.InsertGroupExpression(std::move(captured.snapshot), {original}).group;
					};
					auto projected = project(false);
					source_alias = project(true);
					memo.MergeGroups(projected, source_alias, {1, 0});
					break;
				}
				SearchBudget budget(*con.context, quota);
				NativeStatisticsProvider statistics(*con.context, memo, budget);
				NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
				REQUIRE(source_alias.IsValid());
				RequiredProperties alias_request;
				alias_request.columns = alias_columns;
				alias_request.single_value_partitions = {alias_partition};
				SearchEngine alias_search(memo, statistics, budget, provider);
				auto alias_result = alias_search.Optimize(source_alias, alias_request);
				REQUIRE(alias_result.best);
				auto mapping = memo.GetGroupSlotMapping(source_alias, memo.ResolveGroup(source_alias));
				REQUIRE(alias_result.best->key.required.single_value_partitions ==
				        vector<idx_t> {mapping[alias_partition]});
				REQUIRE(alias_result.best->properties.single_value_partitions ==
				        vector<idx_t> {mapping[alias_partition]});
				for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
					auto id = GroupExpressionId(i);
					if (memo.GetOperatorSnapshot(id).GetOperator().type !=
					    LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
						continue;
					}
					auto group = memo.GetExpressionGroup(id);
					RequiredProperties required;
					required.columns = provider.GetOutputColumns(group, budget);
					auto batch = provider.GetCandidates(group, required, {}, budget);
					bool partitioned = false;
					for (auto &candidate : batch.candidates) {
						auto implementation = provider.GetRecipe(candidate.implementation).implementation;
						if (implementation == NativePhysicalImplementation::PARTITIONED_AGGREGATE) {
							partitioned = true;
							INFO("partitioned input=" << candidate.cost.inputs[0].local_rows
							                          << " output=" << candidate.cost.output.local_rows
							                          << " extra=" << candidate.cost.extra_cpu_work);
							auto child = candidate.child_request(0, required, {});
							REQUIRE_FALSE(child.required.single_value_partitions.empty());
							auto seed = provider.GetSeedCandidate(candidate.children[0], child.required, {}, budget);
							REQUIRE(seed);
						}
					}
					REQUIRE(partitioned);
				}
			}
			CostBasedOptimizer optimizer(*binder, *con.context, options);
			auto physical = optimizer.Optimize(std::move(logical));
			INFO("incumbent=" << optimizer.GetInfo().incumbent_cost
			                  << " selected=" << optimizer.GetInfo().selected_cost);
			REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::PARTITIONED_AGGREGATE) ==
			        (quota ? 1 : 0));
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = std::move(physical);
			// Execute this fixed winner directly; the public file-source rebind path is checked below.
			owner.properties.always_require_rebind = false;
			selected_root = owner.physical_plan->Root();
		}
		con.Commit();
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			REQUIRE(&data.physical_plan->Root() == selected_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().Count() == 2);
			REQUIRE(result->Collection().GetValue(0, 0) == Value("east"));
			REQUIRE(result->Collection().GetValue(1, 0) == Value::HUGEINT(24995000));
			REQUIRE(result->Collection().GetValue(2, 0) == Value::BIGINT(5000));
			REQUIRE(result->Collection().GetValue(0, 1) == Value("west"));
			REQUIRE(result->Collection().GetValue(1, 1) == Value::HUGEINT(25000000));
		}
		config.get_result_collector = nullptr;
	}
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	for (idx_t quota : {0, 300000}) {
		REQUIRE_NO_FAIL(con.Query("SET debug_cbo_budget=" + std::to_string(quota)));
		idx_t partitioned = 0;
		idx_t hash = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			partitioned =
			    OptimizerPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::PARTITIONED_AGGREGATE);
			hash = OptimizerPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::HASH_GROUP_BY);
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(partitioned == (quota ? 1 : 0));
			REQUIRE(hash == (quota ? 0 : 1));
			REQUIRE(result->Collection().GetValue(1, 0) == Value::HUGEINT(24995000));
		}
		config.get_result_collector = nullptr;
	}
	TestDeleteDirectory(path);
}

TEST_CASE("CBO copyable Parquet bind data retains source column statistics",
          "[cbo][cbo_optimizer][cbo_partitioned_aggregate]") {
	DuckDB db(nullptr);
	if (ExtensionHelper::LoadExtension(db, "parquet") != ExtensionLoadResult::LOADED_EXTENSION) {
		SKIP_TEST("require parquet");
	}
	Connection con(db);
	auto path = "'" + StringUtil::Replace(TestCreatePath("cbo_copy_metadata.parquet"), "'", "''") + "'";
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT * FROM (VALUES(-2),(5),(NULL)) t(k)) TO " + path + " (FORMAT parquet)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k FROM read_parquet(" + path + ")", binder);
	auto &get = OptimizerInputGet(*logical);
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
	TableFunctionGetStatisticsInput original(get.bind_data.get(), ColumnIndex(0));
	auto original_stats = get.function.statistics_extended(*con.context, original);
	REQUIRE(original_stats);
	auto copied = get.bind_data->Copy();
	TableFunctionGetStatisticsInput duplicate(copied.get(), ColumnIndex(0));
	auto copied_stats = get.function.statistics_extended(*con.context, duplicate);
	REQUIRE(copied_stats);
	REQUIRE(NumericStats::Min(*copied_stats) == Value::INTEGER(-2));
	REQUIRE(NumericStats::Max(*copied_stats) == Value::INTEGER(5));
	const auto &source = get.bind_data->Cast<MultiFileBindData>();
	const auto &copy = copied->Cast<MultiFileBindData>();
	const auto &source_data = source.bind_data->Cast<TableFunctionMultiFileData>();
	const auto &copy_data = copy.bind_data->Cast<TableFunctionMultiFileData>();
	REQUIRE(source_data.options.schema_bind_data);
	REQUIRE(copy_data.options.schema_bind_data);
	REQUIRE(source_data.options.schema_bind_data.get() != copy_data.options.schema_bind_data.get());
	REQUIRE_FALSE(copy.initial_reader);
	REQUIRE(copy.union_readers.size() == source.union_readers.size());
	for (idx_t i = 0; i < copy.union_readers.size(); i++) {
		REQUIRE_FALSE(copy.union_readers[i]->reader);
		REQUIRE(copy.union_readers[i].get() != source.union_readers[i].get());
	}

	con.Rollback();
}

TEST_CASE("CBO parameter scan pushdown rebinds cached plans without freezing values",
          "[cbo][cbo_optimizer][cbo_scan_pushdown]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_parameter(k INTEGER); "
	                          "INSERT INTO cs_parameter SELECT i FROM range(100) t(i); SET debug_enable_cbo=true"));
	idx_t filters = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		filters = OptimizerPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::FILTER);
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	auto prepared = con.Prepare("SELECT k FROM cs_parameter WHERE k=$1");
	REQUIRE_FALSE(prepared->HasError());
	for (int32_t value : {2, 93, 2}) {
		auto result = prepared->Execute(value);
		REQUIRE_NO_FAIL(*result);
		REQUIRE(filters == 0);
		REQUIRE(result->Collection().Count() == 1);
		REQUIRE(result->Collection().GetValue(0, 0) == Value::INTEGER(value));
	}
	config.get_result_collector = nullptr;
}

TEST_CASE("CBO scan pushdown competes with the original and honors quota and disabled rules",
          "[cbo][cbo_optimizer][cbo_scan_pushdown]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE cs_policy(k INTEGER); INSERT INTO cs_policy SELECT i FROM range(100) t(i)"));
	CostBasedOptimizerOptions options;
	bool pushed = true;
	SECTION("full exploration") {
	}
	SECTION("zero optional quota") {
		options.optional_work_limit = 0;
		pushed = false;
	}
	SECTION("disabled scan filter rule") {
		DBConfig::GetConfig(*con.context).SetDisabledOptimizers({OptimizerType::FILTER_PUSHDOWN});
		pushed = false;
	}
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k FROM cs_policy WHERE k=42", binder);
	CostBasedOptimizer optimizer(*binder, *con.context, options);
	auto physical = optimizer.Optimize(std::move(logical));
	REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::FILTER) == (pushed ? 0 : 1));
	REQUIRE(optimizer.GetInfo().had_incumbent);
	if (pushed) {
		REQUIRE(optimizer.GetInfo().selected_cost < optimizer.GetInfo().incumbent_cost);
	} else {
		REQUIRE(optimizer.GetInfo().selected_cost == optimizer.GetInfo().incumbent_cost);
	}
	con.Rollback();
}

TEST_CASE("CBO native scan rewriting leaves the original Memo scan immutable",
          "[cbo][cbo_optimizer][cbo_scan_pushdown]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_immutable(k INTEGER); INSERT INTO cs_immutable VALUES(1),(2),(3)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k FROM cs_immutable WHERE k>1", binder);
	Memo memo;
	memo.InsertLogicalPlan(std::move(logical));
	GroupExpressionId scan;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		auto id = GroupExpressionId(i);
		if (memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_GET) {
			scan = id;
		}
	}
	REQUIRE(scan.IsValid());
	const auto &original = memo.GetOperatorSnapshot(scan).GetOperator().Cast<LogicalGet>();
	REQUIRE_FALSE(original.table_filters.HasFilters());
	Optimizer native(*binder, *con.context);
	SearchBudget budget(*con.context, 10000);
	NativeRuleRegistry registry;
	RegisterNativeScanRules(registry);
	NativeRuleSearch rules(native, memo, budget, registry);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	REQUIRE_FALSE(rules.GetCandidateRecords().empty());
	REQUIRE_FALSE(original.table_filters.HasFilters());
	bool has_pushed_scan = false;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		auto &op = memo.GetOperatorSnapshot(GroupExpressionId(i)).GetOperator();
		if (op.type == LogicalOperatorType::LOGICAL_GET && op.Cast<LogicalGet>().table_filters.HasFilters()) {
			has_pushed_scan = true;
		}
	}
	REQUIRE(has_pushed_scan);
	con.Rollback();
}

TEST_CASE("CBO set operations have a fixed zero quota implementation", "[cbo][cbo_optimizer][cbo_setops]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_set_a(k INTEGER); INSERT INTO cs_set_a VALUES(1),(1),(NULL); "
	                          "CREATE TABLE cs_set_b(k INTEGER); INSERT INTO cs_set_b VALUES(1),(2),(NULL)"));
	for (const auto &operation : {"UNION ALL", "UNION", "EXCEPT ALL", "INTERSECT ALL"}) {
		INFO(operation);
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical =
		    BindOptimizerQuery(con, string("SELECT k FROM cs_set_a ") + operation + " SELECT k FROM cs_set_b", binder);
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
		CostBasedOptimizerOptions options;
		options.optional_work_limit = 0;
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(logical));
		REQUIRE(physical->Root().GetTypes() == vector<LogicalType> {LogicalType::INTEGER});
		REQUIRE(optimizer.GetInfo().had_incumbent);
		REQUIRE(optimizer.GetInfo().physical_built);
		con.Rollback();
	}
}

TEST_CASE("CBO fixed set operation recipes execute every bag and distinct variant", "[cbo][cbo_setops]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_recipe_a(k INTEGER); INSERT INTO cs_recipe_a VALUES(1),(1),(NULL); "
	                          "CREATE TABLE cs_recipe_b(k INTEGER); INSERT INTO cs_recipe_b VALUES(1),(2),(NULL)"));
	for (auto type : {LogicalOperatorType::LOGICAL_UNION, LogicalOperatorType::LOGICAL_EXCEPT,
	                  LogicalOperatorType::LOGICAL_INTERSECT}) {
		for (bool all : {true, false}) {
			INFO(static_cast<idx_t>(type) << " all=" << all);
			const string operation = type == LogicalOperatorType::LOGICAL_UNION    ? "UNION"
			                         : type == LogicalOperatorType::LOGICAL_EXCEPT ? "EXCEPT"
			                                                                       : "INTERSECT";
			auto prepared = con.Prepare("SELECT k FROM cs_recipe_a " + operation + (all ? " ALL" : "") +
			                            " SELECT k FROM cs_recipe_b");
			REQUIRE_FALSE(prepared->HasError());
			con.BeginTransaction();
			shared_ptr<Binder> binder;
			auto logical =
			    BindOptimizerQuery(con, "SELECT k FROM cs_recipe_a UNION ALL SELECT k FROM cs_recipe_b", binder);
			auto &setop = logical->Cast<LogicalSetOperation>();
			setop.type = type;
			setop.setop_all = all;
			CostBasedOptimizerOptions options;
			options.optional_work_limit = 0;
			CostBasedOptimizer optimizer(*binder, *con.context, options);
			auto physical = optimizer.Optimize(std::move(logical));
			REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::UNION) ==
			        (type == LogicalOperatorType::LOGICAL_UNION ? 1 : 0));
			REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::WINDOW) ==
			        (all && type != LogicalOperatorType::LOGICAL_UNION ? 2 : 0));
			REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::HASH_GROUP_BY) == (all ? 0 : 1));
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = std::move(physical);
			con.Commit();
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				auto result = prepared->Execute();
				REQUIRE_NO_FAIL(*result);
				REQUIRE(result->ColumnCount() == 1);
				idx_t ones = 0, twos = 0, nulls = 0;
				for (idx_t row = 0; row < result->Collection().Count(); row++) {
					auto value = result->Collection().GetValue(0, row);
					if (value.IsNull()) {
						nulls++;
					} else if (value == Value::INTEGER(1)) {
						ones++;
					} else {
						REQUIRE(value == Value::INTEGER(2));
						twos++;
					}
				}
				REQUIRE(ones == (type == LogicalOperatorType::LOGICAL_UNION       ? (all ? 3 : 1)
				                 : type == LogicalOperatorType::LOGICAL_INTERSECT ? 1
				                                                                  : (all ? 1 : 0)));
				REQUIRE(twos == (type == LogicalOperatorType::LOGICAL_UNION ? 1 : 0));
				REQUIRE(nulls == (type == LogicalOperatorType::LOGICAL_UNION       ? (all ? 2 : 1)
				                  : type == LogicalOperatorType::LOGICAL_INTERSECT ? 1
				                                                                   : 0));
			}
		}
	}
}

TEST_CASE("CBO fixed UNION accepts more than two children and rejects recipe mismatches", "[cbo][cbo_setops]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT 3", binder);
	auto &outer = logical->Cast<LogicalSetOperation>();
	REQUIRE(outer.children.size() == 3);
	logical->ResolveOperatorTypes();
	REQUIRE(NativePhysicalPlanBuilder::IsSupported(outer, NativePhysicalImplementation::UNION_ALL, 3));
	REQUIRE_FALSE(NativePhysicalPlanBuilder::IsSupported(outer, NativePhysicalImplementation::UNION_DISTINCT, 3));
	REQUIRE_FALSE(NativePhysicalPlanBuilder::IsSupported(outer, NativePhysicalImplementation::UNION_ALL, 1));
	REQUIRE_FALSE(NativePhysicalPlanBuilder::IsSupported(outer, NativePhysicalImplementation::EXCEPT_ALL, 3));
	CostBasedOptimizerOptions options;
	options.optional_work_limit = 0;
	CostBasedOptimizer optimizer(*binder, *con.context, options);
	auto physical = optimizer.Optimize(std::move(logical));
	REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::UNION) == 1);
	REQUIRE(physical->Root().children.size() == 3);
	con.Rollback();
}

TEST_CASE("CBO explores bag set operation aggregation over opaque child groups", "[cbo][cbo_setop_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ca_bag(k INTEGER); INSERT INTO ca_bag VALUES(1),(1),(2),(NULL)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k FROM ca_bag EXCEPT ALL SELECT k FROM ca_bag", binder);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(logical));
	auto original = memo.GetRepresentativeExpressionId(root);
	auto original_children = memo.GetChildGroups(original);
	Optimizer native(*binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativeSetOperationRules(registry);
	NativeRuleSearch rules(native, memo, budget, registry);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	REQUIRE_FALSE(rules.GetCandidateRecords().empty());
	bool has_aggregate = false;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		if (memo.GetOperatorSnapshot(GroupExpressionId(i)).GetOperator().type ==
		    LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			has_aggregate = true;
		}
	}
	REQUIRE(has_aggregate);
	REQUIRE(memo.GetChildGroups(original) == original_children);
	REQUIRE(memo.ResolveGroup(memo.GetExpressionGroup(original)) == memo.ResolveGroup(root));
	con.Rollback();
}

TEST_CASE("CBO bag aggregate alternatives execute blocked copy expansion", "[cbo][cbo_setop_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ca_many(k INTEGER); INSERT INTO ca_many SELECT 1 FROM range(5000); "
	                          "CREATE TABLE ca_few(k INTEGER); INSERT INTO ca_few SELECT 1 FROM range(600)"));
	for (const auto &operation : {"EXCEPT ALL", "INTERSECT ALL"}) {
		auto sql = string("SELECT k FROM ca_many ") + operation + " SELECT k FROM ca_few";
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, sql, binder);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(logical));
		Optimizer native(*binder, *con.context);
		SearchBudget budget(*con.context, 100000);
		NativeRuleRegistry registry;
		RegisterNativeSetOperationRules(registry);
		NativeRuleSearch rules(native, memo, budget, registry);
		REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
		REQUIRE(rules.GetCandidateRecords().size() == 1);
		auto alternative = rules.GetCandidateRecords()[0].insertion.expression;
		auto selected = NativeRuleFragment::ExtractLogicalPlan(
		    memo, root,
		    [&](GroupId group) { return group == memo.ResolveGroup(root) ? alternative : GroupExpressionId(); }, budget,
		    *binder);
		CostBasedOptimizerOptions options;
		options.optional_work_limit = 0;
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(selected));
		REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::UNNEST) == 2);
		REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::WINDOW) == 0);
		REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::HASH_GROUP_BY) == 1);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = std::move(physical);
		con.Commit();
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().Count() == (string(operation) == "EXCEPT ALL" ? 4400 : 600));
			for (idx_t row = 0; row < result->Collection().Count(); row++) {
				REQUIRE(result->Collection().GetValue(0, row) == Value::INTEGER(1));
			}
		}
	}
}

TEST_CASE("CBO bag aggregate alternatives retain native equal-value legality", "[cbo][cbo_setop_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	vector<pair<string, bool>> expressions {{"1::INTEGER", true},          {"[1,NULL]", true},
	                                        {"{'k': [1,NULL]}", true},     {"1::DECIMAL(9,2)", true},
	                                        {"'-0.0'::DOUBLE", false},     {"[1::DOUBLE]", false},
	                                        {"INTERVAL '1 month'", false}, {"'a' COLLATE NOCASE", false}};
	for (auto &entry : expressions) {
		INFO(entry.first);
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, "SELECT " + entry.first + " EXCEPT ALL SELECT " + entry.first, binder);
		Memo memo;
		memo.InsertLogicalPlan(std::move(logical));
		Optimizer native(*binder, *con.context);
		SearchBudget budget(*con.context, 100000);
		NativeRuleRegistry registry;
		RegisterNativeSetOperationRules(registry);
		NativeRuleSearch rules(native, memo, budget, registry);
		REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
		REQUIRE(rules.GetCandidateRecords().size() == (entry.second ? 1 : 0));
	}
	con.Rollback();
}

TEST_CASE("CBO bag aggregate exploration honors quota and the disabled rule", "[cbo][cbo_setop_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT 1 EXCEPT ALL SELECT 1", binder);
	Memo memo;
	memo.InsertLogicalPlan(std::move(logical));
	auto expressions = memo.GetExpressionCount();
	Optimizer native(*binder, *con.context);
	idx_t quota = 100000;
	NativeRulePolicy policy;
	SECTION("zero optional quota") {
		quota = 0;
	}
	SECTION("disabled aggregate alternative") {
		policy.disabled.insert(OptimizerType::SET_OPERATION_AGGREGATE);
	}
	SearchBudget budget(*con.context, quota);
	NativeRuleRegistry registry;
	RegisterNativeSetOperationRules(registry);
	NativeRuleSearch rules(native, memo, budget, registry, policy);
	rules.Explore();
	REQUIRE(rules.GetCandidateRecords().empty());
	REQUIRE(memo.GetExpressionCount() == expressions);
	con.Rollback();
}

TEST_CASE("CBO transmits set operation filters to both source scans", "[cbo][cbo_filter_region]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cf_a AS SELECT i::INTEGER i FROM range(100) t(i); "
	                          "CREATE TABLE cf_b AS SELECT i::INTEGER i FROM range(50) t(i)"));
	for (const auto &sql : {"SELECT i FROM cf_a WHERE i=7 INTERSECT ALL SELECT i FROM cf_b",
	                        "SELECT * FROM (SELECT i FROM cf_a EXCEPT SELECT i FROM cf_b) t WHERE i=7"}) {
		INFO(sql);
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, sql, binder);
		CostBasedOptimizer optimizer(*binder, *con.context);
		auto physical = optimizer.Optimize(std::move(logical));
		idx_t filtered = 0;
		vector<reference<const PhysicalOperator>> pending {physical->Root()};
		while (!pending.empty()) {
			auto &op = pending.back().get();
			pending.pop_back();
			if (op.type == PhysicalOperatorType::TABLE_SCAN) {
				auto &scan = op.Cast<PhysicalTableScan>();
				filtered += scan.table_filters && scan.table_filters->HasFilters();
			}
			for (auto &child : op.children) {
				pending.push_back(child);
			}
		}
		REQUIRE(filtered == 2);
		REQUIRE(optimizer.GetInfo().had_incumbent);
		con.Rollback();
	}
}

TEST_CASE("CBO filter regions retain original scans and obey nested optimizer policy", "[cbo][cbo_filter_region]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cf_policy_a AS SELECT i::INTEGER i FROM range(100) t(i); "
	                          "CREATE TABLE cf_policy_b AS SELECT i::INTEGER i FROM range(50) t(i)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical =
	    BindOptimizerQuery(con, "SELECT i FROM cf_policy_a WHERE i=7 INTERSECT ALL SELECT i FROM cf_policy_b", binder);
	Memo memo;
	memo.InsertLogicalPlan(std::move(logical));
	vector<GroupExpressionId> scans;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		if (memo.GetOperatorSnapshot(GroupExpressionId(i)).GetOperator().type == LogicalOperatorType::LOGICAL_GET) {
			scans.emplace_back(i);
		}
	}
	REQUIRE(scans.size() == 2);
	auto right_index = memo.GetOperatorSnapshot(scans[1]).GetOperator().Cast<LogicalGet>().table_index;
	NativeRulePolicy policy;
	bool propagate_right = true;
	idx_t quota = 100000;
	SECTION("full policy") {
	}
	SECTION("pullup disabled by the caller policy") {
		policy.disabled.insert(OptimizerType::FILTER_PULLUP);
		propagate_right = false;
	}
	SECTION("pushdown disabled by the caller policy") {
		policy.disabled.insert(OptimizerType::FILTER_PUSHDOWN);
		propagate_right = false;
	}
	SECTION("zero optional quota") {
		quota = 0;
		propagate_right = false;
	}
	Optimizer native(*binder, *con.context);
	SearchBudget budget(*con.context, quota);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	NativeRuleSearch rules(native, memo, budget, registry, policy);
	REQUIRE(rules.Explore() == (quota ? SchedulerResult::COMPLETED : SchedulerResult::BUDGET_EXHAUSTED));
	bool right_filtered = false;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		auto &op = memo.GetOperatorSnapshot(GroupExpressionId(i)).GetOperator();
		if (op.type == LogicalOperatorType::LOGICAL_GET && op.Cast<LogicalGet>().table_index == right_index) {
			right_filtered = right_filtered || op.Cast<LogicalGet>().table_filters.HasFilters();
		}
	}
	REQUIRE(right_filtered == propagate_right);
	for (auto scan : scans) {
		REQUIRE_FALSE(memo.GetOperatorSnapshot(scan).GetOperator().Cast<LogicalGet>().table_filters.HasFilters());
	}
	con.Rollback();
}

TEST_CASE("CBO filter regions reject native pruning that loses source boundaries", "[cbo][cbo_filter_region]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cf_boundary(k INTEGER); INSERT INTO cf_boundary VALUES(1),(2)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(
	    con, "SELECT k FROM cf_boundary WHERE false INTERSECT ALL SELECT k FROM cf_boundary", binder);
	Memo memo;
	memo.InsertLogicalPlan(std::move(logical));
	auto count = memo.GetExpressionCount();
	Optimizer native(*binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	NativeRuleSearch rules(native, memo, budget, registry);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(rules.GetCandidateRecords().empty());
	REQUIRE(memo.GetExpressionCount() == count);
	con.Rollback();
}

TEST_CASE("CBO explores native ordered range splits under the optimizer policy", "[cbo][cbo_partition_split]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE cp_split AS SELECT i::INTEGER k FROM range(5000000) t(i)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k FROM cp_split ORDER BY k", binder);
	Memo memo;
	memo.InsertLogicalPlan(std::move(logical));
	auto expressions = memo.GetExpressionCount();
	Optimizer native(*binder, *con.context);
	idx_t quota = 100000;
	NativeRulePolicy policy;
	bool expected = true;
	SECTION("full policy") {
	}
	SECTION("disabled split") {
		policy.disabled.insert(OptimizerType::PARTITIONED_EXECUTION);
		expected = false;
	}
	SECTION("zero optional quota") {
		quota = 0;
		expected = false;
	}
	SearchBudget budget(*con.context, quota);
	NativeRuleRegistry registry;
	RegisterNativePartitionedExecutionRules(registry);
	NativeRuleSearch rules(native, memo, budget, registry, policy);
	REQUIRE(rules.Explore() == (quota ? SchedulerResult::COMPLETED : SchedulerResult::BUDGET_EXHAUSTED));
	bool found = false;
	for (auto &record : rules.GetCandidateRecords()) {
		auto source = memo.GetPartitionedOrderSource(record.insertion.expression);
		found = found || source.IsValid();
		REQUIRE(source == record.source);
		REQUIRE(memo.GetOperatorSnapshot(record.insertion.expression).GetOperator().type ==
		        LogicalOperatorType::LOGICAL_UNION);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		idx_t total_rows = 0;
		for (auto branch : memo.GetChildGroups(record.insertion.expression)) {
			auto order = memo.GetRepresentativeExpressionId(branch);
			auto filter = memo.GetRepresentativeExpressionId(memo.GetChildGroups(order)[0]);
			idx_t lower = 0;
			idx_t upper = 5000000;
			for (auto &predicate : memo.GetOperatorSnapshot(filter).GetOperator().expressions) {
				ExpressionIterator::VisitExpressionClass(
				    *predicate, ExpressionClass::BOUND_FUNCTION, [&](const Expression &expression) {
					    if (!BoundComparisonExpression::IsComparison(expression)) {
						    return;
					    }
					    auto &comparison = expression.Cast<BoundFunctionExpression>();
					    auto value = BoundComparisonExpression::Right(comparison)
					                     .Cast<BoundConstantExpression>()
					                     .GetValue()
					                     .GetValue<int32_t>();
					    if (comparison.GetExpressionType() == ExpressionType::COMPARE_LESSTHAN) {
						    upper = idx_t(value);
					    } else {
						    lower = idx_t(value);
					    }
				    });
			}
			auto view = statistics.GetGroupStatistics(branch);
			REQUIRE(view.rows.IsValid());
			REQUIRE(view.GetEstimatedRows() == upper - lower);
			total_rows += view.GetEstimatedRows();
		}
		REQUIRE(total_rows == 5000000);
		REQUIRE(statistics.GetExpressionStatistics(record.insertion.expression).GetEstimatedRows() == 5000000);
	}
	REQUIRE(found == expected);
	if (!expected) {
		REQUIRE(memo.GetExpressionCount() == expressions);
	}
	con.Rollback();
}

TEST_CASE("CBO partition scan pushdown retains native range cardinalities", "[cbo][cbo_partition_scan]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_scan AS SELECT i::INTEGER k FROM range(5000000) t(i)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k FROM cp_scan ORDER BY k", binder);
	Memo memo;
	memo.InsertLogicalPlan(std::move(logical));
	GroupExpressionId source;
	vector<GroupExpressionId> original_scans;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		auto id = GroupExpressionId(i);
		auto type = memo.GetOperatorSnapshot(id).GetOperator().type;
		if (type == LogicalOperatorType::LOGICAL_ORDER_BY) {
			source = id;
		} else if (type == LogicalOperatorType::LOGICAL_GET) {
			original_scans.push_back(id);
		}
	}
	REQUIRE(source.IsValid());
	auto candidate = NativeCandidatePlan::CreatePartitionedOrder(
	    memo, source, {Value::INTEGER(3932160)}, binder->GenerateTableIndex(), {}, {3932160, 1067840}, {0, 0});
	REQUIRE(memo.InsertEquivalentPlan(memo.GetExpressionGroup(source), std::move(candidate)));
	Optimizer native(*binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	RegisterNativeScanRules(registry);
	NativeRuleSearch rules(native, memo, budget, registry);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	idx_t pushed = 0;
	for (auto &record : rules.GetCandidateRecords()) {
		if (!memo.GetPartitionEstimate(record.source)) {
			continue;
		}
		auto current = record.insertion.expression;
		while (memo.GetOperatorSnapshot(current).GetOperator().type == LogicalOperatorType::LOGICAL_PROJECTION) {
			REQUIRE(memo.GetChildGroups(current).size() == 1);
			current = memo.GetRepresentativeExpressionId(memo.GetChildGroups(current)[0]);
		}
		const auto &op = memo.GetOperatorSnapshot(current).GetOperator();
		if (op.type != LogicalOperatorType::LOGICAL_GET || !op.Cast<LogicalGet>().table_filters.HasFilters()) {
			continue;
		}
		auto expected = statistics.GetGroupStatistics(record.target).GetEstimatedRows();
		auto view = statistics.GetExpressionStatistics(current);
		REQUIRE(view.rows.IsValid());
		REQUIRE(view.source == StatisticsSource::NATIVE_ESTIMATE);
		REQUIRE(view.GetEstimatedRows() == expected);
		pushed++;
	}
	REQUIRE(pushed >= 2);
	for (auto scan : original_scans) {
		REQUIRE_FALSE(memo.GetOperatorSnapshot(scan).GetOperator().Cast<LogicalGet>().table_filters.HasFilters());
	}
	con.Rollback();
}

TEST_CASE("CBO fixed range partitions restore hidden keys and execute repeatedly", "[cbo][cbo_partition_cover]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_fixed(k INTEGER,id INTEGER,s VARCHAR); "
	                          "INSERT INTO cp_fixed VALUES(-3,1,'low'),(0,2,'A'),(0,3,'a'),"
	                          "(5,4,chr(0)||'b'),(NULL,5,NULL),(NULL,6,'é')"));
	for (const auto &sql : {"SELECT s,k,id FROM cp_fixed ORDER BY k ASC NULLS LAST,id DESC",
	                        "SELECT s FROM cp_fixed ORDER BY k DESC NULLS FIRST,id ASC"}) {
		INFO(sql);
		auto expected = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		REQUIRE(expected->Collection().Count() == 6);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, sql, binder);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(logical));
		GroupExpressionId source;
		for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
			if (memo.GetOperatorSnapshot(GroupExpressionId(i)).GetOperator().type ==
			    LogicalOperatorType::LOGICAL_ORDER_BY) {
				source = GroupExpressionId(i);
			}
		}
		REQUIRE(source.IsValid());
		auto source_group = memo.GetExpressionGroup(source);
		auto candidate = NativeCandidatePlan::CreatePartitionedOrder(
		    memo, source, {Value::INTEGER(0), Value::INTEGER(3)}, binder->GenerateTableIndex());
		auto inserted = memo.InsertEquivalentPlan(source_group, std::move(candidate));
		REQUIRE(inserted);
		SearchBudget budget(*con.context, 0);
		auto selected = NativeRuleFragment::ExtractLogicalPlan(
		    memo, root,
		    [&](GroupId group) {
			    return group == memo.ResolveGroup(source_group) ? inserted->expression : GroupExpressionId();
		    },
		    budget, *binder);
		CostBasedOptimizerOptions options;
		options.optional_work_limit = 0;
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(selected));
		REQUIRE(optimizer.GetInfo().optional_work == 0);
		REQUIRE(physical->Root().types == expected->GetTypes());
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = std::move(physical);
		owner.properties.always_require_rebind = false;
		optional_ptr<const PhysicalOperator> selected_root = owner.physical_plan->Root();
		con.Commit();
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			REQUIRE(&data.physical_plan->Root() == selected_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().Count() == 6);
			auto actual_rows = result->Collection().GetRows();
			auto expected_rows = expected->Collection().GetRows();
			for (idx_t row = 0; row < 6; row++) {
				for (idx_t col = 0; col < result->ColumnCount(); col++) {
					REQUIRE(Value::NotDistinctFrom(actual_rows.GetValue(col, row), expected_rows.GetValue(col, row)));
				}
			}
		}
		config.get_result_collector = nullptr;
	}
}

TEST_CASE("CBO explores native compression around a materializing order", "[cbo][cbo_compression]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cc_order(k INTEGER,s VARCHAR); "
	                          "INSERT INTO cc_order VALUES(3,'B'),(1,'A'),(2,NULL)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT s,k FROM cc_order ORDER BY k", binder);
	CostBasedOptimizer optimizer(*binder, *con.context);
	auto physical = optimizer.Optimize(std::move(logical));
	REQUIRE(optimizer.GetInfo().logical_candidates > 0);
	REQUIRE(optimizer.GetInfo().had_incumbent);
	REQUIRE(physical->Root().types == vector<LogicalType> {LogicalType::VARCHAR, LogicalType::INTEGER});
	con.Rollback();
}

TEST_CASE("CBO compressed alternatives restore order aggregate join and collated outputs", "[cbo][cbo_compression]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cc_fixed(k INTEGER,s VARCHAR); "
	                          "INSERT INTO cc_fixed VALUES(3,'B'),(1,'A'),(2,NULL); "
	                          "CREATE TABLE cc_collated(s VARCHAR COLLATE NOCASE); "
	                          "INSERT INTO cc_collated VALUES('a'),('B'),(NULL)"));
	for (const auto &sql : {"SELECT s,k FROM cc_fixed ORDER BY k", "SELECT s FROM cc_fixed ORDER BY k",
	                        "SELECT s,count(*) FROM cc_fixed GROUP BY s ORDER BY s NULLS FIRST",
	                        "SELECT l.k,l.s,r.s FROM cc_fixed l JOIN cc_fixed r ON l.k=r.k ORDER BY l.k",
	                        "SELECT s FROM cc_collated ORDER BY s NULLS FIRST"}) {
		INFO(sql);
		auto expected = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, sql, binder);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(logical));
		Optimizer native(*binder, *con.context);
		SearchBudget budget(*con.context, 200000);
		NativeRuleRegistry registry;
		RegisterNativeCompressionRules(registry);
		NativeRuleSearch rules(native, memo, budget, registry);
		REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
		if (string(sql).find("cc_collated") == string::npos) {
			REQUIRE_FALSE(rules.GetCandidateRecords().empty());
		}
		unordered_map<idx_t, GroupExpressionId> choices;
		for (auto &record : rules.GetCandidateRecords()) {
			choices.emplace(memo.ResolveGroup(record.target).index, record.insertion.expression);
		}
		auto selected = NativeRuleFragment::ExtractLogicalPlan(
		    memo, root,
		    [&](GroupId group) {
			    auto entry = choices.find(group.index);
			    return entry == choices.end() ? GroupExpressionId() : entry->second;
		    },
		    budget, *binder);
		CostBasedOptimizerOptions options;
		options.optional_work_limit = 0;
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(selected));
		REQUIRE(physical->Root().types == expected->GetTypes());
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = std::move(physical);
		owner.properties.always_require_rebind = false;
		optional_ptr<const PhysicalOperator> selected_root = owner.physical_plan->Root();
		con.Commit();
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			REQUIRE(&data.physical_plan->Root() == selected_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().Count() == expected->Collection().Count());
			for (idx_t row = 0; row < result->Collection().Count(); row++) {
				for (idx_t col = 0; col < result->ColumnCount(); col++) {
					auto actual_value = result->Collection().GetValue(col, row);
					auto expected_value = expected->Collection().GetValue(col, row);
					REQUIRE(actual_value.IsNull() == expected_value.IsNull());
					if (!actual_value.IsNull()) {
						REQUIRE(actual_value == expected_value);
					}
				}
			}
		}
		config.get_result_collector = nullptr;
	}
}

TEST_CASE("CBO compression exploration obeys quota and native disabled options", "[cbo][cbo_compression]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cc_policy(k INTEGER,s VARCHAR); INSERT INTO cc_policy VALUES(1,'a')"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k,s FROM cc_policy ORDER BY k", binder);
	Memo memo;
	memo.InsertLogicalPlan(std::move(logical));
	auto count = memo.GetExpressionCount();
	idx_t quota = 100000;
	NativeRulePolicy policy;
	SECTION("zero quota") {
		quota = 0;
	}
	SECTION("compression disabled") {
		policy.disabled.insert(OptimizerType::COMPRESSED_MATERIALIZATION);
	}
	Optimizer native(*binder, *con.context);
	SearchBudget budget(*con.context, quota);
	NativeRuleRegistry registry;
	RegisterNativeCompressionRules(registry);
	NativeRuleSearch rules(native, memo, budget, registry, policy);
	REQUIRE(rules.Explore() == (quota ? SchedulerResult::COMPLETED : SchedulerResult::BUDGET_EXHAUSTED));
	REQUIRE(rules.GetCandidateRecords().empty());
	REQUIRE(memo.GetExpressionCount() == count);
	con.Rollback();
}
