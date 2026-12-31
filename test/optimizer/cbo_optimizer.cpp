#include "cbo_request_fixture.hpp"
#include "cbo_plan_fixture.hpp"
#include "duckdb/execution/operator/aggregate/physical_perfecthash_aggregate.hpp"
#include "cbo_cost_graph.hpp"
#include "duckdb/execution/operator/aggregate/physical_hash_aggregate.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "cbo_test_helpers.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/main/settings.hpp"
#include "catch.hpp"
#include "test_helpers.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/optimizer/partitioned_execution.hpp"
#include "duckdb/storage/storage_info.hpp"
#include "duckdb/optimizer/cbo/optimizer/cost_based_optimizer.hpp"
#include "duckdb/optimizer/compressed_materialization.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/optimizer/cbo/operators/native_implementation.hpp"
#include "duckdb/execution/operator/helper/physical_prepare.hpp"
#include "duckdb/execution/operator/scan/physical_column_data_scan.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_column_data_get.hpp"
#include "duckdb/planner/operator/logical_explain.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/profiler_extension.hpp"
#include "duckdb/common/tree_renderer.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/storage/statistics/node_statistics.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/search/memo_search.hpp"
#include "duckdb/optimizer/sampling_pushdown.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/optimizer/cbo/engine/physical_search_session.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_helper.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/common/multi_file/table_function_multi_file.hpp"

#include <limits>
#include <tuple>

using namespace duckdb;

namespace {
CostContext DirectFinalizationContext(const CostContext &prototype, const RequiredProperties &required,
                                      const SearchEnvironment &environment,
                                      vector<shared_ptr<const CostContext>> children) {
	auto result = prototype;
	result.state = CostContextState::COSTING;
	auto key = make_shared_ptr<OptimizationContextKey>(*prototype.key);
	key->required = required;
	key->environment = environment;
	result.key = std::move(key);
	result.children = std::move(children);
	return result;
}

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
class SelectedRowEstimateInspector : public PhysicalSearchSession {
public:
	SelectedRowEstimateInspector(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics)
	    : PhysicalSearchSession(context, memo, statistics) {
	}

	vector<SearchCandidate> GetSeedCandidates(GroupId group, const RequiredProperties &required,
	                                          const SearchEnvironment &environment, SearchBudget &budget,
	                                          optional_ptr<const cbo::PhysicalBinding> previous = nullptr) override {
		auto candidates = PhysicalSearchSession::GetSeedCandidates(group, required, environment, budget, previous);
		for (auto &candidate : candidates) {
			Wrap(candidate);
		}
		return candidates;
	}

	SearchCandidateBatch PrepareCandidate(GroupExpressionId physical, const RequiredProperties &required,
	                                      const SearchEnvironment &environment, SearchBudget &budget,
	                                      optional_ptr<RequestCursor> cursor = nullptr) override {
		auto batch = PhysicalSearchSession::PrepareCandidate(physical, required, environment, budget, cursor);
		for (auto &candidate : batch.candidates) {
			Wrap(candidate);
		}
		return batch;
	}

	SearchCandidateBatch GetEnforcers(const CostContext &selected, SearchBudget &budget,
	                                  optional_ptr<RequestCursor> cursor = nullptr) override {
		auto batch = PhysicalSearchSession::GetEnforcers(selected, budget, cursor);
		for (auto &candidate : batch.candidates) {
			Wrap(candidate);
		}
		return batch;
	}

	idx_t inspected = 0;
	idx_t inspected_projections = 0;
	idx_t inspected_sorts = 0;
	idx_t inspected_scalar = 0;
	idx_t inspected_enforcers = 0;
	idx_t inspected_unions = 0;

private:
	void Wrap(SearchCandidate &candidate) {
		if (candidate.cost.operation != CostOperation::PROJECTION &&
		    candidate.cost.operation != CostOperation::VECTOR_PROJECTION &&
		    candidate.cost.operation != CostOperation::UNION_ALL && candidate.cost.operation != CostOperation::SORT) {
			return;
		}
		auto finalize = std::move(candidate.pricing);
		auto parameters = candidate.parameters;
		auto cost = candidate.cost;
		auto derive = candidate.properties;
		auto implementation = candidate.implementation;
		candidate.pricing = cbo::MakeFixturePrice(
		    [this, finalize, cost, derive, parameters, implementation](
		        const CostContext &cost_context, SearchBudget &budget, bool initial) -> optional<FinalizedCandidate> {
			    const auto &context_key = *cost_context.key;
			    const auto &selected = cost_context.children;
			    const auto &required = context_key.required;
			    optional<FinalizedCandidate> result;
			    if (finalize) {
				    result = finalize.Evaluate(cost_context, budget, initial);
			    } else {
				    FinalizedCandidate value;
				    value.implementation = implementation;
				    value.parameters = parameters;
				    vector<reference<const DerivedProperties>> properties;
				    for (auto &child : selected) {
					    properties.push_back(child->properties);
				    }
				    value.properties = derive->Derive(required, properties);
				    value.cost = cost;
				    result = std::move(value);
			    }
			    if (result) {
				    REQUIRE_FALSE(selected.empty());
				    REQUIRE(result->cost.inputs.size() == selected.size());
				    double global_rows = 0;
				    double local_rows = 0;
				    bool unknown = false;
				    for (idx_t i = 0; i < selected.size(); i++) {
					    CAPTURE(result->cost.operation, selected[i]->expression.index, i);
					    REQUIRE(result->cost.inputs[i].global_rows == selected[i]->cost.global_rows);
					    REQUIRE(result->cost.inputs[i].local_rows == selected[i]->cost.local_rows);
					    REQUIRE(result->cost.inputs[i].has_unknown_rows == selected[i]->cost.statistics_unknown);
					    global_rows += selected[i]->cost.global_rows;
					    local_rows += selected[i]->cost.local_rows;
					    unknown = unknown || selected[i]->cost.statistics_unknown;
				    }
				    REQUIRE(result->cost.output.global_rows == global_rows);
				    REQUIRE(result->cost.output.local_rows == local_rows);
				    REQUIRE(result->cost.output.has_unknown_rows == unknown);
				    const auto &recipe = GetParameters(*result);
				    REQUIRE(recipe.estimated_cardinality == idx_t(global_rows));
				    inspected_enforcers += !recipe.enforced_order.keys.empty();
				    inspected_scalar += result->cost.operation == CostOperation::PROJECTION;
				    inspected++;
				    if (result->cost.operation == CostOperation::SORT) {
					    inspected_sorts++;
				    } else if (result->cost.operation == CostOperation::UNION_ALL) {
					    inspected_unions++;
				    } else {
					    inspected_projections++;
				    }
			    }
			    return result;
		    });
	}
};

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

TEST_CASE("CBO zero quota skips ordered scan scheduling regardless of partition rules", "[cbo][cbo_optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ordered_input AS SELECT i%10 k, i v FROM range(10000) t(i)"));
	auto plan = [&]() {
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(
		    con, "SELECT k, count(DISTINCT v) FROM ordered_input WHERE k>1 GROUP BY k ORDER BY k", binder);
		CostBasedOptimizerOptions options;
		options.optional_work_limit = 0;
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(logical));
		REQUIRE(physical);
		REQUIRE(optimizer.GetInfo().had_incumbent);
		REQUIRE(optimizer.GetInfo().optional_work == 0);
		REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::ORDER_BY) == 1);
		con.Rollback();
		return optimizer.GetInfo().mandatory_work;
	};
	const auto work = plan();
	DBConfig::GetConfig(*con.context).SetDisabledOptimizers({OptimizerType::PARTITIONED_EXECUTION});
	REQUIRE(plan() == work);
}

TEST_CASE("CBO registers each source once regardless of repeated table position",
          "[cbo][cbo_optimizer][cbo_inactive_exploration]") {
	const auto stages = GENERATE(0, 1, 2);
	CAPTURE(stages);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE r1 AS SELECT i FROM range(21) t(i); CREATE TABLE r2 AS FROM r1"));
	auto plan = [&](const string &middle) {
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(
		    con, "SELECT a.i,b.i,c.i FROM r1 a JOIN " + middle + " b ON a.i=b.i JOIN r2 c ON b.i=c.i", binder);
		CostBasedOptimizerOptions options;
		if (stages) {
			options.stages = vector<SearchStage> {{SearchStageId(0), vector<RuleId> {}}};
			if (stages == 2) {
				options.stages->push_back({SearchStageId(1)});
			}
		}
		if (stages != 1) {
			options.optional_work_limit = 0;
		}
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(logical));
		REQUIRE(physical);
		REQUIRE(optimizer.GetInfo().had_incumbent);
		REQUIRE(optimizer.GetInfo().logical_candidates == 0);
		con.Rollback();
		return optimizer.GetInfo().mandatory_work;
	};
	const auto early_repeat = plan("r1");
	CHECK(plan("r2") == early_repeat);
}

TEST_CASE("CBO shares filter analysis across grouping sets of column references",
          "[cbo][cbo_optimizer][cbo_group_filter_work]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT i,(i%2)::INTEGER j,0::INTEGER g,0::INTEGER h,"
	                          "0.125::DOUBLE v FROM range(128) t(i)"));
	auto plan = [&](const string &sets, const string &filter) {
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con,
		                                  "SELECT sum(0.1::DOUBLE),count(*) FILTER (WHERE " + filter +
		                                      "),sum(DISTINCT v) FROM t GROUP BY GROUPING SETS (" + sets + ")",
		                                  binder);
		CostBasedOptimizerOptions options;
		options.optional_work_limit = 0;
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(logical));
		REQUIRE(physical);
		REQUIRE(optimizer.GetInfo().had_incumbent);
		REQUIRE(optimizer.GetInfo().optional_work == 0);
		con.Rollback();
		return optimizer.GetInfo().mandatory_work;
	};
	auto extra_work = [&](const string &sets) {
		auto short_filter = plan(sets, "j>=0 AND j<2");
		auto long_filter = plan(sets, "j>=0 AND j<2 AND i>=0 AND i<128");
		REQUIRE(long_filter > short_filter);
		return long_filter - short_filter;
	};
	CHECK(extra_work("(g),(h),(g),(h),(g),(h),(g),(h)") == extra_work("(g),(h)"));
}

TEST_CASE("CBO reuses DISTINCT facts when scheduling MARK joins", "[cbo][cbo_optimizer][cbo_distinct_input]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE fact AS SELECT i, i%10 k FROM range(10000) t(i)"));
	auto plan = [&](const string &outputs) {
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(
		    con, "SELECT " + outputs + " FROM fact WHERE i<500 AND i IN (SELECT i FROM fact WHERE k=2)", binder);
		CostBasedOptimizerOptions options;
		options.optional_work_limit = 64;
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(logical));
		REQUIRE(physical);
		REQUIRE(optimizer.GetInfo().had_incumbent);
		con.Rollback();
		return optimizer.GetInfo().mandatory_work;
	};
	const auto first = plan("count(DISTINCT k), count(*)");
	CHECK(plan("count(*), count(DISTINCT k)") == first);
	const auto ordinary = plan("count(*)");
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='distinct_aggregate_rewrite'"));
	CHECK(plan("count(*)") == ordinary);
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
	INFO("selected=" << info.selected_cost << " incumbent=" << info.incumbent_cost << " work=" << info.optional_work
	                 << " outcome=" << idx_t(info.outcome));
	INFO(physical->Root().ToString());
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

TEST_CASE("CBO table function without a bind-data copy declaration is rejected before entering search",
          "[cbo][cbo_optimizer][cbo_a58_table_in_out_copy_gate]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT * FROM range(3) TABLESAMPLE SYSTEM (50 PERCENT)", binder);
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
	auto &get = OptimizerInputGet(*logical);
	REQUIRE(get.bind_data);
	get.function.supports_bind_data_copy = false;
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
			INFO("limit=" << limit << " selected=" << optimizer.GetInfo().selected_cost << " incumbent="
			              << optimizer.GetInfo().incumbent_cost << " work=" << optimizer.GetInfo().optional_work
			              << " outcome=" << idx_t(optimizer.GetInfo().outcome));
			INFO(physical->Root().ToString());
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

TEST_CASE("CBO statement entry preserves native wrappers and early results",
          "[cbo][cbo_optimizer][cbo_direct_statement]") {
	const auto mode = GENERATE(
	    std::make_tuple("EXPLAIN SELECT 17 AS answer", false, LogicalOperatorType::LOGICAL_EXPLAIN, "physical_plan"),
	    std::make_tuple("EXPLAIN SELECT 17 AS answer", true, LogicalOperatorType::LOGICAL_CHUNK_GET, "logical_opt"),
	    std::make_tuple("EXPLAIN (FORMAT cbo_single_plan) SELECT 17 AS answer", true,
	                    LogicalOperatorType::LOGICAL_EXPLAIN, "physical_plan"),
	    std::make_tuple("EXPLAIN (SQL) SELECT 17 AS answer", false, LogicalOperatorType::LOGICAL_CHUNK_GET, "sql"),
	    std::make_tuple("EXPLAIN ANALYZE SELECT 17 AS answer", false, LogicalOperatorType::LOGICAL_EXPLAIN, ""),
	    std::make_tuple("PREPARE r2_inspection_plan AS SELECT 17 AS answer", false,
	                    LogicalOperatorType::LOGICAL_PREPARE, ""));
	CAPTURE(std::get<0>(mode), std::get<1>(mode));
	DuckDB db(nullptr);
	Connection con(db);
	class SinglePlanRenderer : public TreeRenderer {
	public:
		void ToStreamInternal(RenderTree &, BaseTreeRenderer &) override {
		}
		bool RendersSinglePlan() override {
			return true;
		}
	};
	auto renderer = make_shared_ptr<ProfilerExtension>();
	renderer->create_renderer = [](ClientContext &) -> unique_ptr<TreeRenderer> {
		return make_uniq<SinglePlanRenderer>();
	};
	ProfilerExtension::Register(DBConfig::GetConfig(*con.context), "cbo_single_plan", std::move(renderer));
	if (std::get<1>(mode)) {
		REQUIRE_NO_FAIL(con.Query("SET explain_output='optimized_only'"));
	}
	con.BeginTransaction();
	CostBasedOptimizerOptions options;
	options.optional_work_limit = 0;
	const auto sql = std::get<0>(mode);
	const auto logical_type = std::get<2>(mode);
	const string expected_key = std::get<3>(mode);
	shared_ptr<Binder> inspect_binder;
	auto inspect_input = BindOptimizerQuery(con, sql, inspect_binder);
	CostBasedOptimizer inspect(*inspect_binder, *con.context, options);
	auto logical = inspect.OptimizeLogicalForInspection(std::move(inspect_input));
	REQUIRE(logical->type == logical_type);
	CHECK(inspect.GetInfo().optional_work == 0);
	CHECK_FALSE(inspect.GetInfo().physical_built);
	if (logical_type == LogicalOperatorType::LOGICAL_CHUNK_GET) {
		REQUIRE(logical->children.empty());
		const auto &data = *logical->Cast<LogicalColumnDataGet>().collection;
		REQUIRE(data.Count() == 1);
		auto rows = data.GetRows();
		CHECK(rows.GetValue(0, 0) == Value(expected_key));
		CHECK_FALSE(rows.GetValue(1, 0).ToString().empty());
	} else {
		REQUIRE(logical->children.size() == 1);
		CHECK(logical->children[0]->types == vector<LogicalType> {LogicalType::INTEGER});
		if (logical_type == LogicalOperatorType::LOGICAL_EXPLAIN && !std::get<1>(mode)) {
			CHECK_FALSE(logical->Cast<LogicalExplain>().logical_plan_opt.empty());
		}
	}

	shared_ptr<Binder> build_binder;
	auto build_input = BindOptimizerQuery(con, sql, build_binder);
	CostBasedOptimizer builder(*build_binder, *con.context, options);
	auto physical = builder.Optimize(std::move(build_input));
	CHECK(builder.GetInfo().physical_built);
	CHECK(builder.GetInfo().implementations == inspect.GetInfo().implementations);
	CHECK(builder.GetInfo().selected_cost == inspect.GetInfo().selected_cost);
	auto &root = physical->Root();
	CHECK(root.types == logical->types);
	if (logical_type == LogicalOperatorType::LOGICAL_PREPARE) {
		REQUIRE(root.type == PhysicalOperatorType::PREPARE);
		auto &cached = root.Cast<PhysicalPrepare>().prepared;
		REQUIRE(cached->physical_plan);
		CHECK(cached->types == vector<LogicalType> {LogicalType::INTEGER});
		CHECK(cached->physical_plan->Root().type == PhysicalOperatorType::PROJECTION);
	} else if (expected_key.empty()) {
		REQUIRE(root.type == PhysicalOperatorType::EXPLAIN_ANALYZE);
		REQUIRE(root.children.size() == 1);
		CHECK(root.children[0].get().type == PhysicalOperatorType::PROJECTION);
	} else {
		REQUIRE(root.type == PhysicalOperatorType::COLUMN_DATA_SCAN);
		auto &data = *root.Cast<PhysicalColumnDataScan>().collection;
		REQUIRE(data.Count() == 1);
		auto rows = data.GetRows();
		CHECK(rows.GetValue(0, 0) == Value(expected_key));
		if (logical_type == LogicalOperatorType::LOGICAL_CHUNK_GET) {
			const auto &logical_data = *logical->Cast<LogicalColumnDataGet>().collection;
			CHECK(rows.GetValue(1, 0) == logical_data.GetRows().GetValue(1, 0));
		} else if (!std::get<1>(mode)) {
			CHECK_FALSE(rows.GetValue(1, 0).ToString().empty());
		}
	}
	con.Rollback();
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

TEST_CASE("CBO search validates effective memory limits before reusing a selection",
          "[cbo][cbo_optimizer][cbo_memory_policy]") {
	const bool global = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='256MB'; SET operator_memory_limit='400MB'"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	Memo memo;
	auto root =
	    memo.InsertLogicalPlan(BindOptimizerQuery(con, "SELECT i, count(*) FROM range(1000) r(i) GROUP BY i", binder));
	SearchBudget budget(*con.context, 300000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	auto version = provider.GetVersion();
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.best);
	REQUIRE_NO_FAIL(con.Query("SET operator_memory_limit='300MB'"));
	REQUIRE(provider.GetVersion() == version);
	REQUIRE(engine.Optimize(root, required).best == selected.best);
	REQUIRE_NO_FAIL(con.Query(global ? "SET memory_limit='192MB'" : "SET operator_memory_limit='4MB'"));
	CHECK_THROWS_WITH(provider.GetVersion(), Catch::Contains("memory"));
	CHECK_THROWS_WITH(engine.Optimize(root, required), Catch::Contains("memory"));
	CHECK_THROWS_WITH(provider.GetParameters(*selected.best), Catch::Contains("memory"));
	PhysicalSearchSession fresh(*con.context, memo, statistics);
	REQUIRE(fresh.GetVersion() != version);
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='256MB'; RESET operator_memory_limit"));
	REQUIRE(provider.GetVersion() == version);
	con.Rollback();
}

TEST_CASE("CBO rejects changes to the operator memory limit during planning",
          "[cbo][cbo_optimizer][cbo_memory_policy]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='256MB'"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT i, count(*) FROM range(1000) r(i) GROUP BY i", binder);
	CostBasedOptimizer optimizer(*binder, *con.context);
	SECTION("metadata") {
		OptimizerInputGet(*logical).function.cardinality = [](ClientContext &context, const FunctionData *) {
			OperatorMemoryLimitSetting::SetLocal(context, Value("4MB"));
			return make_uniq<NodeStatistics>(1000);
		};
		REQUIRE_THROWS_WITH(optimizer.Optimize(std::move(logical)), Catch::Contains("memory"));
	}
	SECTION("extraction") {
		auto inspect = [&](const Memo &, const SearchEngine &, const CostContext &) {
			OperatorMemoryLimitSetting::SetLocal(*con.context, Value("4MB"));
		};
		REQUIRE_THROWS_WITH(optimizer.OptimizePhysicalSelectionForTesting(std::move(logical), inspect),
		                    Catch::Contains("memory"));
	}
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

TEST_CASE("CBO leaves physical construction of extension operators to their owner", "[cbo][cbo_extension_operator]") {
	class ExtensionInput final : public LogicalExtensionOperator {
	public:
		ExtensionInput(unique_ptr<LogicalOperator> input, idx_t &calls, bool fail) : calls(calls), fail(fail) {
			AddChild(std::move(input));
		}

		vector<ColumnBinding> GetColumnBindings() override {
			return children.at(0)->GetColumnBindings();
		}

		PhysicalOperator &CreatePlan(ClientContext &, PhysicalPlanGenerator &planner) override {
			calls++;
			auto &input = planner.CreatePlan(*children.at(0));
			if (fail) {
				throw InvalidInputException("Extension rejected its input");
			}
			return input;
		}

	protected:
		void ResolveTypes() override {
			types = children.at(0)->types;
		}

	private:
		idx_t &calls;
		bool fail;
	};

	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	auto prepared = con.Prepare("SELECT 0::BIGINT");
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT i + 5 FROM range(3) t(i)", binder);
	logical->ResolveOperatorTypes();
	REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *logical));
	idx_t calls = 0;
	bool fail = false;
	SECTION("extension root") {
		logical = make_uniq<ExtensionInput>(std::move(logical), calls, false);
	}
	SECTION("extension under a projection") {
		auto &child = logical->children.at(0);
		child = make_uniq<ExtensionInput>(std::move(child), calls, false);
	}
	SECTION("extension rejects a constructed child") {
		fail = true;
		logical = make_uniq<ExtensionInput>(std::move(logical), calls, true);
	}
	logical->ResolveOperatorTypes();
	REQUIRE_FALSE(CostBasedOptimizer::ShouldOptimize(*con.context, *logical));
	REQUIRE_FALSE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
	REQUIRE(calls == 0);
	PhysicalPlanGenerator generator(*con.context);
	if (fail) {
		REQUIRE_THROWS_WITH(generator.Plan(std::move(logical)), Catch::Contains("Extension rejected its input"));
		REQUIRE(calls == 1);
		con.Rollback();
		REQUIRE_NO_FAIL(con.Query("SELECT 1"));
		return;
	}
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = generator.Plan(std::move(logical));
	REQUIRE(calls == 1);
	con.Commit();
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {Value::BIGINT(5), Value::BIGINT(6), Value::BIGINT(7)}));
		CHECK(calls == 1);
	}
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

TEST_CASE("CBO bucket TopN counts complete leading key groups before paging", "[cbo][cbo_bucket_topn]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE bucket_input(k TINYINT, v INTEGER); "
	                          "INSERT INTO bucket_input SELECT nullif(i % 32, 0) - 16, nullif(i % 4101, 0) "
	                          "FROM range(131072) t(i)"));
	Connection reference(db);
	REQUIRE_NO_FAIL(reference.Query("SET threads=1; SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	for (auto order : {"k ASC NULLS FIRST, v DESC NULLS LAST", "k DESC NULLS LAST, v ASC NULLS FIRST"}) {
		for (idx_t offset : {4090, 65530, 126970, 131073}) {
			const auto sql =
			    "SELECT v,k FROM bucket_input ORDER BY " + string(order) + " LIMIT 25 OFFSET " + to_string(offset);
			auto expected = reference.Query(sql);
			REQUIRE_NO_FAIL(*expected);
			auto prepared = con.Prepare(sql);
			REQUIRE_FALSE(prepared->HasError());
			auto &config = ClientConfig::GetConfig(*con.context);
			idx_t calls = 0;
			config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
				calls++;
				REQUIRE(data.physical_plan->Root().ToString().find("Bucket") != string::npos);
				return PhysicalResultCollector::GetResultCollector(context, data);
			};
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				auto actual = prepared->Execute();
				REQUIRE_NO_FAIL(*actual);
				string error;
				REQUIRE(ColumnDataCollection::ResultEquals(expected->Collection(), actual->Collection(), error));
			}
			config.get_result_collector = nullptr;
			REQUIRE(calls == 2);
		}
	}
}

TEST_CASE("CBO bucket TopN sorts colliding integer prefixes across page boundaries", "[cbo][cbo_bucket_topn]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE wide_bucket AS SELECT "
	                          "CASE i%32 WHEN 0 THEN NULL WHEN 1 THEN -2147483648 WHEN 2 THEN 2147483647 "
	                          "ELSE (i-65536)*30001 END::INTEGER k, (131072-i)::INTEGER v FROM range(131072) t(i)"));
	Connection reference(db);
	REQUIRE_NO_FAIL(reference.Query("SET threads=1; SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	for (auto order : {"k ASC NULLS FIRST, v DESC", "k DESC NULLS LAST, v ASC"}) {
		for (idx_t offset : {4090, 30303, 65530, 126970}) {
			const auto sql =
			    "SELECT k,v FROM wide_bucket ORDER BY " + string(order) + " LIMIT 3100 OFFSET " + to_string(offset);
			auto plan = con.Query("EXPLAIN " + sql);
			REQUIRE_NO_FAIL(*plan);
			REQUIRE(plan->ToString().find("Bucket") != string::npos);
			auto expected = reference.Query(sql);
			auto actual = con.Query(sql);
			REQUIRE_NO_FAIL(*expected);
			REQUIRE_NO_FAIL(*actual);
			string error;
			REQUIRE(ColumnDataCollection::ResultEquals(expected->Collection(), actual->Collection(), error));
		}
	}
}

TEST_CASE("CBO bucket TopN preserves reordered compact suffix keys", "[cbo][cbo_bucket_topn]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE suffix_input AS SELECT i::INTEGER v, "
	                          "nullif(i%16,0)::TINYINT t, (100000 + (i%256)*1024)::INTEGER k FROM range(131072) t(i)"));
	Connection reference(db);
	REQUIRE_NO_FAIL(reference.Query("SET threads=1; SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	for (auto sql : {"SELECT v,t,k FROM suffix_input ORDER BY k DESC,t NULLS FIRST,v LIMIT 100 OFFSET 65499",
	                 "SELECT t,k FROM suffix_input ORDER BY k,t DESC NULLS LAST LIMIT 100 OFFSET 65499"}) {
		auto plan = con.Query("EXPLAIN " + string(sql));
		REQUIRE_NO_FAIL(*plan);
		REQUIRE(plan->ToString().find("Bucket") != string::npos);
		auto expected = reference.Query(sql);
		auto actual = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		REQUIRE_NO_FAIL(*actual);
		string error;
		REQUIRE(ColumnDataCollection::ResultEquals(expected->Collection(), actual->Collection(), error));
	}
}

TEST_CASE("CBO bucket TopN leaves shallow, parallel and unsupported orderings alone", "[cbo][cbo_bucket_topn]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE bucket_controls AS SELECT (i%32)::TINYINT k, "
	                          "i::INTEGER v FROM range(131072) t(i); SET debug_enable_cbo=true"));
	auto check = [&](const string &keys, idx_t offset) {
		auto result = con.Query("EXPLAIN SELECT k,v FROM bucket_controls ORDER BY " + keys + " LIMIT 5 OFFSET " +
		                        to_string(offset));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->ToString().find("Bucket") == string::npos);
	};
	check("k,v", 1);
	check("v,v", 65536);
	REQUIRE_NO_FAIL(con.Query("SET threads=2"));
	check("k,v", 65536);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET disabled_optimizers='top_n'"));
	check("k,v", 65536);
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

TEST_CASE("CBO weighs dense slots against hash setup and keeps DISTINCT deduplication on hash",
          "[cbo][cbo_optimizer][cbo_perfect_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE co_sparse(k BIGINT,v INTEGER); "
	                          "INSERT INTO co_sparse VALUES(-9000000000,1),(9000000000,2); "
	                          "CREATE TABLE co_sparse_legal(k INTEGER); INSERT INTO co_sparse_legal VALUES(0),(1000);"
	                          "CREATE TABLE co_sparse_wide(k INTEGER); INSERT INTO co_sparse_wide VALUES(0),(200000)"));
	const auto threshold = GENERATE(0, 12, 18);
	CAPTURE(threshold);
	REQUIRE_NO_FAIL(con.Query("SET perfect_ht_threshold=" + to_string(threshold)));
	const vector<string> queries {"SELECT k,sum(v) FROM co_sparse GROUP BY k",
	                              "SELECT k,count(*) FROM co_sparse_legal GROUP BY k",
	                              "SELECT v,count(DISTINCT k) FROM co_sparse GROUP BY v",
	                              "SELECT v,count(*) FROM co_sparse GROUP BY GROUPING SETS((v),())",
	                              "SELECT k,count(*) FROM co_sparse_wide GROUP BY k"};
	auto tuples = [](QueryResult &result) {
		vector<string> rows;
		for (idx_t row = 0; row < result.Collection().Count(); row++) {
			string tuple;
			for (idx_t column = 0; column < result.ColumnCount(); column++) {
				auto value = result.Collection().GetValue(column, row).ToString();
				tuple += std::to_string(value.size()) + ":" + value;
			}
			rows.push_back(std::move(tuple));
		}
		std::sort(rows.begin(), rows.end());
		return rows;
	};
	for (idx_t shape = 0; shape < queries.size(); shape++) {
		const auto &sql = queries[shape];
		CAPTURE(sql);
		auto expected = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		optional_ptr<PhysicalOperator> fixed;
		{
			shared_ptr<Binder> binder;
			auto logical = BindOptimizerQuery(con, sql, binder);
			CostBasedOptimizer optimizer(*binder, *con.context);
			auto physical = optimizer.Optimize(std::move(logical));
			// A grouping-set cascade can use a dense producer, unlike the original multi-set aggregate.
			const bool dense = threshold > 0 && (shape == 1 || shape == 2 || shape == 3);
			if (shape == 3 && dense) {
				REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::UNION) == 1);
			}
			REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::PERFECT_HASH_GROUP_BY) ==
			        idx_t(dense));
			REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::HASH_GROUP_BY) ==
			        (shape == 2 ? 2 : 1) - idx_t(dense));
			if (shape == 2) {
				idx_t deduplications = 0;
				idx_t ordinary_counts = 0;
				vector<reference<const PhysicalOperator>> nodes {physical->Root()};
				while (!nodes.empty()) {
					auto &node = nodes.back().get();
					nodes.pop_back();
					if (node.type == PhysicalOperatorType::PERFECT_HASH_GROUP_BY) {
						auto &data = node.Cast<PhysicalPerfectHashAggregate>();
						REQUIRE(data.groups.size() == 1);
						REQUIRE(data.aggregates.size() == 1);
						REQUIRE_FALSE(data.aggregates[0]->Cast<BoundAggregateExpression>().IsDistinct());
						ordinary_counts++;
					} else if (node.type == PhysicalOperatorType::HASH_GROUP_BY) {
						const auto &data = node.Cast<PhysicalHashAggregate>().grouped_aggregate_data;
						deduplications += data.groups.size() == 2 && data.aggregates.empty();
						if (data.groups.size() == 1 && data.aggregates.size() == 1) {
							const auto &aggregate = data.aggregates[0]->Cast<BoundAggregateExpression>();
							REQUIRE_FALSE(aggregate.IsDistinct());
							ordinary_counts++;
						}
					}
					for (auto &child : node.children) {
						nodes.push_back(child.get());
					}
				}
				REQUIRE(deduplications == 1);
				REQUIRE(ordinary_counts == 1);
			}
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = std::move(physical);
			owner.properties.always_require_rebind = false;
			fixed = owner.physical_plan->Root();
		}
		con.Commit();
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			REQUIRE(&data.physical_plan->Root() == fixed.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto actual = prepared->Execute();
			REQUIRE_NO_FAIL(*actual);
			REQUIRE(actual->GetTypes() == expected->GetTypes());
			CHECK(tuples(*actual) == tuples(*expected));
		}
		config.get_result_collector = nullptr;
	}
}

TEST_CASE("CBO aggregate winners execute fixed and ordered states after search destruction",
          "[cbo][cbo_optimizer][cbo_perfect_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_perfect_exec(k INTEGER,v INTEGER); "
	                          "INSERT INTO co_perfect_exec SELECT (i%4)-2,i%11 FROM range(10000) t(i); "
	                          "INSERT INTO co_perfect_exec VALUES(NULL,12),(-2,NULL),(NULL,NULL)"));
	bool ordered_state = false;
	string aggregates = "sum(v),count(*),min(v),max(v)";
	SECTION("fixed state perfect hash") {
	}
	SECTION("ordered state hash") {
		ordered_state = true;
		aggregates = "sum(v),count(*),list(v ORDER BY v DESC NULLS FIRST)";
	}
	const string sql = "SELECT k," + aggregates + " FROM co_perfect_exec GROUP BY k ORDER BY k NULLS FIRST";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	optional_ptr<const PhysicalOperator> fixed_root;
	{
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, sql, binder);
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
		CostBasedOptimizer optimizer(*binder, *con.context);
		auto physical = optimizer.Optimize(std::move(logical));
		REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::PERFECT_HASH_GROUP_BY) ==
		        (ordered_state ? 0 : 1));
		REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::HASH_GROUP_BY) ==
		        (ordered_state ? 1 : 0));
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = std::move(physical);
		owner.properties.always_require_rebind = false;
		fixed_root = owner.physical_plan->Root();
	}
	con.Commit();
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == fixed_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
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
	config.get_result_collector = nullptr;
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
					if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
						continue;
					}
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
				PhysicalSearchSession provider(*con.context, memo, statistics);
				REQUIRE(source_alias.IsValid());
				RequiredProperties alias_request;
				alias_request.columns = alias_columns;
				alias_request.single_value_partitions = {alias_partition};
				SearchEngine alias_search(memo, statistics, budget, provider);
				auto alias_result = alias_search.Optimize(source_alias, alias_request);
				REQUIRE(alias_result.best);
				auto mapping = memo.GetGroupSlotMapping(source_alias, memo.ResolveGroup(source_alias));
				REQUIRE(alias_result.best->key->required.single_value_partitions ==
				        vector<idx_t> {mapping[alias_partition]});
				REQUIRE(alias_result.best->properties.single_value_partitions ==
				        vector<idx_t> {mapping[alias_partition]});
				for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
					if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
						continue;
					}
					auto id = GroupExpressionId(i);
					if (memo.GetOperatorSnapshot(id).GetOperator().type !=
					    LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
						continue;
					}
					auto group = memo.GetExpressionGroup(id);
					RequiredProperties required;
					required.columns = provider.GetOutputColumns(group, budget);
					auto batch = CollectCandidatesForTest(provider, memo, group, required, {}, budget);
					bool partitioned = false;
					for (auto &candidate : batch.candidates) {
						auto implementation = provider.GetParameters(candidate).implementation;
						if (implementation == NativePhysicalImplementation::PARTITIONED_AGGREGATE) {
							partitioned = true;
							CHECK(candidate.cost.output.local_rows == 2);
							INFO("partitioned input=" << candidate.cost.inputs[0].local_rows
							                          << " output=" << candidate.cost.output.local_rows
							                          << " extra=" << candidate.cost.extra_cpu_work);
							auto child = candidate.RequestChild(
							    statistics, 0, OptimizationContextKey {GroupId(), required},
							    vector<shared_ptr<const CostContext>>(candidate.children.size()));
							REQUIRE_FALSE(child.required.single_value_partitions.empty());
							auto seed = FirstSeedForTest(provider, candidate.children[0], child.required, {}, budget);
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

TEST_CASE("CBO plain file filter pushdown preserves shared scan identity", "[cbo][cbo_optimizer][cbo_scan_pushdown]") {
	DuckDB db(nullptr);
	if (ExtensionHelper::LoadExtension(db, "parquet") != ExtensionLoadResult::LOADED_EXTENSION) {
		SKIP_TEST("require parquet");
	}
	Connection con(db);
	auto path = "'" + StringUtil::Replace(TestCreatePath("cbo_scan_identity.parquet"), "'", "''") + "'";
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT 42 AS k) TO " + path + " (FORMAT parquet)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(
	    con, "SELECT k FROM read_parquet(" + path + ", filename=false, hive_partitioning=false)", binder);
	auto &get = OptimizerInputGet(*logical);
	auto original = get.bind_data;
	vector<unique_ptr<Expression>> filters;
	filters.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	REQUIRE(get.function.pushdown_complex_filter);
	get.function.pushdown_complex_filter(*con.context, get, get.bind_data.get(), filters);
	REQUIRE(get.bind_data.shares_with(original));
	REQUIRE(filters.size() == 1);
	con.Rollback();
}

TEST_CASE("CBO retains file tuple bounds through integer key projections", "[cbo][cbo_file_bound]") {
	DuckDB db(nullptr);
	if (ExtensionHelper::LoadExtension(db, "parquet") != ExtensionLoadResult::LOADED_EXTENSION) {
		SKIP_TEST("require parquet");
	}
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto path = "'" + StringUtil::Replace(TestCreatePath("cbo_tuple_bound.parquet"), "'", "''") + "'";
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT i//2048*1000000 AS a, i//2048*1000000 AS b FROM range(8192) t(i)) TO " +
	                          path + " (FORMAT parquet, ROW_GROUP_SIZE 2048)"));
	con.BeginTransaction();
	for (const string key : {"a::INTEGER", "TRY_CAST(a AS INTEGER)", "a+1"}) {
		CAPTURE(key);
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(
		    con, "SELECT x,b,count(*) FROM (SELECT " + key + " AS x,b FROM read_parquet(" + path + ")) p GROUP BY x,b",
		    binder);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(logical));
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		const auto rows = statistics.GetGroupStatistics(root).GetEstimatedRows();
		if (key == "a::INTEGER") {
			CHECK(rows == 4);
		} else {
			CHECK(rows > 4);
		}
	}
	con.Rollback();
}

TEST_CASE("CBO bounds multi-column file filters by surviving row groups", "[cbo][cbo_scan_pushdown][cbo_file_bound]") {
	DuckDB db(nullptr);
	if (ExtensionHelper::LoadExtension(db, "parquet") != ExtensionLoadResult::LOADED_EXTENSION) {
		SKIP_TEST("require parquet");
	}
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto path = "'" + StringUtil::Replace(TestCreatePath("cbo_file_bound.parquet"), "'", "''") + "'";
	REQUIRE_NO_FAIL(
	    con.Query("COPY (SELECT i, i%2=0 flag, CASE WHEN i=0 THEN 100 ELSE 0 END k FROM range(20480) t(i)) TO " + path +
	              " (FORMAT parquet, ROW_GROUP_SIZE 2048)"));
	for (bool disabled : {false, true}) {
		if (disabled) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='statistics_propagation'"));
		}
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, "SELECT i FROM read_parquet(" + path + ") WHERE k>50 AND flag", binder);
		CostBasedOptimizer optimizer(*binder, *con.context, CostBasedOptimizerOptions());
		auto plan = optimizer.Optimize(std::move(logical));
		reference<PhysicalOperator> current = plan->Root();
		while (current.get().children.size() == 1) {
			current = current.get().children[0].get();
		}
		REQUIRE(current.get().type == PhysicalOperatorType::TABLE_SCAN);
		if (disabled) {
			CHECK(current.get().estimated_cardinality > 2048);
		} else {
			CHECK(current.get().estimated_cardinality == 2048);
		}
		con.Rollback();
	}
}

TEST_CASE("CBO prunes file view payload while preserving filter inputs", "[cbo][cbo_optimizer][cbo_scan_pushdown]") {
	DuckDB db(nullptr);
	if (ExtensionHelper::LoadExtension(db, "parquet") != ExtensionLoadResult::LOADED_EXTENSION) {
		SKIP_TEST("require parquet");
	}
	Connection con(db);
	auto path = "'" + StringUtil::Replace(TestCreatePath("cbo_view_projection.parquet"), "'", "''") + "'";
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT i AS k, i%2 AS flag, i::VARCHAR AS payload FROM range(10) t(i)) TO " +
	                          path + " (FORMAT parquet)"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE VIEW file_input AS SELECT * FROM read_parquet(" + path + "); SET debug_enable_cbo=true"));
	const auto prune = GENERATE(false, true);
	if (!prune) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='unused_columns'"));
	}
	idx_t columns = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		reference<PhysicalOperator> input(data.physical_plan->Root());
		while (input.get().type != PhysicalOperatorType::TABLE_SCAN && input.get().children.size() == 1) {
			input = input.get().children[0].get();
		}
		if (input.get().type == PhysicalOperatorType::TABLE_SCAN) {
			columns = input.get().Cast<PhysicalTableScan>().column_ids.size();
		}
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	auto result = con.Query("SELECT k FROM file_input WHERE flag=1 ORDER BY k");
	config.get_result_collector = nullptr;
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(*result, 0, {1, 3, 5, 7, 9}));
	REQUIRE(columns == (prune ? 2 : 3));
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

TEST_CASE("CBO prices optional disjunctions from skippable row groups without changing scan cardinality",
          "[cbo][cbo_optimizer][cbo_scan_pushdown]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE zones AS SELECT i, i % 10 AS j FROM range(368640) t(i)"));
	auto check = [&](const string &predicate, bool prunable) {
		for (bool pruning : {false, true}) {
			CAPTURE(predicate, pruning, prunable);
			con.BeginTransaction();
			shared_ptr<Binder> binder;
			auto plan = BindOptimizerQuery(con, "SELECT count(*) FROM zones WHERE " + predicate, binder);
			CostBasedOptimizerOptions options;
			options.enable_pruning = pruning;
			CostBasedOptimizer optimizer(*binder, *con.context, options);
			auto inspect = [&](const Memo &, const SearchEngine &, const CostContext &winner) {
				reference<const CostContext> node = winner;
				while (!node.get().children.empty()) {
					REQUIRE(node.get().children.size() == 1);
					node = *node.get().children[0];
				}
				auto &scan = node.get().input;
				REQUIRE(scan.operation == CostOperation::SCAN);
				CHECK(scan.output.local_rows == 368640);
				REQUIRE(bool(scan.scan_work) == prunable);
				if (prunable) {
					CHECK(scan.scan_work->synopsis_gets == 3);
					CHECK(scan.scan_work->base_bytes == 245760 * scan.output.width_bytes);
				}
			};
			optimizer.OptimizePhysicalSelectionForTesting(std::move(plan), inspect);
			con.Rollback();
		}
	};
	check("i < 10 OR i >= 368630", true);
	check("j < 2 OR j >= 8", false);
	check("i IN (1, 368630)", true);
	check("j IN (1, 8)", false);
	REQUIRE_NO_FAIL(con.Query("UPDATE zones SET i=0 WHERE i=150000"));
	check("i < 10 OR i >= 368630", false);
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
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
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
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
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
	REQUIRE(NativeAdmission::IsSupported(outer, NativePhysicalImplementation::UNION_ALL, 3));
	REQUIRE_FALSE(NativeAdmission::IsSupported(outer, NativePhysicalImplementation::UNION_DISTINCT, 3));
	REQUIRE_FALSE(NativeAdmission::IsSupported(outer, NativePhysicalImplementation::UNION_ALL, 1));
	REQUIRE_FALSE(NativeAdmission::IsSupported(outer, NativePhysicalImplementation::EXCEPT_ALL, 3));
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
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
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

TEST_CASE("CBO bag aggregate resumes with a reversed opaque input and duplicate NULL rows",
          "[cbo][cbo_setop_aggregate][cbo_bag_resume]") {
	const bool intersect = GENERATE(false, true);
	const auto allowance = GENERATE(idx_t(100000), idx_t(12), idx_t(16));
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE bag_l(k INTEGER,v INTEGER); "
	                          "INSERT INTO bag_l VALUES (1,10),(1,10),(1,10),(NULL,12),(NULL,12),(2,20); "
	                          "CREATE TABLE bag_r(k INTEGER,v INTEGER); "
	                          "INSERT INTO bag_r VALUES (10,1),(10,1),(12,NULL),(2,20)"));
	auto sql =
	    string("SELECT k,v FROM bag_l ") + (intersect ? "INTERSECT ALL" : "EXCEPT ALL") + " SELECT v,k FROM bag_r";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, sql, binder);
	logical->ResolveOperatorTypes();
	// Both right-side projections must consume the same scan occurrence.
	auto setop = NativeOperatorSnapshot::CaptureOperator(std::move(logical));
	auto rhs = NativeOperatorSnapshot::CaptureOperator(std::move(setop.children[1]));
	auto permuted = rhs.snapshot->CopyOperatorWithoutChildren();
	auto &projection = permuted->Cast<LogicalProjection>();
	projection.table_index = binder->GenerateTableIndex();
	std::swap(projection.expressions.at(0), projection.expressions.at(1));
	projection.children.push_back(
	    make_uniq<LogicalEmptyResult>(rhs.children[0]->types, rhs.children[0]->GetColumnBindings()));
	permuted->ResolveOperatorTypes();
	Memo memo;
	auto scan = memo.InsertLogicalPlan(std::move(rhs.children[0]));
	auto canonical =
	    memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(std::move(permuted)).snapshot, {scan}).group;
	auto right = memo.InsertGroupExpression(std::move(rhs.snapshot), {scan}).group;
	auto left = memo.InsertLogicalPlan(std::move(setop.children[0]));
	auto root = memo.InsertGroupExpression(std::move(setop.snapshot), {left, right}).group;
	memo.MergeGroups(canonical, right, {1, 0});
	REQUIRE(memo.GetGroupSlotMapping(right, memo.ResolveGroup(right)) == vector<idx_t> {1, 0});
	Optimizer native(*binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativeSetOperationRules(registry);
	NativeRuleSearch rules(native, memo, budget, registry);
	auto &jobs = rules.GetMemoSearch();
	jobs.Prepare();
	SearchScheduler scheduler(budget);
	jobs.ScheduleExploration(scheduler, root);
	auto revision = memo.GetRevision();
	idx_t pauses = 0;
	for (; pauses < 512; pauses++) {
		SearchBudget::WorkScope scope(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		if (scheduler.ExecuteTasks() == SchedulerResult::COMPLETED) {
			break;
		}
		if (rules.GetCandidateRecords().empty()) {
			CHECK(memo.GetRevision() == revision);
		}
	}
	CAPTURE(intersect, allowance);
	REQUIRE(pauses < 512);
	CHECK((pauses > 1) == (allowance < 100000));
	REQUIRE(rules.GetCandidateRecords().size() == 1);
	auto &record = rules.GetCandidateRecords().front();
	CHECK(record.output_mapping == vector<idx_t> {0, 1});
	auto selected = NativeRuleFragment::ExtractLogicalPlan(
	    memo, root,
	    [&](GroupId group) {
		    return group == memo.ResolveGroup(root) ? record.insertion.expression : GroupExpressionId();
	    },
	    budget, *binder);
	CostBasedOptimizerOptions options;
	options.optional_work_limit = 0;
	CostBasedOptimizer optimizer(*binder, *con.context, options);
	auto physical = optimizer.Optimize(std::move(selected));
	REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::HASH_GROUP_BY) == 1);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = std::move(physical);
	con.Commit();
	auto result = prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	vector<string> rows;
	for (idx_t i = 0; i < result->Collection().Count(); i++) {
		rows.push_back(result->Collection().GetValue(0, i).ToString() + "," +
		               result->Collection().GetValue(1, i).ToString());
	}
	std::sort(rows.begin(), rows.end());
	const vector<string> expected {"1,10", intersect ? "1,10" : "2,20", "NULL,12"};
	CHECK(rows == expected);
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
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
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
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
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

TEST_CASE("CBO range selection resumes at each checkpoint with the native range boundaries",
          "[cbo][cbo_partition_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	const auto group_size = to_string(DEFAULT_ROW_GROUP_SIZE);
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=1; CREATE TABLE pt_keys AS SELECT i::INTEGER k, (i%10)::INTEGER v, (i//2000000)::INTEGER d,"
	    " (i%10 + IF(i<5000000,0,9))::INTEGER touching, (i%10 + IF(i<5000000,0,10))::INTEGER separated,"
	    " IF(i < " +
	    group_size + ", 0, (i // " + group_size +
	    ") * 100 + i % 140)::INTEGER staggered,"
	    " CASE WHEN i=0 THEN 4900000 ELSE i END AS j, "
	    "CASE WHEN i=0 THEN 9000000 ELSE i END AS w, "
	    "CASE WHEN i IN (0,2000000) THEN i+500000 ELSE i END AS u FROM range(10000000) t(i)"));
	con.BeginTransaction();
	const auto staggered = "SELECT staggered FROM pt_keys ORDER BY staggered";
	const auto touching = "SELECT touching FROM pt_keys ORDER BY touching";
	for (const string sql :
	     {touching, staggered, "SELECT separated FROM pt_keys ORDER BY separated", "SELECT d FROM pt_keys ORDER BY d",
	      "SELECT u FROM pt_keys ORDER BY u", "SELECT w FROM pt_keys ORDER BY w",
	      "SELECT j FROM pt_keys ORDER BY j DESC", "SELECT k FROM pt_keys ORDER BY k",
	      "SELECT sum(k) OVER (PARTITION BY v,k) FROM pt_keys"}) {
		CAPTURE(sql);
		shared_ptr<Binder> binder;
		auto plan = BindOptimizerQuery(con, sql, binder);
		plan->ResolveOperatorTypes();
		Optimizer native(*binder, *con.context);
		PartitionedExecution partition(native, plan);
		reference<LogicalOperator> current(*plan);
		while (current.get().type != LogicalOperatorType::LOGICAL_ORDER_BY &&
		       current.get().type != LogicalOperatorType::LOGICAL_WINDOW) {
			current = *current.get().children.at(0);
		}
		auto expected = partition.GetRangePartitions(current.get());
		REQUIRE(expected.boundaries.empty() == (sql == touching));
		if (sql == "SELECT w FROM pt_keys ORDER BY w") {
			REQUIRE_FALSE(expected.overlaps.empty());
			CHECK(expected.overlaps.front() > 0);
		}
		if (current.get().type == LogicalOperatorType::LOGICAL_WINDOW) {
			CHECK(expected.key_index == 1);
		}
		vector<reference<const LogicalOperator>> chain;
		for (;;) {
			chain.emplace_back(current.get());
			if (current.get().children.empty()) {
				break;
			}
			current = *current.get().children[0];
		}
		struct Stop {};
		shared_ptr<PartitionedExecution::RangeProgress> progress;
		optional<OrderPartitionInfo> result;
		idx_t steps = 0;
		for (; steps < 10000 && !result; steps++) {
			bool paid = false;
			try {
				result = PartitionedExecution::GetRangePartitions(
				    native, chain, 10000000, {},
				    [&]() {
					    if (paid) {
						    throw Stop();
					    }
					    paid = true;
				    },
				    progress);
			} catch (const Stop &) {
				REQUIRE(progress);
			}
		}
		REQUIRE(result);
		if (sql == staggered) {
			// Fetch and collect each group, discover and merge two runs, then grow ranges with lookahead.
			const auto groups = (10000000 + DEFAULT_ROW_GROUP_SIZE - 1) / DEFAULT_ROW_GROUP_SIZE;
			CHECK(steps <= 10 * groups + chain.size() + 1);
		}
		if (sql == touching) {
			// Fetch and collect each row group without a third pass over the endpoints.
			const auto groups = (10000000 + DEFAULT_ROW_GROUP_SIZE - 1) / DEFAULT_ROW_GROUP_SIZE;
			CHECK(steps < 3 * groups);
		}
		REQUIRE_FALSE(progress);
		CHECK(result->key_index == expected.key_index);
		CHECK(result->boundaries == expected.boundaries);
		CHECK(result->row_counts == expected.row_counts);
		CHECK(result->overlaps == expected.overlaps);
	}
	con.Rollback();
}

TEST_CASE("CBO retains range candidates for ordered and nearly ordered statistics at fixed quotas",
          "[cbo][cbo_partition_ordered_budget]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE pt_runs AS SELECT i::INTEGER k, "
	                          "CASE WHEN i=0 THEN 4900000 ELSE i END AS j FROM range(10000000) t(i)"));
	con.BeginTransaction();
	// First publication budgets measured before the resumable range sort.
	for (const auto &entry : vector<pair<string, idx_t>> {{"SELECT k FROM pt_runs ORDER BY k", 1771},
	                                                      {"SELECT j FROM pt_runs ORDER BY j DESC", 1601},
	                                                      {"SELECT sum(k) OVER (PARTITION BY k) FROM pt_runs", 1749}}) {
		idx_t published = 0;
		for (idx_t slice : {100000, 1, 7}) {
			CAPTURE(entry.first, entry.second, slice);
			shared_ptr<Binder> binder;
			auto plan = BindOptimizerQuery(con, entry.first, binder);
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(plan));
			Optimizer native(*binder, *con.context);
			SearchBudget budget(*con.context, entry.second);
			NativeRuleRegistry registry;
			RegisterNativePartitionedExecutionRules(registry);
			NativeRuleSearch rules(native, memo, budget, registry);
			for (idx_t i = 0; i <= entry.second && !budget.IsExhausted(); i++) {
				SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				if (rules.Explore(root) == SchedulerResult::COMPLETED) {
					break;
				}
			}
			CHECK(budget.GetConsumedWork() <= entry.second);
			CHECK_FALSE(rules.GetCandidateRecords().empty());
			if (slice == 100000) {
				published = rules.GetCandidateRecords().size();
			}
			CHECK(rules.GetCandidateRecords().size() == published);
		}
	}
	con.Rollback();
}

TEST_CASE("CBO partition publication is atomic at the total work limit", "[cbo][cbo_partition_quota]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE pt_quota AS SELECT i::INTEGER k FROM range(5000000) t(i)"));
	con.BeginTransaction();
	struct Outcome {
		idx_t used;
		idx_t generated;
		idx_t inserted;
		vector<NativePartitionEstimate> estimates;
	};
	auto explore = [&](idx_t quota, idx_t slice) {
		CAPTURE(quota, slice);
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, "SELECT k FROM pt_quota ORDER BY k", binder);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(logical));
		const auto version = memo.GetVersion();
		const auto expressions = memo.GetExpressionCount();
		Optimizer native(*binder, *con.context);
		SearchBudget budget(*con.context, quota);
		NativeRuleRegistry registry;
		RegisterNativePartitionedExecutionRules(registry);
		NativeRuleSearch rules(native, memo, budget, registry);
		auto result = SchedulerResult::BUDGET_EXHAUSTED;
		if (!slice) {
			result = rules.Explore(root);
		} else {
			for (idx_t i = 0; i <= quota && !budget.IsExhausted() && result != SchedulerResult::COMPLETED; i++) {
				auto before = budget.GetConsumedWork();
				SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				result = rules.Explore(root);
				REQUIRE(budget.GetConsumedWork() - before <= slice);
			}
		}
		REQUIRE((result == SchedulerResult::COMPLETED || budget.IsExhausted()));
		REQUIRE(budget.GetConsumedWork() <= quota);
		Outcome out {budget.GetConsumedWork(),
		             budget.GetConsumedWork(SearchWork::GENERATE),
		             budget.GetConsumedWork(SearchWork::INSERT),
		             {}};
		if (rules.GetCandidateRecords().empty()) {
			CHECK(memo.GetVersion() == version);
			CHECK(memo.GetExpressionCount() == expressions);
			return out;
		}
		REQUIRE(rules.GetCandidateRecords().size() == 1);
		auto &record = rules.GetCandidateRecords().front();
		REQUIRE(memo.GetPartitionedOrderSource(record.insertion.expression) == record.source);
		for (auto branch : memo.GetChildGroups(record.insertion.expression)) {
			auto order = memo.GetRepresentativeExpressionId(branch);
			auto filter = memo.GetRepresentativeExpressionId(memo.GetChildGroups(order).at(0));
			auto estimate = memo.GetPartitionEstimate(filter);
			REQUIRE(estimate);
			out.estimates.push_back(*estimate);
		}
		REQUIRE(out.estimates.size() > 1);
		return out;
	};
	auto full = explore(100000, 0);
	REQUIRE_FALSE(full.estimates.empty());
	idx_t low = 0;
	idx_t high = full.used;
	while (low + 1 < high) {
		const auto mid = low + (high - low) / 2;
		if (explore(mid, 0).estimates.empty()) {
			low = mid;
		} else {
			high = mid;
		}
	}
	for (auto quota : {idx_t(0), low, high, high + 1, full.used}) {
		auto expected = explore(quota, 0);
		REQUIRE(expected.estimates.empty() == (quota < high));
		for (idx_t slice : {1, 7, 100000}) {
			auto actual = explore(quota, slice);
			CAPTURE(quota, slice, high, full.used, expected.generated, actual.generated, expected.inserted,
			        actual.inserted);
			CHECK(actual.estimates == expected.estimates);
			CHECK(actual.used == expected.used);
			CHECK(actual.generated == expected.generated);
			CHECK(actual.inserted == expected.inserted);
		}
	}
	con.Rollback();
}

TEST_CASE("CBO partition bindings share only identical covers of the same source",
          "[cbo][cbo_partition_binding][cbo_partition_cover]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE pt_alias AS SELECT i::INTEGER k FROM range(5000000) t(i)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k FROM pt_alias ORDER BY k", binder);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(logical));
	auto source = memo.GetRepresentativeExpressionId(root);
	auto input = memo.GetChildGroups(source).at(0);
	auto child = memo.GetRepresentativeExpressionId(input);
	auto alias = memo.CopyRepresentativePlan(input);
	alias->Cast<LogicalProjection>().table_index = binder->GenerateTableIndex();
	auto added = memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(std::move(alias)).snapshot,
	                                        memo.GetChildGroups(child));
	memo.MergeGroups(input, added.group);
	Optimizer native(*binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativePartitionedExecutionRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(native, memo, budget, registry);
	REQUIRE(search.ApplyRule(source, RuleId(0)) == NativeRuleResult::COMPLETED);
	const auto &records = search.GetCandidateRecords();
	REQUIRE(records.size() == 2);
	const auto split = records[0].insertion.expression;
	CHECK(records[1].insertion.expression == split);
	REQUIRE(memo.GetPartitionedOrderSource(split) == source);
	auto index = memo.GetOperatorSnapshot(split).GetOperator().Cast<LogicalSetOperation>().table_index;
	auto fixed = [&](int32_t cut, idx_t lower_rows) {
		auto plan = NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(cut)}, index, {},
		                                                        {lower_rows, 5000000 - lower_rows});
		auto inserted = memo.InsertEquivalentPlan(root, std::move(plan));
		REQUIRE(inserted);
		return inserted->expression;
	};
	auto first = fixed(1000, 1000);
	CHECK(fixed(1000, 1000) == first);
	CHECK(fixed(1001, 1000) != first);
	CHECK(fixed(1000, 1001) != first);
	con.Rollback();
}

TEST_CASE("CBO resumes a large scan split through range selection and cover construction",
          "[cbo][cbo_partition_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE pt_large AS SELECT i::INTEGER k FROM range(5000000) t(i)"));
	con.BeginTransaction();
	idx_t generation = 0;
	vector<idx_t> rows;
	for (idx_t slice : {100000, 1, 7}) {
		CAPTURE(slice);
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, "SELECT k FROM pt_large ORDER BY k", binder);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(logical));
		Optimizer native(*binder, *con.context);
		SearchBudget budget(*con.context, 100000);
		NativeRuleRegistry registry;
		RegisterNativePartitionedExecutionRules(registry);
		NativeRuleSearch rules(native, memo, budget, registry);
		const auto first = binder->GenerateTableIndex();
		auto result = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t i = 0; i < 8192 && result != SchedulerResult::COMPLETED; i++) {
			const auto before = budget.GetConsumedWork();
			SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			result = rules.Explore(root);
			REQUIRE(budget.GetConsumedWork() - before <= slice);
		}
		CAPTURE(budget.GetConsumedWork(SearchWork::GENERATE));
		REQUIRE(result == SchedulerResult::COMPLETED);
		REQUIRE(rules.GetCandidateRecords().size() == 1);
		const auto split = rules.GetCandidateRecords()[0].insertion.expression;
		REQUIRE(memo.GetPartitionedOrderSource(split) == rules.GetCandidateRecords()[0].source);
		vector<idx_t> bounds;
		for (auto group : memo.GetChildGroups(split)) {
			auto order = memo.GetRepresentativeExpressionId(group);
			auto filter = memo.GetRepresentativeExpressionId(memo.GetChildGroups(order)[0]);
			auto estimate = memo.GetPartitionEstimate(filter);
			REQUIRE(estimate);
			bounds.push_back(estimate->upper_rows);
		}
		REQUIRE(bounds.size() > 1);
		CHECK(binder->GenerateTableIndex().index == first.index + 2);
		if (!generation) {
			rows = bounds;
			generation = budget.GetConsumedWork(SearchWork::GENERATE);
		}
		CHECK(rows == bounds);
		CHECK(generation == budget.GetConsumedWork(SearchWork::GENERATE));
	}
	con.Rollback();
}

TEST_CASE("CBO finishes partition eligibility and small input rejection in single-unit stages",
          "[cbo][cbo_partition_resume]") {
	const string sql = GENERATE("SELECT k,v FROM pt_resume WHERE v>0 ORDER BY k",
	                            "SELECT k, count(*) FROM pt_resume WHERE v>0 GROUP BY k",
	                            "SELECT sum(v) OVER (PARTITION BY k) FROM pt_resume WHERE v>0");
	CAPTURE(sql);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE pt_resume AS SELECT i AS k,i+1 AS v FROM range(200) t(i)"));
	con.BeginTransaction();
	idx_t generation = 0;
	for (idx_t slice : {10000, 1, 3}) {
		CAPTURE(slice);
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, sql, binder);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(logical));
		const auto version = memo.GetVersion();
		Optimizer native(*binder, *con.context);
		SearchBudget budget(*con.context, 10000);
		NativeRuleRegistry registry;
		RegisterNativePartitionedExecutionRules(registry);
		NativeRuleSearch rules(native, memo, budget, registry);
		auto result = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t i = 0; i < 1024 && result != SchedulerResult::COMPLETED; i++) {
			const auto before = budget.GetConsumedWork();
			SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			result = rules.Explore(root);
			REQUIRE(budget.GetConsumedWork() - before <= slice);
		}
		CAPTURE(budget.GetConsumedWork(SearchWork::GENERATE));
		REQUIRE(result == SchedulerResult::COMPLETED);
		REQUIRE(rules.GetRuleTriggers().size() == 1);
		CHECK(rules.GetRuleTriggers()[0].legal);
		CHECK(rules.GetRuleTriggers()[0].completed);
		CHECK(rules.GetCandidateRecords().empty());
		CHECK(memo.GetVersion() == version);
		if (!generation) {
			generation = budget.GetConsumedWork(SearchWork::GENERATE);
			REQUIRE(generation > 3);
		}
		CHECK(generation == budget.GetConsumedWork(SearchWork::GENERATE));
	}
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

TEST_CASE("CBO range selection retains the key after constant ORDER prefixes", "[cbo][cbo_partition_prefix]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE cp_prefix AS SELECT i::INTEGER k,42::DOUBLE c,"
	                          "'fixed'::VARCHAR s,CASE WHEN i%2=0 THEN '-0'::DOUBLE ELSE '0'::DOUBLE END z "
	                          "FROM range(5000000) t(i)"));
	for (const auto &sql :
	     {"SELECT k FROM cp_prefix ORDER BY c ASC,k DESC", "SELECT k FROM cp_prefix ORDER BY c DESC,k ASC",
	      "SELECT k FROM cp_prefix ORDER BY s,c,k DESC", "SELECT k FROM cp_prefix ORDER BY z ASC,k DESC",
	      "SELECT k FROM cp_prefix ORDER BY z DESC,k ASC"}) {
		INFO(sql);
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, sql, binder);
		Memo memo;
		memo.InsertLogicalPlan(std::move(logical));
		Optimizer native(*binder, *con.context);
		SearchBudget budget(*con.context, 100000);
		NativeRuleRegistry registry;
		RegisterNativePartitionedExecutionRules(registry);
		NativeRuleSearch rules(native, memo, budget, registry);
		REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
		REQUIRE_FALSE(rules.GetCandidateRecords().empty());
		for (auto &record : rules.GetCandidateRecords()) {
			REQUIRE(memo.GetPartitionedOrderSource(record.insertion.expression) == record.source);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			idx_t rows = 0;
			for (auto branch : memo.GetChildGroups(record.insertion.expression)) {
				rows += statistics.GetGroupStatistics(branch).GetEstimatedRows();
			}
			REQUIRE(rows == 5000000);
		}
		con.Rollback();
	}
}

TEST_CASE("CBO explores group-disjoint native aggregate ranges", "[cbo][cbo_partition_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE cp_group AS SELECT i::INTEGER k,"
	                          "(i%10)::TINYINT r FROM range(5000000) t(i)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k,r,count(*) FROM cp_group GROUP BY k,r", binder);
	Memo memo;
	memo.InsertLogicalPlan(std::move(logical));
	Optimizer native(*binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativePartitionedExecutionRules(registry);
	NativeRuleSearch rules(native, memo, budget, registry);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	REQUIRE_FALSE(rules.GetCandidateRecords().empty());
	for (auto &record : rules.GetCandidateRecords()) {
		REQUIRE(memo.GetOperatorSnapshot(record.source).GetOperator().type ==
		        LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
		REQUIRE(memo.GetOperatorSnapshot(record.insertion.expression).GetOperator().type ==
		        LogicalOperatorType::LOGICAL_UNION);
		REQUIRE(memo.GetPartitionedSource(record.insertion.expression) == record.source);
		REQUIRE_FALSE(memo.GetPartitionedOrderSource(record.insertion.expression).IsValid());
		REQUIRE(memo.GetOperatorSnapshot(record.insertion.expression)
		            .GetOperator()
		            .Cast<LogicalSetOperation>()
		            .allow_out_of_order);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		auto original = statistics.GetExpressionStatistics(record.source);
		auto split = statistics.GetExpressionStatistics(record.insertion.expression);
		REQUIRE(split.rows.IsValid() == original.rows.IsValid());
		REQUIRE(split.GetEstimatedRows() == original.GetEstimatedRows());
	}
	con.Rollback();
}

TEST_CASE("CBO sampled range exploration requires repeatable input", "[cbo][cbo_sampled_cover]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE cp_sample AS SELECT i::INTEGER k FROM range(5000000) t(i)"));
	bool repeatable = false;
	SECTION("unseeded sample") {
	}
	SECTION("repeatable sample") {
		repeatable = true;
	}
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con,
	                                  "SELECT k FROM cp_sample TABLESAMPLE SYSTEM (50 PERCENT) " +
	                                      string(repeatable ? "REPEATABLE (42) " : "") + "ORDER BY k",
	                                  binder);
	SamplingPushdown pushdown(*con.context);
	Memo memo;
	memo.InsertLogicalPlan(pushdown.Optimize(std::move(logical)));
	Optimizer native(*binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativePartitionedExecutionRules(registry);
	NativeRuleSearch rules(native, memo, budget, registry);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(rules.GetCandidateRecords().empty() == !repeatable);
	con.Rollback();
}

TEST_CASE("CBO fixed sampled range covers execute the complete sampled row set", "[cbo][cbo_sampled_fixed]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE cp_sample_fixed AS SELECT i::INTEGER k FROM range(500000) t(i); "
	              "CREATE TABLE cp_sample_reference AS SELECT k FROM cp_sample_fixed "
	              "TABLESAMPLE SYSTEM (50 PERCENT) REPEATABLE (42)"));
	auto expected = con.Query("SELECT k FROM cp_sample_reference ORDER BY k");
	REQUIRE_NO_FAIL(*expected);
	REQUIRE(expected->RowCount() > 0);
	REQUIRE(expected->RowCount() < 500000);
	const string sql = "SELECT k FROM cp_sample_fixed TABLESAMPLE SYSTEM (50 PERCENT) REPEATABLE (42) ORDER BY k";
	for (auto cut : {245760, 250001}) {
		CAPTURE(cut);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, sql, binder);
		SamplingPushdown pushdown(*con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(pushdown.Optimize(std::move(logical)));
		GroupExpressionId source;
		for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
			if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
				continue;
			}
			auto id = GroupExpressionId(i);
			if (memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_ORDER_BY) {
				source = id;
			}
		}
		REQUIRE(source.IsValid());
		auto source_group = memo.GetExpressionGroup(source);
		auto candidate = NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(cut)},
		                                                             binder->GenerateTableIndex());
		auto inserted = memo.InsertEquivalentPlan(source_group, std::move(candidate));
		REQUIRE(inserted);
		SearchBudget extraction(*con.context, 0);
		auto selected = NativeRuleFragment::ExtractLogicalPlan(
		    memo, root,
		    [&](GroupId group) {
			    return group == memo.ResolveGroup(source_group) ? inserted->expression : GroupExpressionId();
		    },
		    extraction, *binder);
		CostBasedOptimizerOptions options;
		options.optional_work_limit = 100000;
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(selected));
		REQUIRE(optimizer.GetInfo().optional_work > 0);
		REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::UNION) == 1);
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
			auto actual = prepared->Execute();
			REQUIRE_NO_FAIL(*actual);
			string error;
			auto equal = ColumnDataCollection::ResultEquals(expected->Collection(), actual->Collection(), error);
			INFO(error);
			REQUIRE(equal);
		}
		config.get_result_collector = nullptr;
	}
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
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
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
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_fixed(k INTEGER,id INTEGER,s VARCHAR,c DOUBLE DEFAULT 42); "
	                          "INSERT INTO cp_fixed(k,id,s) VALUES(-3,1,'low'),(0,2,'A'),(0,3,'a'),"
	                          "(5,4,chr(0)||'b'),(NULL,5,NULL),(NULL,6,'é')"));
	vector<std::pair<string, idx_t>> queries {{"SELECT s,k,id FROM cp_fixed ORDER BY k ASC NULLS LAST,id DESC", 0},
	                                          {"SELECT s FROM cp_fixed ORDER BY k DESC NULLS FIRST,id ASC", 0},
	                                          {"SELECT s FROM cp_fixed ORDER BY c ASC,k DESC NULLS FIRST,id ASC", 1},
	                                          {"SELECT s FROM cp_fixed ORDER BY c DESC,k ASC NULLS LAST,id DESC", 1}};
	for (const auto &query : queries) {
		const auto &sql = query.first;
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
			if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
				continue;
			}
			if (memo.GetOperatorSnapshot(GroupExpressionId(i)).GetOperator().type ==
			    LogicalOperatorType::LOGICAL_ORDER_BY) {
				source = GroupExpressionId(i);
			}
		}
		REQUIRE(source.IsValid());
		auto source_group = memo.GetExpressionGroup(source);
		SearchBudget proof_budget(*con.context, 0);
		NativeStatisticsProvider statistics(*con.context, memo, proof_budget);
		auto candidate = NativeCandidatePlan::CreatePartitionedOrder(
		    memo, source, {Value::INTEGER(0), Value::INTEGER(3)}, binder->GenerateTableIndex(), {}, {}, {},
		    query.second, statistics);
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

TEST_CASE("CBO fixed aggregate ranges preserve NULL groups and aggregate semantics", "[cbo][cbo_partition_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_fixed(k INTEGER,id INTEGER,s VARCHAR,c DOUBLE DEFAULT 42); "
	                          "INSERT INTO cp_fixed(k,id,s) VALUES(-3,1,'low'),(0,2,'A'),(0,3,'a'),"
	                          "(5,4,chr(0)||'b'),(NULL,5,NULL),(NULL,6,'é')"));
	vector<std::pair<string, idx_t>> queries {
	    {"SELECT k,count(*),sum(id),count(DISTINCT s) FROM cp_fixed GROUP BY k ORDER BY k NULLS FIRST", 0},
	    {"SELECT id%2 p,k,count(*) FROM cp_fixed GROUP BY p,k ORDER BY p,k NULLS FIRST", 1},
	    {"SELECT k,id,grouping(id),count(*) FROM cp_fixed GROUP BY GROUPING SETS((k),(k,id)) "
	     "ORDER BY k NULLS FIRST,id NULLS FIRST,grouping(id)",
	     0}};
	for (const auto &query : queries) {
		const auto &sql = query.first;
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
		GroupExpressionId source;
		for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
			if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
				continue;
			}
			if (memo.GetOperatorSnapshot(GroupExpressionId(i)).GetOperator().type ==
			    LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				source = GroupExpressionId(i);
			}
		}
		REQUIRE(source.IsValid());
		auto source_group = memo.GetExpressionGroup(source);
		auto candidate = NativeCandidatePlan::CreatePartitionedAggregate(
		    memo, source, {Value::INTEGER(0), Value::INTEGER(3)}, binder->GenerateTableIndex(), query.second);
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
			REQUIRE(result->Collection().Count() == expected->Collection().Count());
			auto actual_rows = result->Collection().GetRows();
			auto expected_rows = expected->Collection().GetRows();
			for (idx_t row = 0; row < expected->Collection().Count(); row++) {
				for (idx_t col = 0; col < result->ColumnCount(); col++) {
					REQUIRE(Value::NotDistinctFrom(actual_rows.GetValue(col, row), expected_rows.GetValue(col, row)));
				}
			}
		}
		config.get_result_collector = nullptr;
	}
}

TEST_CASE("CBO aggregate ranges reject grouping sets that omit the key", "[cbo][cbo_partition_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE cp_omitted(k INTEGER,id INTEGER); INSERT INTO cp_omitted VALUES(1,1),(2,1)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical =
	    BindOptimizerQuery(con, "SELECT k,id,count(*) FROM cp_omitted GROUP BY GROUPING SETS((k,id),(id))", binder);
	Memo memo;
	memo.InsertLogicalPlan(std::move(logical));
	GroupExpressionId source;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
		auto id = GroupExpressionId(i);
		if (memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			source = id;
		}
	}
	REQUIRE(source.IsValid());
	auto version = memo.GetVersion();
	auto expressions = memo.GetExpressionCount();
	REQUIRE_THROWS_WITH(NativeCandidatePlan::CreatePartitionedAggregate(memo, source, {Value::INTEGER(2)},
	                                                                    binder->GenerateTableIndex(), 0),
	                    Catch::Contains("every grouping set"));
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(memo.GetExpressionCount() == expressions);
	con.Rollback();
}

TEST_CASE("CBO later range keys require native constant prefix evidence", "[cbo][cbo_partition_prefix]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_proof AS SELECT i::INTEGER k,42::DOUBLE c FROM range(3) t(i)"));
	bool supply_statistics = true;
	bool foreign_memo = false;
	SECTION("missing evidence") {
		supply_statistics = false;
	}
	SECTION("foreign Memo evidence") {
		foreign_memo = true;
	}
	SECTION("varying prefix") {
		REQUIRE_NO_FAIL(con.Query("UPDATE cp_proof SET c=43 WHERE k=1"));
	}
	SECTION("nullable prefix") {
		REQUIRE_NO_FAIL(con.Query("UPDATE cp_proof SET c=NULL WHERE k=1"));
	}
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k FROM cp_proof ORDER BY c,k", binder);
	Memo memo;
	memo.InsertLogicalPlan(std::move(logical));
	GroupExpressionId source;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
		auto id = GroupExpressionId(i);
		if (memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_ORDER_BY) {
			source = id;
		}
	}
	REQUIRE(source.IsValid());
	Memo other;
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, foreign_memo ? other : memo, budget);
	auto expressions = memo.GetExpressionCount();
	auto version = memo.GetVersion();
	REQUIRE_THROWS_WITH(NativeCandidatePlan::CreatePartitionedOrder(
	                        memo, source, {Value::INTEGER(1)}, binder->GenerateTableIndex(), {}, {}, {}, 1,
	                        supply_statistics ? optional_ptr<NativeStatisticsProvider>(statistics) : nullptr),
	                    Catch::Contains("certified constant ORDER prefix"));
	REQUIRE(memo.GetExpressionCount() == expressions);
	REQUIRE(memo.GetVersion() == version);
	con.Rollback();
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

TEST_CASE("Materialization resumes each compression and restoration column once", "[cbo][cbo_compression]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto compress = [&](bool sliced) {
		shared_ptr<Binder> binder;
		auto plan = BindOptimizerQuery(con, "SELECT i, i+1, i+2 FROM range(10) t(i) ORDER BY i", binder);
		REQUIRE(plan->type == LogicalOperatorType::LOGICAL_ORDER_BY);
		plan->ResolveOperatorTypes();
		auto types = plan->types;
		Optimizer optimizer(*binder, *con.context);
		statistics_map_t stats;
		for (auto binding : plan->children[0]->GetColumnBindings()) {
			auto column = BaseStatistics::FromConstant(Value::BIGINT(0));
			column.Merge(BaseStatistics::FromConstant(Value::BIGINT(11)));
			stats[binding] = column.ToUnique();
		}
		vector<reference<unique_ptr<LogicalOperator>>> ancestors {plan};
		CompressedMaterialization::Progress progress;
		idx_t consumed = 0;
		for (idx_t stage = 0; stage < 10; stage++) {
			CompressedMaterialization compression(optimizer, *plan, ancestors, stats,
			                                      CompressedMaterializationMode::ALL_LEGAL);
			if (!sliced) {
				compression.Compress(plan);
				break;
			}
			const auto before = consumed;
			if (compression.Resume(plan, progress, [&]() {
				    if (consumed != before) {
					    return false;
				    }
				    consumed++;
				    return true;
			    })) {
				break;
			}
			REQUIRE(consumed == before + 1);
			REQUIRE(plan->type == LogicalOperatorType::LOGICAL_ORDER_BY);
		}
		if (sliced) {
			REQUIRE(consumed == 9);
		}
		REQUIRE(plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
		REQUIRE(plan->types == types);
		return plan->ToString();
	};
	const auto full = compress(false);
	CHECK(compress(true) == full);
	con.Rollback();
}

TEST_CASE("Materialization compression observes cancellation while visiting keys", "[cbo][cbo_compression]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto plan = BindOptimizerQuery(con, "SELECT i FROM range(10) t(i) ORDER BY i", binder);
	REQUIRE(plan->type == LogicalOperatorType::LOGICAL_ORDER_BY);
	Optimizer optimizer(*binder, *con.context);
	statistics_map_t stats;
	vector<reference<unique_ptr<LogicalOperator>>> ancestors {plan};
	CompressedMaterialization compression(optimizer, *plan, ancestors, stats, CompressedMaterializationMode::ALL_LEGAL);
	con.context->Interrupt();
	REQUIRE_THROWS_WITH(compression.Compress(plan), Catch::Contains("Interrupted"));
	con.context->ClearInterrupt();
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
	                        "SELECT s,k,count(*),grouping(s) FROM cc_fixed GROUP BY GROUPING SETS ((s,k),(k)) "
	                        "ORDER BY k,grouping(s)",
	                        "SELECT r.s,l.k,r.s FROM cc_fixed l LEFT JOIN cc_fixed r ON l.k=r.k ORDER BY l.k",
	                        "SELECT l.s,l.k FROM cc_fixed l SEMI JOIN cc_fixed r ON l.k=r.k ORDER BY l.k",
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

TEST_CASE("CBO certified range covers retain source statistics without branch weights",
          "[cbo][cbo_partition_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_unweighted AS SELECT i::INTEGER k FROM range(10) t(i)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k FROM cp_unweighted ORDER BY k", binder);
	bool known = true;
	SECTION("known source") {
	}
	SECTION("unknown source") {
		OptimizerInputGet(*logical).function.cardinality = nullptr;
		known = false;
	}
	Memo memo;
	memo.InsertLogicalPlan(std::move(logical));
	GroupExpressionId source;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
		auto expression = GroupExpressionId(i);
		if (memo.GetOperatorSnapshot(expression).GetOperator().type == LogicalOperatorType::LOGICAL_ORDER_BY) {
			source = expression;
		}
	}
	REQUIRE(source.IsValid());
	auto candidate = NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(3), Value::INTEGER(6)},
	                                                             binder->GenerateTableIndex());
	auto inserted = memo.InsertEquivalentPlan(memo.GetExpressionGroup(source), std::move(candidate));
	REQUIRE(inserted);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	auto original = statistics.GetExpressionStatistics(source);
	auto combined = statistics.GetExpressionStatistics(inserted->expression);
	REQUIRE(original.rows.IsValid() == known);
	REQUIRE(combined.rows.IsValid() == original.rows.IsValid());
	REQUIRE(combined.GetEstimatedRows() == original.GetEstimatedRows());
	REQUIRE(combined.columns.size() == original.columns.size());
	REQUIRE(combined.relation.columns[0].binding ==
	        memo.GetOperatorSnapshot(inserted->expression).GetOutputBindings()[0]);
	con.Rollback();
}

TEST_CASE("CBO range weights round cumulative counts and follow descending branch order",
          "[cbo][cbo_partition_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_rounding AS SELECT i::INTEGER k FROM range(10) t(i)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	string direction = "ASC";
	vector<idx_t> expected {1, 3, 6};
	vector<idx_t> weights {1, 2, 4};
	SECTION("ascending") {
	}
	SECTION("descending") {
		direction = "DESC";
		expected = {6, 3, 1};
	}
	SECTION("large cumulative weights") {
		weights = {std::numeric_limits<idx_t>::max() - 1, 0, 1};
		expected = {9, 0, 1};
	}
	auto logical = BindOptimizerQuery(con, "SELECT k FROM cp_rounding ORDER BY k " + direction, binder);
	Memo memo;
	memo.InsertLogicalPlan(std::move(logical));
	GroupExpressionId source;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
		auto expression = GroupExpressionId(i);
		if (memo.GetOperatorSnapshot(expression).GetOperator().type == LogicalOperatorType::LOGICAL_ORDER_BY) {
			source = expression;
		}
	}
	REQUIRE(source.IsValid());
	auto candidate = NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(3), Value::INTEGER(6)},
	                                                             binder->GenerateTableIndex(), {}, weights);
	auto inserted = memo.InsertEquivalentPlan(memo.GetExpressionGroup(source), std::move(candidate));
	REQUIRE(inserted);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	auto &branches = memo.GetChildGroups(inserted->expression);
	REQUIRE(branches.size() == expected.size());
	for (idx_t i = 0; i < branches.size(); i++) {
		auto view = statistics.GetGroupStatistics(branches[i]);
		REQUIRE(view.rows.IsValid());
		REQUIRE(view.GetEstimatedRows() == expected[i]);
	}
	REQUIRE(statistics.GetExpressionStatistics(inserted->expression).GetEstimatedRows() == 10);
	con.Rollback();
}

TEST_CASE("CBO rejects overflowing partition weights without changing the Memo", "[cbo][cbo_partition_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_overflow(k INTEGER); INSERT INTO cp_overflow VALUES(1),(2)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k FROM cp_overflow ORDER BY k", binder);
	Memo memo;
	memo.InsertLogicalPlan(std::move(logical));
	GroupExpressionId source;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
		auto expression = GroupExpressionId(i);
		if (memo.GetOperatorSnapshot(expression).GetOperator().type == LogicalOperatorType::LOGICAL_ORDER_BY) {
			source = expression;
		}
	}
	REQUIRE(source.IsValid());
	auto groups = memo.GetGroupCount();
	auto expressions = memo.GetExpressionCount();
	auto version = memo.GetVersion();
	REQUIRE_THROWS_WITH(NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(2)},
	                                                                binder->GenerateTableIndex(), {},
	                                                                {std::numeric_limits<idx_t>::max(), 1}),
	                    Catch::Contains("partition row weights overflow"));
	REQUIRE(memo.GetGroupCount() == groups);
	REQUIRE(memo.GetExpressionCount() == expressions);
	REQUIRE(memo.GetVersion() == version);
	con.Rollback();
}

TEST_CASE("CBO compressed range branches preserve estimates and fixed execution", "[cbo][cbo_partition_compression]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_compressed AS SELECT i::INTEGER k, "
	                          "CASE WHEN i%3=0 THEN NULL ELSE 'a' END s FROM range(10) t(i)"));
	const string sql = "SELECT k,s FROM cp_compressed ORDER BY k";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, sql, binder);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(logical));
	GroupExpressionId source;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
		auto expression = GroupExpressionId(i);
		if (memo.GetOperatorSnapshot(expression).GetOperator().type == LogicalOperatorType::LOGICAL_ORDER_BY) {
			source = expression;
		}
	}
	REQUIRE(source.IsValid());
	auto candidate = NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(3), Value::INTEGER(6)},
	                                                             binder->GenerateTableIndex(), {}, {1, 2, 4});
	auto inserted = memo.InsertEquivalentPlan(memo.GetExpressionGroup(source), std::move(candidate));
	REQUIRE(inserted);
	auto branches = memo.GetChildGroups(inserted->expression);
	vector<idx_t> expected {1, 3, 6};
	REQUIRE(branches.size() == expected.size());
	Optimizer native(*binder, *con.context);
	SearchBudget budget(*con.context, 200000);
	NativeRuleRegistry registry;
	RegisterNativeCompressionRules(registry);
	NativeRuleSearch rules(native, memo, budget, registry);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	unordered_map<idx_t, GroupExpressionId> choices;
	for (auto &record : rules.GetCandidateRecords()) {
		for (idx_t i = 0; i < branches.size(); i++) {
			if (memo.ResolveGroup(record.target) != memo.ResolveGroup(branches[i])) {
				continue;
			}
			auto view = statistics.GetExpressionStatistics(record.insertion.expression);
			REQUIRE(view.rows.IsValid());
			REQUIRE(view.source == StatisticsSource::NATIVE_ESTIMATE);
			REQUIRE(view.GetEstimatedRows() == expected[i]);
			choices.emplace(memo.ResolveGroup(record.target).index, record.insertion.expression);
		}
	}
	REQUIRE(choices.size() == 3);
	REQUIRE(statistics.GetExpressionStatistics(inserted->expression).GetEstimatedRows() == 10);
	choices[memo.ResolveGroup(memo.GetExpressionGroup(source)).index] = inserted->expression;
	auto selected = NativeRuleFragment::ExtractLogicalPlan(
	    memo, root,
	    [&](GroupId group) {
		    auto found = choices.find(group.index);
		    return found == choices.end() ? GroupExpressionId() : found->second;
	    },
	    budget, *binder);
	CostBasedOptimizerOptions options;
	options.optional_work_limit = 0;
	CostBasedOptimizer optimizer(*binder, *con.context, options);
	auto physical = optimizer.Optimize(std::move(selected));
	REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::UNION) == 1);
	REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::ORDER_BY) == 3);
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
		REQUIRE(result->Collection().Count() == 10);
		auto values = result->Collection().GetRows();
		for (idx_t row = 0; row < 10; row++) {
			REQUIRE(values.GetValue(0, row).GetValue<int32_t>() == int32_t(row));
			auto payload = values.GetValue(1, row);
			if (row % 3 == 0) {
				REQUIRE(payload.IsNull());
			} else {
				REQUIRE(payload.GetValue<string>() == "a");
			}
		}
	}
	config.get_result_collector = nullptr;
}

TEST_CASE("CBO public Window entry constructs a fixed native plan",
          "[cbo][cbo_window_entry][cbo_a58_table_in_out_copy_gate]") {
	const auto optional_work = GENERATE(idx_t(0), idx_t(200000));
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE co_window_entry AS SELECT i::INTEGER i FROM range(12) t(i)"));
	con.BeginTransaction();
	shared_ptr<Binder> rejected_binder;
	auto rejected = BindOptimizerQuery(con, "SELECT * FROM range(12)", rejected_binder);
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *rejected));
	auto &get = OptimizerInputGet(*rejected);
	REQUIRE(get.bind_data);
	get.function.supports_bind_data_copy = false;
	REQUIRE_FALSE(CostBasedOptimizer::CanOptimize(*con.context, *rejected));
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(
	    con, "SELECT i,row_number() OVER () n,sum(i) OVER (PARTITION BY i%3) s FROM co_window_entry", binder);
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
	CostBasedOptimizerOptions options;
	options.optional_work_limit = optional_work;
	CostBasedOptimizer optimizer(*binder, *con.context, options);
	auto physical = optimizer.Optimize(std::move(logical));
	REQUIRE(physical);
	REQUIRE(optimizer.GetInfo().had_incumbent);
	REQUIRE(optimizer.GetInfo().search_finished);
	REQUIRE(optimizer.GetInfo().physical_built);
	REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::WINDOW) ==
	        (Settings::Get<EnableOptimizerSetting>(*con.context) ? 1 : 2));
	REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::STREAMING_WINDOW) ==
	        (Settings::Get<EnableOptimizerSetting>(*con.context) ? 1 : 0));
	con.Rollback();
}

TEST_CASE("CBO fixed Window ranges preserve complete partitions and native recipes", "[cbo][cbo_window_ranges]") {
	const auto optional_work = GENERATE(idx_t(0), idx_t(200000));
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_window(k INTEGER,id INTEGER,v INTEGER,s VARCHAR); "
	                          "INSERT INTO cp_window VALUES(-3,1,10,'a'),(0,2,20,'B'),(0,3,NULL,'c'),"
	                          "(5,4,40,'d'),(NULL,5,50,NULL),(NULL,6,60,'é')"));
	vector<std::pair<string, idx_t>> queries {
	    {"SELECT id,k,row_number() OVER(PARTITION BY k ORDER BY id),sum(v) OVER(PARTITION BY k ORDER BY id ROWS "
	     "BETWEEN 1 PRECEDING AND 1 FOLLOWING) FROM cp_window ORDER BY id",
	     0},
	    {"SELECT id,k,lead(s,1,'x') OVER(PARTITION BY k ORDER BY id),count(DISTINCT s) OVER(PARTITION BY k),list(v) "
	     "OVER(PARTITION BY k ORDER BY id ROWS 1 PRECEDING) FROM cp_window ORDER BY id",
	     0},
	    {"SELECT id,k,row_number() OVER(PARTITION BY id%2,k ORDER BY id),sum(v) OVER(PARTITION BY k,id%2 ORDER BY id "
	     "DESC ROWS 1 PRECEDING) FROM cp_window ORDER BY id",
	     1},
	    {"SELECT id,k,list(s ORDER BY id DESC) OVER(PARTITION BY k ORDER BY id ROWS 1 PRECEDING) FROM cp_window ORDER "
	     "BY id",
	     0},
	    {"SELECT id,k,row_number() OVER(PARTITION BY k ORDER BY id) n FROM cp_window QUALIFY n<=1 ORDER BY id", 0},
	    {"SELECT id,k,row_number() OVER(PARTITION BY k ORDER BY id) FROM cp_window WHERE id<0 ORDER BY id", 0}};
	for (const auto &query : queries) {
		const auto &sql = query.first;
		INFO(sql);
		auto expected = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, sql, binder);
		if (sql.find("QUALIFY") != string::npos) {
			reference<LogicalOperator> node(*logical);
			while (node.get().type != LogicalOperatorType::LOGICAL_WINDOW) {
				node = *node.get().children[0];
			}
			node.get().Cast<LogicalWindow>().partition_limit = optional_idx(1);
		}
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(logical));
		GroupExpressionId source;
		for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
			if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
				continue;
			}
			if (memo.GetOperatorSnapshot(GroupExpressionId(i)).GetOperator().type ==
			    LogicalOperatorType::LOGICAL_WINDOW) {
				source = GroupExpressionId(i);
			}
		}
		REQUIRE(source.IsValid());
		auto source_group = memo.GetExpressionGroup(source);
		auto candidate = NativeCandidatePlan::CreatePartitionedWindow(
		    memo, source, {Value::INTEGER(0), Value::INTEGER(3)}, binder->GenerateTableIndex(), query.second);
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
		options.optional_work_limit = optional_work;
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(selected));
		REQUIRE(optimizer.GetInfo().optional_work <= optional_work);
		if (sql.find("id<0") == string::npos) {
			REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::UNION) > 0);
		}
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
			auto actual_rows = result->Collection().GetRows();
			auto expected_rows = expected->Collection().GetRows();
			for (idx_t row = 0; row < expected->Collection().Count(); row++) {
				for (idx_t col = 0; col < result->ColumnCount(); col++) {
					REQUIRE(Value::NotDistinctFrom(actual_rows.GetValue(col, row), expected_rows.GetValue(col, row)));
				}
			}
		}
		config.get_result_collector = nullptr;
	}
}

TEST_CASE("CBO Window ranges reject incomplete partitions, effects and invalid covers", "[cbo][cbo_window_ranges]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_window_barrier(k INTEGER,id INTEGER); INSERT INTO cp_window_barrier "
	                          "VALUES (1,10),(2,20),(NULL,30)"));
	vector<std::pair<string, idx_t>> queries {
	    {"SELECT row_number() OVER(PARTITION BY k),sum(id) OVER(PARTITION BY id) FROM cp_window_barrier", 0},
	    {"SELECT row_number() OVER() FROM cp_window_barrier", 0},
	    {"SELECT row_number() OVER(PARTITION BY id%2,k) FROM cp_window_barrier", 0},
	    {"SELECT sum(random()) OVER(PARTITION BY k) FROM cp_window_barrier", 0},
	    {"SELECT row_number() OVER(PARTITION BY k) FROM (SELECT k+CAST(random() AS INTEGER) k FROM cp_window_barrier)",
	     0}};
	for (const auto &query : queries) {
		INFO(query.first);
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, query.first, binder);
		Memo memo;
		memo.InsertLogicalPlan(std::move(logical));
		GroupExpressionId window;
		for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
			if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
				continue;
			}
			if (memo.GetOperatorSnapshot(GroupExpressionId(i)).GetOperator().type ==
			    LogicalOperatorType::LOGICAL_WINDOW) {
				window = GroupExpressionId(i);
			}
		}
		REQUIRE(window.IsValid());
		auto version = memo.GetVersion();
		REQUIRE_THROWS(NativeCandidatePlan::CreatePartitionedWindow(memo, window, {Value::INTEGER(2)},
		                                                            binder->GenerateTableIndex(), query.second));
		REQUIRE(memo.GetVersion() == version);
		con.Rollback();
	}
}

TEST_CASE("CBO native Window range rules preserve key indices and optional policy", "[cbo][cbo_window_range_rule]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=1; CREATE TABLE cp_window_rule AS SELECT i::INTEGER k,CASE WHEN i=0 THEN NULL ELSE i::INTEGER END "
	    "n,42::DOUBLE c,(i%10)::TINYINT r,'fixed'::VARCHAR s,'x'::BLOB b FROM range(5000000) t(i)"));
	const vector<std::pair<string, bool>> cases {
	    {"row_number() OVER(PARTITION BY k)", true},
	    {"row_number() OVER(PARTITION BY k%2,k),rank() OVER(PARTITION BY k,k%2)", true},
	    {"row_number() OVER(PARTITION BY n)", false},
	    {"row_number() OVER(PARTITION BY c)", false},
	    {"row_number() OVER(PARTITION BY r)", false},
	    {"row_number() OVER(PARTITION BY s)", false},
	    {"row_number() OVER(PARTITION BY b)", false},
	    {"row_number() OVER(PARTITION BY rowid)", false},
	    {"row_number() OVER(PARTITION BY k+1)", false},
	    {"row_number() OVER(PARTITION BY k),rank() OVER(PARTITION BY r)", false},
	    {"row_number() OVER()", false},
	    {"sum(random()) OVER(PARTITION BY k)", false}};
	for (idx_t mode = 0; mode < 3; mode++) {
		for (const auto &query : cases) {
			CAPTURE(mode, query.first);
			con.BeginTransaction();
			shared_ptr<Binder> binder;
			auto sql = "SELECT " + query.first + " FROM cp_window_rule";
			auto logical = BindOptimizerQuery(con, sql, binder);
			Memo memo;
			memo.InsertLogicalPlan(std::move(logical));
			Optimizer optimizer(*binder, *con.context);
			NativeRuleRegistry registry;
			RegisterNativePartitionedExecutionRules(registry);
			NativeRulePolicy policy;
			if (mode == 1) {
				policy.disabled.insert(OptimizerType::PARTITIONED_EXECUTION);
			}
			SearchBudget budget(*con.context, mode == 2 ? 0 : 100000);
			NativeRuleSearch search(optimizer, memo, budget, registry, policy);
			REQUIRE(search.Explore() == (mode == 2 ? SchedulerResult::BUDGET_EXHAUSTED : SchedulerResult::COMPLETED));
			REQUIRE(search.GetCandidateRecords().size() == (mode == 0 && query.second ? 1 : 0));
			for (const auto &record : search.GetCandidateRecords()) {
				REQUIRE(memo.GetPartitionedSource(record.insertion.expression) == record.source);
				REQUIRE_FALSE(memo.GetPartitionedOrderSource(record.insertion.expression).IsValid());
				NativeStatisticsProvider statistics(*con.context, memo, budget);
				idx_t rows = 0;
				for (auto group : memo.GetChildGroups(record.insertion.expression)) {
					rows += statistics.GetGroupStatistics(group).GetEstimatedRows();
				}
				REQUIRE(rows == 5000000);
				REQUIRE(statistics.GetExpressionStatistics(record.insertion.expression).GetEstimatedRows() == 5000000);
			}
			if (mode == 0) {
				auto version = memo.GetVersion();
				REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
				REQUIRE(memo.GetVersion() == version);
			}
			con.Rollback();
		}
	}
}

TEST_CASE("CBO native filters extract comma joins without losing source occurrences", "[cbo][cbo_cross_filter]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE cf_fact(k INTEGER,v INTEGER); INSERT INTO cf_fact VALUES (1,10),(1,20),(2,NULL),(NULL,7); CREATE "
	    "TABLE cf_dim(k INTEGER,s VARCHAR); INSERT INTO cf_dim VALUES (1,'a'),(1,'b'),(2,'c'),(NULL,'z')"));
	const vector<string> queries {"SELECT f.k,f.v,d.s FROM cf_fact f,cf_dim d WHERE f.k=d.k ORDER BY 1,2 NULLS LAST,3",
	                              "SELECT f.k,f.v,d.s,lead(f.v) OVER(PARTITION BY f.k ORDER BY f.v NULLS LAST,d.s) "
	                              "FROM cf_fact f,cf_dim d WHERE f.k=d.k ORDER BY 1,2 NULLS LAST,3"};
	for (const auto &sql : queries) {
		CAPTURE(sql);
		auto expected = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		for (idx_t mode = 0; mode < 4; mode++) {
			CAPTURE(mode);
			auto prepared = con.Prepare(sql);
			REQUIRE_FALSE(prepared->HasError());
			con.BeginTransaction();
			shared_ptr<Binder> binder;
			auto logical = BindOptimizerQuery(con, sql, binder);
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(logical));
			GroupExpressionId source;
			for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
				if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
					continue;
				}
				auto id = GroupExpressionId(i);
				if (memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_FILTER) {
					source = id;
				}
			}
			REQUIRE(source.IsValid());
			Optimizer optimizer(*binder, *con.context);
			NativeRuleRegistry registry;
			RegisterNativeFilterRules(registry);
			REQUIRE(registry.GetRuleCount() == 2);
			const RuleId filter_rule(0);
			const RuleId columns_rule(1);
			NativeRulePolicy policy;
			if (mode == 1 || mode == 3) {
				policy.disabled.insert(OptimizerType::FILTER_PUSHDOWN);
			}
			if (mode == 3) {
				policy.disabled.insert(OptimizerType::COLUMN_LIFETIME);
			}
			SearchBudget budget(*con.context, mode == 2 ? 0 : 100000);
			NativeRuleSearch search(optimizer, memo, budget, registry, policy);
			REQUIRE(search.Explore() == (mode == 2 ? SchedulerResult::BUDGET_EXHAUSTED : SchedulerResult::COMPLETED));
			if (mode) {
				if (mode == 1) {
					if (sql == queries[0]) {
						REQUIRE_FALSE(search.GetCandidateRecords().empty());
					}
					for (const auto &record : search.GetCandidateRecords()) {
						REQUIRE(record.rule == columns_rule);
					}
				} else {
					REQUIRE(search.GetCandidateRecords().empty());
				}
				con.Rollback();
				continue;
			}
			REQUIRE_FALSE(search.GetCandidateRecords().empty());
			GroupExpressionId alternative;
			auto target = memo.ResolveGroup(memo.GetExpressionGroup(source));
			for (const auto &record : search.GetCandidateRecords()) {
				if (record.rule == filter_rule && memo.ResolveGroup(record.target) == target) {
					alternative = record.insertion.expression;
				}
			}
			REQUIRE(alternative.IsValid());
			auto version = memo.GetVersion();
			REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
			REQUIRE(memo.GetVersion() == version);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEngine engine(memo, statistics, budget, provider);
			auto best = engine.Optimize(root, required);
			REQUIRE(best.best);
			vector<shared_ptr<const CostContext>> pending {best.best};
			while (!pending.empty()) {
				auto current = pending.back();
				pending.pop_back();
				auto &recipe = provider.GetParameters(*current);
				if (recipe.implementation == NativePhysicalImplementation::WINDOW) {
					REQUIRE(current->children.size() == 1);
					REQUIRE(current->cost.global_rows == current->children[0]->cost.global_rows);
					REQUIRE(current->cost.local_rows == current->children[0]->cost.local_rows);
					REQUIRE(recipe.estimated_cardinality == idx_t(current->children[0]->cost.global_rows));
				}
				for (auto &child : current->children) {
					pending.push_back(child);
				}
			}
			auto selected = NativeRuleFragment::ExtractLogicalPlan(
			    memo, root, [&](GroupId group) { return group == target ? alternative : GroupExpressionId(); }, budget,
			    *binder);
			CostBasedOptimizerOptions options;
			options.optional_work_limit = 0;
			CostBasedOptimizer builder(*binder, *con.context, options);
			auto physical = builder.Optimize(std::move(selected));
			REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::HASH_JOIN) > 0);
			REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::CROSS_PRODUCT) == 0);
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
				auto actual = prepared->Execute();
				REQUIRE_NO_FAIL(*actual);
				REQUIRE(actual->GetTypes() == expected->GetTypes());
				REQUIRE(actual->Collection().Count() == expected->Collection().Count());
				auto a = actual->Collection().GetRows();
				auto e = expected->Collection().GetRows();
				for (idx_t r = 0; r < expected->Collection().Count(); r++) {
					for (idx_t c = 0; c < expected->ColumnCount(); c++) {
						REQUIRE(Value::NotDistinctFrom(a.GetValue(c, r), e.GetValue(c, r)));
					}
				}
			}
			config.get_result_collector = nullptr;
		}
	}
}

TEST_CASE("CBO comma-filter regions retain effect barriers and arbitrary predicate fallback",
          "[cbo][cbo_cross_filter]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE cf_guard_a(k INTEGER); INSERT INTO cf_guard_a VALUES (1),(2),(NULL); CREATE TABLE cf_guard_b(k "
	    "INTEGER); INSERT INTO cf_guard_b VALUES (1),(1),(2),(NULL); CREATE SEQUENCE cf_guard_seq"));
	idx_t query_index = 0;
	for (const auto &sql :
	     {"SELECT a.v,b.k FROM (SELECT k,nextval('cf_guard_seq') v FROM cf_guard_a) a,cf_guard_b b WHERE a.k=b.k",
	      "SELECT a.k,b.k FROM cf_guard_a a,cf_guard_b b WHERE false"}) {
		INFO(sql);
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, sql, binder);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(logical));
		auto count = memo.GetExpressionCount();
		Optimizer optimizer(*binder, *con.context);
		NativeRuleRegistry registry;
		RegisterNativeFilterRules(registry);
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
		if (query_index++ == 0) {
			REQUIRE(search.GetCandidateRecords().size() == 1);
			const auto &candidate = search.GetCandidateRecords()[0];
			REQUIRE(candidate.rule == RuleId(1));
			REQUIRE(memo.ResolveGroup(candidate.target) == memo.ResolveGroup(root));
			auto selected = memo.ExtractLogicalPlan(candidate.insertion.expression, *binder, budget);
			idx_t crosses = 0;
			idx_t filters = 0;
			idx_t scans = 0;
			idx_t volatile_expressions = 0;
			vector<reference<LogicalOperator>> pending {*selected};
			while (!pending.empty()) {
				auto &op = pending.back().get();
				pending.pop_back();
				crosses += op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
				filters += op.type == LogicalOperatorType::LOGICAL_FILTER;
				scans += op.type == LogicalOperatorType::LOGICAL_GET;
				REQUIRE(op.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
				for (auto &expression : op.expressions) {
					volatile_expressions += expression->IsVolatile();
				}
				for (auto &child : op.children) {
					pending.emplace_back(*child);
				}
			}
			REQUIRE(crosses == 1);
			REQUIRE(filters == 1);
			REQUIRE(scans == 2);
			REQUIRE(volatile_expressions == 1);
		} else {
			REQUIRE(search.GetCandidateRecords().empty());
			REQUIRE(memo.GetExpressionCount() == count);
		}
		con.Rollback();
	}
	auto sequence = con.Query("SELECT nextval('cf_guard_seq')");
	REQUIRE_NO_FAIL(*sequence);
	REQUIRE(CHECK_COLUMN(sequence, 0, {1}));
	const string sql = "SELECT a.k,b.k FROM cf_guard_a a,cf_guard_b b WHERE (a.k+b.k)%2=0 ORDER BY 1,2";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, sql, binder);
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
	con.Rollback();
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	auto actual = con.Query(sql);
	REQUIRE_NO_FAIL(*actual);
	REQUIRE(actual->Collection().Count() == expected->Collection().Count());
	auto a = actual->Collection().GetRows();
	auto e = expected->Collection().GetRows();
	for (idx_t r = 0; r < expected->Collection().Count(); r++) {
		for (idx_t c = 0; c < expected->ColumnCount(); c++) {
			REQUIRE(Value::NotDistinctFrom(a.GetValue(c, r), e.GetValue(c, r)));
		}
	}
}

TEST_CASE("CBO row-preserving candidates retain selected child cardinality", "[cbo][cbo_selected_rows]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE cf_fact AS SELECT (i%10)::INTEGER AS k,CASE WHEN i=0 THEN NULL ELSE i::INTEGER END AS v "
	    "FROM range(100) t(i); CREATE TABLE cf_dim AS SELECT (i%10)::INTEGER AS k,"
	    "CASE WHEN i=0 THEN NULL ELSE i::VARCHAR END AS s FROM range(100) t(i)"));
	const string unordered =
	    "SELECT k,v+1 AS shifted,s,n,sum(n) OVER (ORDER BY k,v NULLS LAST,s NULLS LAST) FROM "
	    "(SELECT f.k,f.v,d.s,row_number() OVER(PARTITION BY f.k ORDER BY f.v NULLS LAST,d.s NULLS LAST) AS n "
	    "FROM cf_fact f,cf_dim d WHERE f.k=d.k) t";
	const string ordered = unordered + " ORDER BY k,shifted NULLS LAST,s NULLS LAST";
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		for (bool enforce_order : {false, true}) {
			CAPTURE(limit, enforce_order);
			con.BeginTransaction();
			shared_ptr<Binder> binder;
			auto logical = BindOptimizerQuery(con, enforce_order ? unordered : ordered, binder);
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(logical));
			Optimizer optimizer(*binder, *con.context);
			SearchBudget budget(*con.context, limit);
			NativeRuleRegistry registry;
			RegisterNativeFilterRules(registry);
			NativeRuleSearch rules(optimizer, memo, budget, registry);
			REQUIRE(rules.Explore() == (limit ? SchedulerResult::COMPLETED : SchedulerResult::BUDGET_EXHAUSTED));
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			SelectedRowEstimateInspector provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			if (enforce_order) {
				required.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
			}
			SearchEngine engine(memo, statistics, budget, provider, false);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			REQUIRE(provider.inspected > 0);
			REQUIRE(provider.inspected_projections > 0);
			REQUIRE(provider.inspected_scalar > 0);
			REQUIRE(provider.inspected_sorts > 0);
			if (enforce_order) {
				REQUIRE(provider.inspected_enforcers > 0);
			}
			if (!enforce_order) {
				auto version = memo.GetVersion();
				auto unknown = make_shared_ptr<CostContext>(*result.best->children[0]);
				unknown->cost.statistics_unknown = true;
				SearchBudget control_budget(*con.context, 1000000);
				SearchEnvironment environment;
				auto candidate = FirstSeedForTest(provider, root, required, environment, control_budget);
				REQUIRE(candidate);
				REQUIRE(candidate->pricing);
				auto finalized = candidate->pricing.Evaluate(
				    DirectFinalizationContext(*result.best, required, environment, {unknown}), control_budget, false);
				REQUIRE(finalized);
				REQUIRE(finalized->cost.inputs[0].has_unknown_rows);
				REQUIRE(finalized->cost.output.has_unknown_rows);
				REQUIRE(memo.GetVersion() == version);
			}
			con.Rollback();
		}
	}
	auto expected = con.Query(ordered);
	REQUIRE_NO_FAIL(*expected);
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		auto prepared = con.Prepare(ordered);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, ordered, binder);
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
		CostBasedOptimizerOptions options;
		options.optional_work_limit = limit;
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(logical));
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
			auto actual = prepared->Execute();
			REQUIRE_NO_FAIL(*actual);
			REQUIRE(actual->GetTypes() == expected->GetTypes());
			REQUIRE(actual->Collection().Count() == expected->Collection().Count());
			auto a = actual->Collection().GetRows();
			auto e = expected->Collection().GetRows();
			for (idx_t r = 0; r < expected->Collection().Count(); r++) {
				for (idx_t c = 0; c < expected->ColumnCount(); c++) {
					REQUIRE(Value::NotDistinctFrom(a.GetValue(c, r), e.GetValue(c, r)));
				}
			}
		}
		config.get_result_collector = nullptr;
	}
}

TEST_CASE("CBO UNION ALL preserves selected raw sums and native cost boundaries", "[cbo][cbo_union_selected_rows]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ur_fact AS SELECT (i%10)::INTEGER AS k,CASE WHEN i=0 THEN NULL ELSE "
	                          "i::INTEGER END AS v FROM range(100) t(i); "
	                          "CREATE TABLE ur_dim AS SELECT (i%10)::INTEGER AS k,CASE WHEN i=0 THEN NULL ELSE "
	                          "i::VARCHAR END AS s FROM range(100) t(i)"));
	const string branch = "SELECT f.k,f.v,d.s FROM ur_fact f,ur_dim d WHERE f.k=d.k";
	const string sql = branch + " UNION ALL " + branch;
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		CAPTURE(limit);
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, sql, binder);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(logical));
		Optimizer optimizer(*binder, *con.context);
		SearchBudget budget(*con.context, limit);
		NativeRuleRegistry registry;
		RegisterNativeFilterRules(registry);
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		REQUIRE(rules.Explore() == (limit ? SchedulerResult::COMPLETED : SchedulerResult::BUDGET_EXHAUSTED));
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		SelectedRowEstimateInspector provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider, false);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		REQUIRE(provider.inspected_unions > 0);
		REQUIRE(result.best->children.size() == 2);
		PhysicalSearchSession controls(*con.context, memo, statistics);
		SearchBudget control_budget(*con.context, 1000000);
		SearchEnvironment environment;
		auto candidate = FirstSeedForTest(controls, root, required, environment, control_budget);
		REQUIRE(candidate);
		REQUIRE(candidate->cost.operation == CostOperation::UNION_ALL);
		REQUIRE(candidate->pricing);
		auto version = memo.GetVersion();
		auto representative_rows = statistics.GetGroupStatistics(root).GetEstimatedRows();
		struct RowCase {
			double left;
			double right;
			double left_cost;
			double right_cost;
			double sum;
			idx_t hint;
			bool left_unknown;
			bool right_unknown;
		};
		const auto maximum = std::numeric_limits<double>::max();
		const vector<RowCase> cases {
		    {0, 0, 1, 1, 1, 1, false, false},
		    {0, 17, 1, 17, 17, 17, false, true},
		    {0.25, 0.5, 1, 1, 1, 1, true, false},
		    {maximum, maximum, maximum, maximum, maximum, std::numeric_limits<idx_t>::max(), false, true}};
		for (const auto &entry : cases) {
			CAPTURE(entry.left, entry.right);
			auto left = make_shared_ptr<CostContext>(*result.best->children[0]);
			auto right = make_shared_ptr<CostContext>(*result.best->children[1]);
			left->cost.global_rows = left->cost.local_rows = entry.left;
			right->cost.global_rows = right->cost.local_rows = entry.right;
			left->cost.statistics_unknown = entry.left_unknown;
			right->cost.statistics_unknown = entry.right_unknown;
			for (auto &child : {left, right}) {
				auto view = child->statistics->CopyStatistics(control_budget);
				// Controlled estimates do not introduce a semantic row bound.
				view.relation.max_cardinality = optional_idx();
				RelationStatisticsHelper::ApplyCardinality(view.relation, child->cost.global_rows);
				view.rows = view.GetEstimatedRows();
				child->statistics = statistics.CreateSnapshot(child->key->group, view, control_budget);
			}
			auto owner = DirectFinalizationContext(*result.best, required, environment, {left, right});
			owner.statistics.reset();
			owner.baseline_statistics.reset();
			owner.derive_plan_statistics = true;
			owner.DeriveStatistics(memo, statistics, control_budget);
			CHECK(owner.statistics->cardinality == CardinalityValue(entry.left) + CardinalityValue(entry.right));
			auto finalized = candidate->pricing.Evaluate(owner, control_budget, false);
			REQUIRE(finalized);
			REQUIRE(finalized->cost.inputs[0].global_rows == entry.left_cost);
			REQUIRE(finalized->cost.inputs[1].global_rows == entry.right_cost);
			REQUIRE(finalized->cost.inputs[0].local_rows == entry.left_cost);
			REQUIRE(finalized->cost.inputs[1].local_rows == entry.right_cost);
			REQUIRE(finalized->cost.output.global_rows == entry.sum);
			REQUIRE(finalized->cost.output.local_rows == entry.sum);
			REQUIRE(finalized->cost.output.has_unknown_rows == (entry.left_unknown || entry.right_unknown));
			REQUIRE(controls.GetParameters(*finalized).estimated_cardinality == entry.hint);
		}
		for (auto invalid : {-1.0, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
			auto left = make_shared_ptr<CostContext>(*result.best->children[0]);
			auto right = result.best->children[1];
			left->cost.global_rows = invalid;
			REQUIRE_THROWS_MATCHES(
			    candidate->pricing.Evaluate(
			        DirectFinalizationContext(*result.best, required, environment, {left, right}), control_budget,
			        false),
			    std::exception,
			    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("Invalid selected child row estimate")));
			left->cost.global_rows = 1;
			left->cost.local_rows = invalid;
			REQUIRE_THROWS_MATCHES(
			    candidate->pricing.Evaluate(
			        DirectFinalizationContext(*result.best, required, environment, {left, right}), control_budget,
			        false),
			    std::exception,
			    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("Invalid selected child row estimate")));
		}
		REQUIRE_THROWS_MATCHES(
		    candidate->pricing.Evaluate(DirectFinalizationContext(*result.best, required, environment, {}),
		                                control_budget, false),
		    std::exception,
		    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("Stale or incomplete native cost statistics")));
		REQUIRE_THROWS_MATCHES(
		    candidate->pricing.Evaluate(
		        DirectFinalizationContext(*result.best, required, environment, {result.best->children[0]}),
		        control_budget, false),
		    std::exception,
		    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("Stale or incomplete native cost statistics")));
		REQUIRE_THROWS_MATCHES(
		    candidate->pricing.Evaluate(
		        DirectFinalizationContext(*result.best, required, environment,
		                                  {shared_ptr<const CostContext>(), result.best->children[1]}),
		        control_budget, false),
		    std::exception,
		    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("require the selected child pair")));
		REQUIRE(memo.GetVersion() == version);
		REQUIRE(statistics.GetGroupStatistics(root).GetEstimatedRows() == representative_rows);
		con.Rollback();
	}
	const string ordered = sql + " ORDER BY 1,2 NULLS LAST,3 NULLS LAST";
	auto expected = con.Query(ordered);
	REQUIRE_NO_FAIL(*expected);
	REQUIRE(expected->Collection().Count() == 2000);
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		auto prepared = con.Prepare(ordered);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindOptimizerQuery(con, ordered, binder);
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
		CostBasedOptimizerOptions options;
		options.optional_work_limit = limit;
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(logical));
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
			auto actual = prepared->Execute();
			REQUIRE_NO_FAIL(*actual);
			REQUIRE(actual->GetTypes() == expected->GetTypes());
			REQUIRE(actual->Collection().Count() == expected->Collection().Count());
			auto a = actual->Collection().GetRows();
			auto e = expected->Collection().GetRows();
			for (idx_t r = 0; r < expected->Collection().Count(); r++) {
				for (idx_t c = 0; c < expected->ColumnCount(); c++) {
					REQUIRE(Value::NotDistinctFrom(a.GetValue(c, r), e.GetValue(c, r)));
				}
			}
		}
		config.get_result_collector = nullptr;
	}
}

TEST_CASE("CBO prices dense and sparse state merges against direct aggregation", "[cbo][cbo_grouped_join_setup]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=2; CREATE TABLE fact AS SELECT i%1000 AS k, (i*17)%100 AS m FROM range(100000) t(i);"
	    "CREATE TABLE dim AS SELECT i AS k,i%7 AS a,i%11 AS b,i%13 AS c,i%17 AS d FROM range(1000) t(i); ANALYZE"));
	for (const string &keys : vector<string> {"dim.k", "a", "a,b,c,d"}) {
		CAPTURE(keys);
		const auto sql = "SELECT " + keys + ",sum(m) FROM fact JOIN dim ON fact.k=dim.k GROUP BY " + keys;
		for (bool enabled : {false, true}) {
			CAPTURE(enabled);
			REQUIRE_NO_FAIL(con.Query(enabled ? "RESET disabled_optimizers"
			                                  : "SET disabled_optimizers='partial_aggregate_pushdown'"));
			con.BeginTransaction();
			shared_ptr<Binder> binder;
			auto query = BindOptimizerQuery(con, sql, binder);
			CostBasedOptimizer optimizer(*binder, *con.context);
			auto physical = optimizer.Optimize(std::move(query));
			auto dense = OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::PERFECT_HASH_GROUP_BY);
			auto regular = OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::HASH_GROUP_BY);
			auto &info = optimizer.GetInfo();
			CAPTURE(info.selected_cost, info.incumbent_cost, info.optional_work, dense, regular);
			CHECK(regular == (keys == "a,b,c,d" ? 1 : 0));
			CHECK(dense == idx_t(enabled) + idx_t(keys != "a,b,c,d"));
			con.Commit();
		}
	}
}

TEST_CASE("CBO reserves hash sink startup memory before admitting partial aggregation",
          "[cbo][cbo_grouped_join_memory]") {
	const bool prune = GENERATE(false, true);
	const auto limit = GENERATE(5, 6, 8);
	const bool variable = GENERATE(false, true);
	CAPTURE(prune, limit, variable);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=2; SET memory_limit='1GB';"
	              "CREATE TABLE dim AS SELECT range::INTEGER id, (range%10)::INTEGER region FROM range(1000);"
	              "CREATE TABLE fact AS SELECT range::INTEGER id, (range%1000)::INTEGER k,"
	              "(range%101)::INTEGER v, (range%101)::VARCHAR s FROM range(200000); ANALYZE"));
	// A string minimum keeps the ordinary hash merge and its startup reservation.
	const string measure = variable ? "min(f.s)" : "sum(f.v)";
	const string sql = "SELECT d.region,count(*) n," + measure +
	                   " total FROM fact f JOIN dim d ON f.k=d.id "
	                   "GROUP BY d.region ORDER BY d.region";
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.enable_pruning = prune;
		options.environment.resources.memory_limit_bytes = limit * 1024 * 1024;
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(planner.plan));
		REQUIRE(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::PERFECT_HASH_GROUP_BY) ==
		        (variable ? 1 : 2));
		CHECK(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::HASH_GROUP_BY) ==
		      (variable && limit == 8 ? 1 : 0));
	}
	con.Commit();
}

TEST_CASE("CBO prices conditional aggregate alternatives for a join", "[cbo][cbo_case_pricing]") {
	const bool prune = GENERATE(false, true);
	const bool disabled = GENERATE(false, true);
	const bool nested = GENERATE(false, true);
	CAPTURE(prune, disabled, nested);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE dim AS SELECT i, (i%4)::INTEGER region FROM range(1000) t(i);"
	              "CREATE TABLE fact AS SELECT i%1000 k, i::INTEGER v FROM range(200000) t(i); ANALYZE"));
	if (disabled) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='case_to_filter_aggregate'"));
	}
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	const string sql =
	    "SELECT region, sum(CASE WHEN v>10 THEN 1 ELSE 0 END) s FROM dim JOIN fact ON i=k GROUP BY region";
	auto plan = BindOptimizerQuery(
	    con, nested ? "SELECT region,max(s) FROM (" + sql + ") q GROUP BY region" : sql + " ORDER BY s", binder);
	CostBasedOptimizerOptions options;
	options.enable_pruning = prune;
	CostBasedOptimizer optimizer(*binder, *con.context, options);
	bool priced_case = false;
	bool priced_filter = false;
	auto inspect = [&](const Memo &memo, const SearchEngine &engine, const CostContext &winner) {
		CHECK(winner.IsExecutable());
		for (idx_t i = 0; i < engine.GetContextCount(); i++) {
			for (auto &record : engine.GetOptimizationContext(OptimizationContextId(i)).cost_contexts) {
				if (!record->IsExecutable()) {
					continue;
				}
				auto &op = memo.GetOperatorSnapshot(record->expression).GetOperator();
				if (op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
					continue;
				}
				for (auto &expr : op.expressions) {
					auto &aggregate = expr->Cast<BoundAggregateExpression>();
					priced_filter |= bool(aggregate.GetFilter());
					for (auto &arg : aggregate.GetChildren()) {
						priced_case |= arg->GetExpressionClass() == ExpressionClass::BOUND_CASE;
					}
				}
			}
		}
	};
	auto selection = optimizer.OptimizePhysicalSelectionForTesting(std::move(plan), inspect);
	auto physical = SealAndTranslate(*con.context, std::move(selection.root));
	const auto &info = optimizer.GetInfo();
	REQUIRE_FALSE(info.stages.empty());
	CHECK(info.stages.back().outcome == SearchOutcome::COMPLETED);
	CHECK(priced_case);
	CHECK(priced_filter == !disabled);
	if (!disabled && !nested) {
		CHECK(info.selected_cost < info.incumbent_cost);
	}
	for (auto &stage : info.stages) {
		if (stage.had_plan) {
			CHECK(info.selected_cost <= stage.best_cost);
		}
	}
	CHECK(info.optional_work < options.optional_work_limit);
	CHECK(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::HASH_JOIN) == 1);
	con.Rollback();
}

TEST_CASE("CBO prices filtered set join orientations and retains savings under a limited budget",
          "[cbo][cbo_set_pricing]") {
	const bool anti = GENERATE(false, true);
	const bool prune = GENERATE(false, true);
	enum class Scenario { BOTH, NO_PUSHDOWN, ONE_FILTER, FIXED_DIRECTION, LIMITED };
	const auto scenario = GENERATE(Scenario::BOTH, Scenario::NO_PUSHDOWN, Scenario::ONE_FILTER,
	                               Scenario::FIXED_DIRECTION, Scenario::LIMITED);
	CAPTURE(anti, prune, idx_t(scenario));
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE x AS SELECT i, nullif(i%31,0) k FROM range(10000) t(i);"
	                          "CREATE TABLE y AS SELECT i, nullif(i%31,0) k FROM range(10000) t(i); ANALYZE"));
	if (scenario == Scenario::NO_PUSHDOWN) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='filter_pushdown'"));
	} else if (scenario == Scenario::FIXED_DIRECTION) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='build_side_probe_side'"));
	}
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	const string operation = anti ? " EXCEPT " : " INTERSECT ";
	const string predicate = scenario == Scenario::ONE_FILTER ? "" : " WHERE i>9000";
	auto plan = BindOptimizerQuery(
	    con, "SELECT count(*) FROM (SELECT k FROM x WHERE i<1000" + operation + "SELECT k FROM y" + predicate + ") t",
	    binder);
	CostBasedOptimizerOptions options;
	options.enable_pruning = prune;
	if (scenario == Scenario::LIMITED) {
		options.optional_work_limit = 4096;
	}
	CostBasedOptimizer optimizer(*binder, *con.context, options);
	set<JoinType> priced;
	auto inspect = [&](const Memo &memo, const SearchEngine &engine, const CostContext &winner) {
		CHECK(winner.IsExecutable());
		for (idx_t i = 0; i < engine.GetContextCount(); i++) {
			for (auto &record : engine.GetOptimizationContext(OptimizationContextId(i)).cost_contexts) {
				if (!record->IsExecutable() || record->input.operation != CostOperation::HASH_JOIN) {
					continue;
				}
				auto &op = memo.GetOperatorSnapshot(record->expression).GetOperator();
				REQUIRE(op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
				auto &join = op.Cast<LogicalComparisonJoin>();
				REQUIRE(join.conditions.size() == 1);
				CHECK(join.conditions.front().GetComparisonType() == ExpressionType::COMPARE_NOT_DISTINCT_FROM);
				priced.insert(join.join_type);
			}
		}
	};
	auto selection = optimizer.OptimizePhysicalSelectionForTesting(std::move(plan), inspect);
	auto physical = SealAndTranslate(*con.context, std::move(selection.root));
	const auto &info = optimizer.GetInfo();
	REQUIRE_FALSE(info.stages.empty());
	CHECK(info.optional_work <= options.optional_work_limit);
	CHECK(info.stages.back().outcome == SearchOutcome::COMPLETED);
	CHECK(info.selected_cost <= info.incumbent_cost);
	CHECK(priced.count(anti ? JoinType::ANTI : JoinType::SEMI));
	if (scenario == Scenario::LIMITED) {
		CHECK(info.selected_cost < info.incumbent_cost);
	} else {
		CHECK(priced.count(anti ? JoinType::RIGHT_ANTI : JoinType::RIGHT_SEMI) ==
		      idx_t(scenario != Scenario::FIXED_DIRECTION));
	}
	CHECK(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::HASH_JOIN) == 1);
	con.Rollback();
}

TEST_CASE("CBO reserves pricing work for a grouped two-way join", "[cbo][cbo_grouped_join_pricing]") {
	const bool prune = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE dim AS SELECT i, (i%4)::INTEGER region FROM range(1000) t(i);"
	              "CREATE TABLE fact AS SELECT i%1000 k, i::INTEGER v FROM range(200000) t(i); ANALYZE"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto plan = BindOptimizerQuery(
	    con, "SELECT region, sum(v) s FROM dim JOIN fact ON i=k GROUP BY region ORDER BY s LIMIT 3", binder);
	CostBasedOptimizerOptions options;
	options.enable_pruning = prune;
	CostBasedOptimizer optimizer(*binder, *con.context, options);
	auto physical = optimizer.Optimize(std::move(plan));
	const auto &info = optimizer.GetInfo();
	REQUIRE_FALSE(info.stages.empty());
	CHECK(info.stages.back().outcome == SearchOutcome::COMPLETED);
	CHECK(info.selected_cost < info.incumbent_cost);
	CHECK(info.optional_work < options.optional_work_limit);
	CHECK(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::HASH_JOIN) == 1);
	con.Rollback();
}

TEST_CASE("CBO reprices grouped join alternatives before the query budget is exhausted",
          "[cbo][cbo_grouped_join_pricing]") {
	const bool prune = GENERATE(false, true);
	const bool fixed_order = GENERATE(false, true);
	CAPTURE(prune, fixed_order);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=2; SET memory_limit='1GB';"
	              "CREATE TABLE dim AS SELECT range::INTEGER id, (range%10)::INTEGER region FROM range(1000);"
	              "CREATE TABLE small AS SELECT range::INTEGER id FROM range(100);"
	              "CREATE TABLE fact AS SELECT range::INTEGER id, (range%1000)::INTEGER k,"
	              "(range%101)::INTEGER v FROM range(200000); ANALYZE"));
	if (fixed_order) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='join_order,build_side_probe_side'"));
	}
	const string sql = "SELECT d.region,count(*) n,sum(f.v) total FROM fact f JOIN dim d ON f.k=d.id "
	                   "JOIN small s ON d.id=s.id GROUP BY d.region ORDER BY d.region";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.enable_pruning = prune;
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(planner.plan));
		const auto &info = optimizer.GetInfo();
		if (fixed_order) {
			CHECK(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::PERFECT_HASH_GROUP_BY) == 1);
			CHECK(OptimizerPhysicalCount(physical->Root(), PhysicalOperatorType::HASH_GROUP_BY) == 0);
		}
		CHECK(info.selected_cost < info.incumbent_cost);
		CHECK(info.optional_work < options.optional_work_limit);
		REQUIRE_FALSE(info.stages.empty());
		auto &pricing = info.stages.back();
		CHECK(pricing.outcome == SearchOutcome::COMPLETED);
		CHECK(pricing.best_cost == info.selected_cost);
		for (auto enabled : pricing.exploration_rules) {
			CHECK_FALSE(enabled);
		}
		idx_t work = info.pre_search_work;
		for (auto &stage : info.stages) {
			work += stage.optional_work;
		}
		CHECK(work == info.optional_work);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = std::move(physical);
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
	}
	con.Commit();
	auto result = prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Collection().Count() == 10);
	vector<int64_t> totals(10, 0);
	for (idx_t i = 0; i < 200000; i++) {
		if (i % 1000 < 100) {
			totals[i % 10] += i % 101;
		}
	}
	for (idx_t i = 0; i < totals.size(); i++) {
		CHECK(result->Collection().GetValue(0, i) == Value::INTEGER(NumericCast<int32_t>(i)));
		CHECK(result->Collection().GetValue(1, i) == Value::BIGINT(2000));
		CHECK(result->Collection().GetValue(2, i) == Value::HUGEINT(totals[i]));
	}
}

TEST_CASE("CBO product compilation consumes default and explicit search strategies and reuses their fixed plans",
          "[cbo][cbo_optimizer][cbo_a55_product_stages]") {
	const auto strategy = GENERATE(0, 1, 2, 3);
	const auto quota = GENERATE(0, 200000);
	const auto pruning = GENERATE(false, true);
	CAPTURE(strategy, quota, pruning);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ps_a(k INTEGER); INSERT INTO ps_a VALUES(1),(2),(NULL); "
	                          "CREATE TABLE ps_b(k INTEGER); INSERT INTO ps_b VALUES(1),(1),(2); "
	                          "CREATE TABLE ps_c(k INTEGER); INSERT INTO ps_c VALUES(1),(2)"));
	const string sql = "SELECT a.k,b.k,c.k FROM ps_a a JOIN ps_b b ON a.k=b.k JOIN ps_c c ON b.k=c.k "
	                   "ORDER BY a.k,b.k,c.k";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	optional_ptr<PhysicalOperator> fixed;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.optional_work_limit = quota;
		options.enable_pruning = pruning;
		if (strategy == 1) {
			options.stages = vector<SearchStage> {{SearchStageId(10), vector<RuleId> {}}, {SearchStageId(20)}};
		} else if (strategy == 2) {
			options.stages =
			    vector<SearchStage> {{SearchStageId(10), vector<RuleId> {}, idx_t(0)}, {SearchStageId(20)}};
		} else if (strategy == 3) {
			options.stages = vector<SearchStage> {{SearchStageId(11), vector<RuleId> {}}};
		}
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		options.stages = vector<SearchStage> {};
		auto physical = optimizer.Optimize(std::move(planner.plan));
		const auto &info = optimizer.GetInfo();
		REQUIRE(info.physical_built);
		REQUIRE(info.search_finished);
		REQUIRE(info.had_incumbent);
		CHECK(info.initial_contexts > 0);
		REQUIRE(info.stages.size() == (quota && strategy != 3 ? 2 : 1));
		CHECK(info.stages[0].stage == SearchStageId(strategy == 0 ? 0 : strategy == 3 ? 11 : 10));
		CHECK(info.stages[0].had_plan);
		idx_t work = 0;
		for (auto &stage : info.stages) {
			work += stage.optional_work;
			CHECK(stage.had_plan);
			CHECK(stage.best_cost >= 0);
		}
		CHECK(info.pre_search_work + work == info.optional_work);
		CHECK(info.optional_work <= idx_t(quota));
		CHECK(info.selected_cost <= info.incumbent_cost);
		for (auto enabled : info.stages[0].exploration_rules) {
			CHECK_FALSE(enabled);
		}
		if (!quota) {
			CHECK(info.outcome == SearchOutcome::BUDGET_WITH_PLAN);
			CHECK(info.optional_work == 0);
			CHECK(info.contexts == info.initial_contexts);
		} else if (strategy == 3) {
			CHECK(info.outcome == SearchOutcome::COMPLETED);
			CHECK(info.logical_candidates == 0);
		} else {
			CHECK(info.stages[1].stage == SearchStageId(strategy == 0 ? 1 : 20));
			idx_t enabled = 0;
			for (auto rule : info.stages[1].exploration_rules) {
				enabled += rule;
			}
			CHECK(enabled > 0);
			CHECK(info.join_candidates > 0);
			if (strategy == 0) {
				CHECK(info.stages[0].optional_work <= MinValue<idx_t>(4096, quota / 8));
			} else if (strategy == 2) {
				CHECK(info.stages[0].optional_work == 0);
				CHECK(info.stages[0].outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
				if (info.optional_work == idx_t(quota)) {
					CHECK(info.stages[1].outcome == SearchOutcome::BUDGET_WITH_PLAN);
					CHECK(info.outcome == SearchOutcome::BUDGET_WITH_PLAN);
				} else {
					CHECK(info.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
				}
			}
		}
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = std::move(physical);
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		fixed = owner.physical_plan->Root();
	}
	con.Commit();
	auto check = [](QueryResult &result) {
		REQUIRE_NO_FAIL(result);
		CHECK(result.GetTypes() ==
		      vector<LogicalType> {LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER});
		REQUIRE(result.Collection().Count() == 3);
		for (idx_t row = 0; row < 3; row++) {
			for (idx_t col = 0; col < 3; col++) {
				CHECK(result.Collection().GetValue(col, row) == Value::INTEGER(row < 2 ? 1 : 2));
			}
		}
	};
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		CHECK(&data.physical_plan->Root() == fixed.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto result = prepared->Execute();
		check(*result);
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 2);
	if (strategy == 0) {
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET debug_cbo_budget=" + std::to_string(quota)));
		auto result = con.Query(sql);
		check(*result);
	}
}

TEST_CASE("CBO product strategies reject all invalid stage configuration before metadata callbacks",
          "[cbo][cbo_optimizer][cbo_a55_product_stages]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ps_guard(k INTEGER); INSERT INTO ps_guard VALUES(1),(2)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT k FROM ps_guard", binder);
	static idx_t callbacks;
	callbacks = 0;
	OptimizerInputGet(*logical).function.cardinality = [](ClientContext &, const FunctionData *) {
		callbacks++;
		return make_uniq<NodeStatistics>(2);
	};
	CostBasedOptimizerOptions options;
	SECTION("empty strategy") {
		options.stages = vector<SearchStage> {};
	}
	SECTION("invalid stage identity") {
		options.stages = vector<SearchStage> {{SearchStageId()}};
	}
	SECTION("duplicate stage identities") {
		options.stages = vector<SearchStage> {{SearchStageId(10)}, {SearchStageId(10)}};
	}
	SECTION("unknown rule in a later stage") {
		options.stages = vector<SearchStage> {{SearchStageId(10)}, {SearchStageId(20), vector<RuleId> {RuleId(999)}}};
	}
	SECTION("invalid rule identity") {
		options.stages = vector<SearchStage> {{SearchStageId(10), vector<RuleId> {RuleId()}}};
	}
	SECTION("duplicate rule identities") {
		options.stages = vector<SearchStage> {{SearchStageId(10), vector<RuleId> {RuleId(0), RuleId(0)}}};
	}
	CostBasedOptimizer optimizer(*binder, *con.context, options);
	CHECK_THROWS_MATCHES(optimizer.Optimize(std::move(logical)), std::exception,
	                     ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("CBO")));
	CHECK(callbacks == 0);
	CHECK_FALSE(optimizer.GetInfo().had_incumbent);
	CHECK_FALSE(optimizer.GetInfo().search_finished);
	CHECK_FALSE(optimizer.GetInfo().physical_built);
	con.Rollback();
}

TEST_CASE("CBO product reports a locally limited search without a plan as limited rather than infeasible",
          "[cbo][cbo_optimizer][cbo_a55_product_stages]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ps_no_plan(k INTEGER); INSERT INTO ps_no_plan VALUES(1),(2)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT a.k FROM ps_no_plan a JOIN ps_no_plan b ON a.k=b.k", binder);
	CostBasedOptimizerOptions options;
	options.environment.resources.require_known_memory = true;
	options.stages = vector<SearchStage> {{SearchStageId(10), nullopt, idx_t(0)}};
	CostBasedOptimizer optimizer(*binder, *con.context, options);
	CHECK_THROWS_MATCHES(optimizer.Optimize(std::move(logical)), std::exception,
	                     ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("stage work limit")));
	CHECK_FALSE(optimizer.GetInfo().had_incumbent);
	CHECK(optimizer.GetInfo().search_finished);
	CHECK_FALSE(optimizer.GetInfo().physical_built);
	CHECK(optimizer.GetInfo().outcome == SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN);
	REQUIRE(optimizer.GetInfo().stages.size() == 1);
	CHECK_FALSE(optimizer.GetInfo().stages[0].had_plan);
	CHECK(optimizer.GetInfo().stages[0].optional_work == 0);
	con.Rollback();
}

TEST_CASE("CBO product stage cost targets stop later search only with a qualifying native plan",
          "[cbo][cbo_optimizer][cbo_a55_cost_threshold]") {
	const auto reached = GENERATE(false, true);
	const auto pruning = GENERATE(false, true);
	CAPTURE(reached, pruning);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ps_a(k INTEGER); INSERT INTO ps_a VALUES(1),(2),(NULL); "
	                          "CREATE TABLE ps_b(k INTEGER); INSERT INTO ps_b VALUES(1),(1),(2); "
	                          "CREATE TABLE ps_c(k INTEGER); INSERT INTO ps_c VALUES(1),(2)"));
	const string sql = "SELECT a.k,b.k,c.k FROM ps_a a JOIN ps_b b ON a.k=b.k JOIN ps_c c ON b.k=c.k "
	                   "ORDER BY a.k,b.k,c.k";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	optional_ptr<PhysicalOperator> fixed;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.optional_work_limit = 200000;
		options.enable_pruning = pruning;
		options.stages = vector<SearchStage> {
		    {SearchStageId(10), vector<RuleId> {}, idx_t(0), reached ? std::numeric_limits<double>::max() : 0.0},
		    {SearchStageId(20)}};
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		options.stages->at(0).cost_threshold = nullopt;
		auto physical = optimizer.Optimize(std::move(planner.plan));
		const auto &info = optimizer.GetInfo();
		REQUIRE(info.physical_built);
		REQUIRE(info.search_finished);
		REQUIRE(info.had_incumbent);
		REQUIRE(info.stages.size() == (reached ? 1 : 2));
		CHECK(info.stages[0].stage == SearchStageId(10));
		CHECK(info.stages[0].had_plan);
		CHECK(info.stages[0].optional_work == 0);
		CHECK(info.stages[0].best_cost > 0);
		CHECK(info.stages[0].outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
		CHECK(info.selected_cost <= info.incumbent_cost);
		if (reached) {
			CHECK(info.outcome == SearchOutcome::COST_THRESHOLD_WITH_PLAN);
			CHECK(info.optional_work == info.pre_search_work);
			CHECK(info.logical_candidates == 0);
		} else {
			CHECK(info.outcome != SearchOutcome::COST_THRESHOLD_WITH_PLAN);
			CHECK(info.stages[1].stage == SearchStageId(20));
			CHECK(info.stages[1].optional_work > 0);
			CHECK(info.join_candidates > 0);
		}
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = std::move(physical);
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		fixed = owner.physical_plan->Root();
	}
	con.Commit();
	auto check = [](QueryResult &result) {
		REQUIRE_NO_FAIL(result);
		CHECK(result.GetTypes() ==
		      vector<LogicalType> {LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER});
		REQUIRE(result.Collection().Count() == 3);
		for (idx_t row = 0; row < 3; row++) {
			for (idx_t col = 0; col < 3; col++) {
				CHECK(result.Collection().GetValue(col, row) == Value::INTEGER(row < 2 ? 1 : 2));
			}
		}
	};
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		CHECK(&data.physical_plan->Root() == fixed.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto result = prepared->Execute();
		check(*result);
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 2);
}

TEST_CASE("CBO product stage time limits retain fixed native plans and continue with the query budget",
          "[cbo][cbo_optimizer][cbo_a55_stage_time]") {
	const auto time_ms = GENERATE(0, 1);
	const auto quota = GENERATE(0, 200000);
	const auto pruning = GENERATE(false, true);
	CAPTURE(time_ms, quota, pruning);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ps_a(k INTEGER); INSERT INTO ps_a VALUES(1),(2),(NULL); "
	                          "CREATE TABLE ps_b(k INTEGER); INSERT INTO ps_b VALUES(1),(1),(2); "
	                          "CREATE TABLE ps_c(k INTEGER); INSERT INTO ps_c VALUES(1),(2)"));
	const string sql = "SELECT a.k,b.k,c.k FROM ps_a a JOIN ps_b b ON a.k=b.k JOIN ps_c c ON b.k=c.k "
	                   "ORDER BY a.k,b.k,c.k";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	optional_ptr<PhysicalOperator> fixed;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.optional_work_limit = quota;
		options.enable_pruning = pruning;
		options.stages = vector<SearchStage> {{SearchStageId(10), nullopt, nullopt, nullopt, idx_t(time_ms)},
		                                      {SearchStageId(20), vector<RuleId> {}}};
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		options.stages->at(0).time_limit_ms = nullopt;
		auto physical = optimizer.Optimize(std::move(planner.plan));
		const auto &info = optimizer.GetInfo();
		REQUIRE(info.physical_built);
		REQUIRE(info.search_finished);
		REQUIRE(info.had_incumbent);
		REQUIRE(info.stages.size() == (quota ? 2 : 1));
		CHECK(info.stages[0].stage == SearchStageId(10));
		CHECK(info.stages[0].had_plan);
		idx_t charged = 0;
		for (auto &stage : info.stages) {
			charged += stage.optional_work;
			CHECK(stage.had_plan);
		}
		CHECK(info.pre_search_work + charged == info.optional_work);
		CHECK(info.optional_work <= idx_t(quota));
		if (!quota) {
			CHECK(info.outcome == SearchOutcome::BUDGET_WITH_PLAN);
			CHECK(info.stages[0].outcome == SearchOutcome::BUDGET_WITH_PLAN);
			CHECK(info.optional_work == 0);
		} else {
			if (!time_ms) {
				CHECK(info.stages[0].outcome == SearchOutcome::STAGE_TIMEOUT_WITH_PLAN);
				CHECK(info.stages[0].optional_work == 0);
			}
			CHECK(info.stages[1].stage == SearchStageId(20));
			CHECK(info.stages[1].optional_work > 0);
			const auto expected = info.stages[1].outcome == SearchOutcome::BUDGET_WITH_PLAN
			                          ? SearchOutcome::BUDGET_WITH_PLAN
			                      : info.stages[0].outcome == SearchOutcome::STAGE_TIMEOUT_WITH_PLAN
			                          ? SearchOutcome::STAGE_TIMEOUT_WITH_PLAN
			                          : SearchOutcome::COMPLETED;
			CHECK(info.outcome == expected);
		}
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = std::move(physical);
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		fixed = owner.physical_plan->Root();
	}
	con.Commit();
	auto check = [](QueryResult &result) {
		REQUIRE_NO_FAIL(result);
		CHECK(result.GetTypes() ==
		      vector<LogicalType> {LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER});
		REQUIRE(result.Collection().Count() == 3);
		for (idx_t row = 0; row < 3; row++) {
			for (idx_t col = 0; col < 3; col++) {
				CHECK(result.Collection().GetValue(col, row) == Value::INTEGER(row < 2 ? 1 : 2));
			}
		}
	};
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		CHECK(&data.physical_plan->Root() == fixed.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto result = prepared->Execute();
		check(*result);
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 2);
}

TEST_CASE("CBO product reports a timed stage without a plan as a timeout rather than infeasible",
          "[cbo][cbo_optimizer][cbo_a55_stage_time]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ps_no_plan(k INTEGER); INSERT INTO ps_no_plan VALUES(1),(2)"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindOptimizerQuery(con, "SELECT a.k FROM ps_no_plan a JOIN ps_no_plan b ON a.k=b.k", binder);
	CostBasedOptimizerOptions options;
	options.environment.resources.require_known_memory = true;
	options.stages = vector<SearchStage> {{SearchStageId(10), nullopt, nullopt, nullopt, idx_t(0)}};
	CostBasedOptimizer optimizer(*binder, *con.context, options);
	CHECK_THROWS_MATCHES(optimizer.Optimize(std::move(logical)), std::exception,
	                     ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("stage time limit")));
	CHECK_FALSE(optimizer.GetInfo().had_incumbent);
	CHECK(optimizer.GetInfo().search_finished);
	CHECK_FALSE(optimizer.GetInfo().physical_built);
	CHECK(optimizer.GetInfo().outcome == SearchOutcome::STAGE_TIMEOUT_WITHOUT_PLAN);
	REQUIRE(optimizer.GetInfo().stages.size() == 1);
	CHECK_FALSE(optimizer.GetInfo().stages[0].had_plan);
	CHECK(optimizer.GetInfo().stages[0].optional_work == 0);
	con.Rollback();
}

TEST_CASE("Complete native product search competes with its costed conditional CTE alternatives",
          "[cbo][cbo_conditional_admission_native]") {
	const auto pruning = GENERATE(false, true);
	const auto staged = GENERATE(false, true);
	CAPTURE(pruning, staged);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET memory_limit='256MB'; CREATE TABLE conditional_inputs AS "
	                          "SELECT CASE WHEN i%5=0 THEN NULL ELSE i%7 END x,i%11 y FROM range(1000) t(i)"));
	const string sql = "SELECT count(DISTINCT x),count(DISTINCT y) FROM conditional_inputs";
	vector<unique_ptr<PreparedStatement>> prepared;
	for (idx_t i = 0; i < 2; i++) {
		prepared.push_back(con.Prepare(sql));
		REQUIRE_FALSE(prepared.back()->HasError());
	}
	con.BeginTransaction();
	{
		shared_ptr<Binder> binder;
		auto plan = BindOptimizerQuery(con, sql, binder);
		Optimizer native(*binder, *con.context);
		SearchBudget budget(*con.context, 2000000);
		Memo memo;
		auto root = memo.InsertLogicalPlan(NativeRuleAdapter::NormalizeInput(native, std::move(plan), budget));
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		NativeRuleSearch rules(native, memo, budget, registry);
		REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEnvironment environment;
		environment.resources.memory_limit_bytes = 268435456;
		SearchEngine reference(memo, statistics, budget, provider, false);
		auto result = reference.Optimize(root, required, environment);
		REQUIRE(result.best);
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		shared_ptr<const CostContext> minimum;
		for (auto &cost : reference.GetOptimizationContext(result.best->context).cost_contexts) {
			if (cost->IsExecutable() && cost->cost.peak_memory_bytes <= environment.resources.memory_limit_bytes &&
			    (!minimum || cost->cost.total < minimum->cost.total)) {
				minimum = cost;
			}
		}
		REQUIRE(minimum);
		auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *minimum, provider, budget, *binder);
		auto &reference_owner =
		    *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared[0]->GetName()));
		reference_owner.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
		reference_owner.properties.always_require_rebind = false;
		shared_ptr<Binder> product_binder;
		auto product_plan = BindOptimizerQuery(con, sql, product_binder);
		CostBasedOptimizerOptions options;
		options.enable_pruning = pruning;
		if (!staged) {
			options.stages = vector<SearchStage> {{SearchStageId(0)}};
		}
		CostBasedOptimizer product(*product_binder, *con.context, options);
		auto physical = product.Optimize(std::move(product_plan));
		REQUIRE(product.GetInfo().outcome == SearchOutcome::COMPLETED);
		CAPTURE(product.GetInfo().selected_cost, minimum->cost.total);
		CHECK(product.GetInfo().selected_cost <= minimum->cost.total);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared[1]->GetName()));
		owner.physical_plan = std::move(physical);
		owner.properties.always_require_rebind = false;
	}
	con.Commit();
	for (auto &statement : prepared) {
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(statement->GetName()));
		optional_ptr<PhysicalOperator> root = owner.physical_plan->Root();
		idx_t calls = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			REQUIRE(&data.physical_plan->Root() == root.get());
			calls++;
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto actual = statement->Execute();
			REQUIRE_NO_FAIL(*actual);
			REQUIRE(actual->Collection().Count() == 1);
			CHECK(actual->GetTypes() == vector<LogicalType> {LogicalType::BIGINT, LogicalType::BIGINT});
			CHECK(actual->Collection().GetValue(0, 0) == Value::BIGINT(7));
			CHECK(actual->Collection().GetValue(1, 0) == Value::BIGINT(11));
		}
		config.get_result_collector = nullptr;
		CHECK(calls == 2);
	}
}

namespace {
string PrepareQ16Input(Connection &con) {
	REQUIRE_NO_FAIL(con.Query(R"SQL(SET threads=1; SET memory_limit='256MB';
CREATE TABLE part(p_partkey BIGINT NOT NULL, p_brand VARCHAR NOT NULL, p_type VARCHAR NOT NULL,
                  p_size INTEGER NOT NULL);

CREATE TABLE partsupp(ps_partkey BIGINT NOT NULL, ps_suppkey BIGINT NOT NULL);

CREATE TABLE supplier(s_suppkey BIGINT NOT NULL, s_comment VARCHAR NOT NULL);

INSERT INTO part VALUES
	(1, 'Brand#11', 'SMALL BRUSHED', 49),
	(2, 'Brand#11', 'SMALL BRUSHED', 49),
	(3, 'Brand#45', 'SMALL BRUSHED', 49),
	(4, 'Brand#22', 'MEDIUM POLISHED STEEL', 14),
	(5, 'Brand#22', 'LARGE BRUSHED', 3),
	(6, 'Brand#33', 'LARGE BRUSHED', 2);

INSERT INTO partsupp VALUES
	(1, 10), (1, 20), (2, 10), (2, 30),
	(3, 60), (4, 70), (5, 40), (5, 50), (6, 80);

INSERT INTO supplier VALUES
	(10, 'regular supplier'),
	(20, 'Customer service Complaints pending'),
	(30, 'regular supplier'),
	(40, 'regular supplier'),
	(50, 'regular supplier'),
	(60, 'regular supplier'),
	(70, 'regular supplier'),
	(80, 'regular supplier');)SQL"));
	return R"SQL(SELECT p_brand, p_type, p_size, count(DISTINCT ps_suppkey) AS supplier_cnt
FROM partsupp, part
WHERE p_partkey = ps_partkey
  AND p_brand <> 'Brand#45'
  AND p_type NOT LIKE 'MEDIUM POLISHED%'
  AND p_size IN (49, 14, 23, 45, 19, 3, 36, 9)
  AND ps_suppkey NOT IN (
      SELECT s_suppkey FROM supplier WHERE s_comment LIKE '%Customer%Complaints%')
GROUP BY p_brand, p_type, p_size
ORDER BY supplier_cnt DESC, p_brand, p_type, p_size;)SQL";
}

} // namespace

TEST_CASE("CBO repeated exploration retains distinct late fetch bindings without duplicating them",
          "[cbo][cbo_late_fetch]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE t AS SELECT i::INTEGER k, i::VARCHAR v FROM range(10000) t(i)"));
	con.context->RunFunctionInTransaction([&]() {
		auto check = [&](const string &suffix, idx_t expected, idx_t sources) {
			CAPTURE(suffix);
			shared_ptr<Binder> binder;
			auto logical = BindOptimizerQuery(con, "SELECT v,k FROM t " + suffix, binder);
			CostBasedOptimizerOptions options;
			options.stages =
			    vector<SearchStage> {{SearchStageId(0), vector<RuleId> {}}, {SearchStageId(1)}, {SearchStageId(2)}};
			CostBasedOptimizer optimizer(*binder, *con.context, options);
			auto inspect = [&](const Memo &memo, const SearchEngine &, const CostContext &best) {
				CHECK(best.IsExecutable());
				set<idx_t> roots;
				idx_t count = 0;
				for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
					GroupExpressionId id(i);
					if (!memo.IsLogicalExpression(id)) {
						continue;
					}
					auto source = memo.GetAuxiliarySource(id);
					if (source.IsValid()) {
						roots.insert(source.index);
						count++;
					}
				}
				CHECK(count == expected);
				CHECK(roots.size() == sources);
			};
			optimizer.OptimizePhysicalSelectionForTesting(std::move(logical), inspect);
			CHECK(optimizer.GetInfo().outcome == SearchOutcome::COMPLETED);
		};
		check("ORDER BY k DESC LIMIT 5 OFFSET 2", 1, 1);
		check("LIMIT 5 OFFSET 2", 2, 2);
		// The same TopN binds both the filter and the scan with a pushed predicate.
		check("WHERE k>100 ORDER BY k DESC LIMIT 5 OFFSET 2", 2, 1);
	});
}

TEST_CASE("CBO native candidate layouts and prices survive pruning across operator families",
          "[cbo][cbo_family_graph]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE family_a AS SELECT i::INTEGER k, i::VARCHAR v "
	                          "FROM range(10000) t(i); CREATE TABLE family_b AS SELECT * FROM family_a LIMIT 10"));
	using Op = CostOperation;
	enum class Strategy { DEFAULT, FULL, BOUNDED_EXPANSION };
	auto compare = [&](const string &sql, const vector<Op> &expected, JoinType join = JoinType::INVALID,
	                   Strategy strategy = Strategy::DEFAULT) {
		CAPTURE(sql);
		auto run = [&](bool pruning) {
			CAPTURE(pruning);
			con.BeginTransaction();
			shared_ptr<Binder> binder;
			auto logical = BindOptimizerQuery(con, sql, binder);
			CostBasedOptimizerOptions options;
			options.enable_pruning = pruning;
			if (strategy == Strategy::FULL) {
				options.stages = vector<SearchStage> {{SearchStageId(0), vector<RuleId> {}}, {SearchStageId(1)}};
			}
			CostBasedOptimizer optimizer(*binder, *con.context, options);
			CandidateCostGraph graph;
			set<Op> operations;
			set<JoinType> joins;
			auto inspect = [&](const Memo &memo, const SearchEngine &engine, const CostContext &winner) {
				graph = InspectCostGraph(memo, engine, winner);
				for (idx_t i = 0; i < engine.GetContextCount(); i++) {
					for (const auto &record : engine.GetOptimizationContext(OptimizationContextId(i)).cost_contexts) {
						if (!record->IsExecutable()) {
							continue;
						}
						operations.insert(record->input.operation);
						if (record->input.operation == Op::HASH_JOIN) {
							const auto &op = memo.GetOperatorSnapshot(record->expression).GetOperator();
							if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
								joins.insert(op.Cast<LogicalComparisonJoin>().join_type);
							}
						}
					}
				}
			};
			auto selection = optimizer.OptimizePhysicalSelectionForTesting(std::move(logical), inspect);
			const auto &info = optimizer.GetInfo();
			REQUIRE(!info.stages.empty());
			CHECK(info.optional_work <= options.optional_work_limit);
			CHECK(info.selected_cost <= info.incumbent_cost);
			if (strategy == Strategy::BOUNDED_EXPANSION) {
				REQUIRE(info.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
				bool repriced = false;
				for (const auto &stage : info.stages) {
					if (stage.outcome != SearchOutcome::STAGE_LIMIT_WITH_PLAN) {
						continue;
					}
					REQUIRE(stage.had_plan);
					CHECK(stage.optional_work > 0);
					CHECK(stage.optional_work <= 4096);
					CHECK(info.stages.back().best_cost < stage.best_cost);
					repriced = true;
				}
				REQUIRE(repriced);
			} else {
				REQUIRE(info.outcome == SearchOutcome::COMPLETED);
			}
			REQUIRE(info.stages.back().outcome == SearchOutcome::COMPLETED);
			for (auto op : expected) {
				CAPTURE(idx_t(op));
				REQUIRE(operations.count(op) == 1);
			}
			if (join != JoinType::INVALID) {
				CHECK(joins.count(join) == 1);
			}
			const auto &root = selection.root->layout ? *selection.root->children.at(0) : *selection.root;
			CHECK(root.source_cost_context == graph.winner.index);
			con.Commit();
			return graph;
		};
		auto reference = run(false);
		CheckCostGraph(run(true), reference);
	};
	compare("SELECT v, row_number() OVER (PARTITION BY v ORDER BY k) FROM family_a", {Op::WINDOW});
	compare("SELECT v,k FROM family_a TABLESAMPLE SYSTEM (50 PERCENT) REPEATABLE (42)", {Op::SAMPLE, Op::SAMPLE_SCAN});
	compare("WITH x AS MATERIALIZED (SELECT v,k FROM family_a) SELECT * FROM x UNION ALL SELECT * FROM x",
	        {Op::CTE, Op::UNION_ALL});
	for (auto strategy : {Strategy::FULL, Strategy::DEFAULT}) {
		compare("SELECT v,k FROM family_a ORDER BY k DESC LIMIT 5 OFFSET 2", {Op::SORT, Op::LIMIT, Op::TOP_N},
		        JoinType::INVALID, strategy);
	}
	for (auto strategy : {Strategy::FULL, Strategy::BOUNDED_EXPANSION}) {
		compare("SELECT k,count(*) FROM family_a GROUP BY k ORDER BY k LIMIT 3 OFFSET 1",
		        {Op::TOP_KEY_FILTER, Op::TOP_N}, JoinType::INVALID, strategy);
	}
	const string left = "SELECT v,k FROM family_a ";
	const string right = " SELECT v,k FROM family_b";
	compare(left + "UNION ALL" + right, {Op::UNION_ALL});
	compare(left + "INTERSECT ALL" + right, {Op::INTERSECT_ALL});
	compare(left + "EXCEPT ALL" + right, {Op::EXCEPT_ALL});
	// The binder adds DISTINCT over UNION ALL or a semi/anti join.
	compare(left + "UNION" + right, {Op::UNION_ALL, Op::HASH_AGGREGATE});
	compare(left + "INTERSECT" + right, {Op::HASH_JOIN, Op::HASH_AGGREGATE}, JoinType::SEMI);
	compare(left + "EXCEPT" + right, {Op::HASH_JOIN, Op::HASH_AGGREGATE}, JoinType::ANTI);
}

TEST_CASE("Q16 compares the product candidate and cost graphs across budgets and pruning",
          "[cbo][cbo_q16_cost_graph][cbo_exploration_closure]") {
	DuckDB db(nullptr);
	Connection con(db);
	const auto sql = PrepareQ16Input(con);
	auto run = [&](bool pruning, idx_t limit) {
		CAPTURE(pruning, limit);
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto plan = BindOptimizerQuery(con, sql, binder);
		CostBasedOptimizerOptions options;
		options.enable_pruning = pruning;
		options.optional_work_limit = limit;
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		CandidateCostGraph graph;
		auto inspect = [&](const Memo &memo, const SearchEngine &engine, const CostContext &winner) {
			graph = InspectCostGraph(memo, engine, winner);
		};
		auto selection = optimizer.OptimizePhysicalSelectionForTesting(std::move(plan), inspect);
		const auto &info = optimizer.GetInfo();
		REQUIRE(info.outcome == SearchOutcome::COMPLETED);
		REQUIRE(info.optional_work < limit);
		REQUIRE(info.contexts == graph.contexts.size());
		REQUIRE(info.join_candidates > 0);
		REQUIRE(info.aggregate_candidates > 0);
		REQUIRE(graph.records.size() > graph.contexts.size());
		const auto &root = selection.root->layout ? *selection.root->children.at(0) : *selection.root;
		REQUIRE(root.source_cost_context == graph.winner.index);
		REQUIRE(selection.root->selected_cost == info.selected_cost);
		con.Commit();
		return graph;
	};
	const auto original = CostBasedOptimizerOptions().optional_work_limit;
	REQUIRE(original == 300000);
	const auto reference = run(false, 2000000);
	for (auto pruning : {false, true}) {
		CAPTURE(pruning);
		const auto actual = run(pruning, original);
		CheckCostGraph(actual, reference);
	}
}

TEST_CASE("Q16 product search completes within its original work budget and replays its fixed root",
          "[cbo][cbo_filter_search_progress]") {
	const auto pruning = GENERATE(false, true);
	CAPTURE(pruning);
	DuckDB db(nullptr);
	Connection con(db);
	const auto sql = PrepareQ16Input(con);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	{
		shared_ptr<Binder> binder;
		auto plan = BindOptimizerQuery(con, sql, binder);
		CostBasedOptimizerOptions options;
		options.enable_pruning = pruning;
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(plan));
		CHECK(optimizer.GetInfo().outcome == SearchOutcome::COMPLETED);
		CHECK(optimizer.GetInfo().optional_work < options.optional_work_limit);
		CHECK(optimizer.GetInfo().selected_cost <= optimizer.GetInfo().incumbent_cost);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = std::move(physical);
		owner.properties.always_require_rebind = false;
	}
	con.Commit();
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	optional_ptr<PhysicalOperator> root = owner.physical_plan->Root();
	idx_t calls = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == root.get());
		calls++;
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(actual->GetTypes() == vector<LogicalType> {LogicalType::VARCHAR, LogicalType::VARCHAR,
		                                                   LogicalType::INTEGER, LogicalType::BIGINT});
		REQUIRE(actual->Collection().Count() == 2);
		CHECK(actual->Collection().GetValue(0, 0) == Value("Brand#11"));
		CHECK(actual->Collection().GetValue(1, 0) == Value("SMALL BRUSHED"));
		CHECK(actual->Collection().GetValue(2, 0) == Value::INTEGER(49));
		CHECK(actual->Collection().GetValue(3, 0) == Value::BIGINT(2));
		CHECK(actual->Collection().GetValue(0, 1) == Value("Brand#22"));
		CHECK(actual->Collection().GetValue(1, 1) == Value("LARGE BRUSHED"));
		CHECK(actual->Collection().GetValue(2, 1) == Value::INTEGER(3));
		CHECK(actual->Collection().GetValue(3, 1) == Value::BIGINT(2));
	}
	config.get_result_collector = nullptr;
	CHECK(calls == 2);
}
