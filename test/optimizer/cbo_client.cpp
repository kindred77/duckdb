#include "cbo_plan_fixture.hpp"
#include <algorithm>
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/optimizer/cbo/operators/native_implementation.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/planning_observation.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/optimizer/cbo/optimizer/cost_based_optimizer.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_adapter.hpp"
#include "duckdb/optimizer/cbo/xforms/native_candidate_plan.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/planner/operator/logical_distinct.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/execution/column_binding_resolver.hpp"
#include "duckdb/planner/logical_plan_verifier.hpp"
#include "duckdb/function/scalar/string_functions.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/main/result_format.hpp"
#include "duckdb/storage/buffer_manager.hpp"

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

vector<PhysicalOperatorType> ClientPhysicalSequence(const PhysicalOperator &root) {
	vector<PhysicalOperatorType> result;
	vector<reference<const PhysicalOperator>> pending {root};
	while (!pending.empty()) {
		auto &op = pending.back().get();
		pending.pop_back();
		result.push_back(op.type);
		for (auto &child : op.children) {
			pending.emplace_back(child.get());
		}
	}
	return result;
}

idx_t ClientPhysicalCount(const PhysicalOperator &op, PhysicalOperatorType type) {
	idx_t count = op.type == type;
	for (auto &child : op.children) {
		count += ClientPhysicalCount(child, type);
	}
	return count;
}

void RegisterClientLowerProbe(Connection &con, idx_t &scanned, optional_ptr<idx_t> peak = nullptr) {
	auto function = LowerFun::GetFunction();
	auto convert = function.GetFunctionCallback();
	function.SetName("cc_cse_lower");
	function.SetStatisticsCallback(nullptr);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	function.SetFunctionCallback(
	    [&scanned, &buffers, convert, peak](DataChunk &args, ExpressionState &state, Vector &result) mutable {
		    scanned += args.size();
		    convert(args, state, result);
		    if (peak) {
			    *peak = MaxValue(*peak, buffers.GetUsedMemory());
		    }
	    });
	CreateScalarFunctionInfo info(std::move(function));
	con.context->RegisterFunction(info);
}
} // namespace

TEST_CASE("CBO admits literal VALUES rows through native planning", "[cbo][cbo_client][cbo_literal_values]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	const string literal_rows = "SELECT i,s FROM "
	                            "(VALUES (9, 'long string payload'), (4, NULL), (9, 'long string payload')) v(i,s)";
	con.context->RunFunctionInTransaction([&]() {
		for (const auto &entry : vector<pair<string, bool>> {
		         {"SELECT * FROM (VALUES (7, 'text', NULL)) AS v(i, s, n)", true},
		         {"SELECT * FROM (VALUES (7), (8)) AS v(i)", true},
		         {literal_rows, true},
		         {"SELECT * FROM (VALUES ((SELECT min(i) FROM range(2) r(i)))) AS v(i)", true}}) {
			CAPTURE(entry.first);
			Parser parser(*con.context);
			parser.ParseQuery(entry.first);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			CHECK(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan) == entry.second);
		}
	});
	REQUIRE_NO_FAIL(con.Query("SET debug_cbo_budget=0"));
	idx_t expression_scans = 0;
	idx_t projections = 0;
	idx_t dummy_scans = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		projections = ClientPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::PROJECTION);
		dummy_scans = ClientPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::DUMMY_SCAN);
		expression_scans = ClientPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::EXPRESSION_SCAN);
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	REQUIRE_NO_FAIL(con.Query("PREPARE cc_literal_values AS "
	                          "SELECT s AS label,n AS absent,i AS number FROM (VALUES (7, 'text', NULL)) v(i,s,n)"));
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto result = con.Query("EXECUTE cc_literal_values");
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->ColumnName(0) == "label");
		CHECK(result->ColumnName(1) == "absent");
		CHECK(result->ColumnName(2) == "number");
		CHECK(result->Collection().GetValue(0, 0) == Value("text"));
		CHECK(result->Collection().GetValue(1, 0).IsNull());
		CHECK(result->Collection().GetValue(2, 0) == Value::INTEGER(7));
		CHECK(projections > 0);
		CHECK(dummy_scans == 1);
	}
	REQUIRE_NO_FAIL(con.Query("PREPARE cc_literal_rows AS " + literal_rows));
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto result = con.Query("EXECUTE cc_literal_rows");
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 3);
		CHECK(result->Collection().GetValue(0, 0) == Value::INTEGER(9));
		CHECK(result->Collection().GetValue(0, 1) == Value::INTEGER(4));
		CHECK(result->Collection().GetValue(0, 2) == Value::INTEGER(9));
		CHECK(result->Collection().GetValue(1, 0) == Value("long string payload"));
		CHECK(result->Collection().GetValue(1, 1).IsNull());
		CHECK(result->Collection().GetValue(1, 2) == Value("long string payload"));
		CHECK(expression_scans == 1);
	}
	string values = "(0)";
	for (idx_t i = 1; i <= STANDARD_VECTOR_SIZE; i++) {
		values += ",(" + to_string(i) + ")";
	}
	auto batch_result = con.Query("SELECT * FROM (VALUES " + values + ") v(i)");
	REQUIRE_NO_FAIL(*batch_result);
	REQUIRE(batch_result->Collection().Count() == STANDARD_VECTOR_SIZE + 1);
	CHECK(batch_result->Collection().GetValue(0, STANDARD_VECTOR_SIZE - 1) == Value::INTEGER(STANDARD_VECTOR_SIZE - 1));
	CHECK(batch_result->Collection().GetValue(0, STANDARD_VECTOR_SIZE) == Value::INTEGER(STANDARD_VECTOR_SIZE));
	CHECK(expression_scans == 1);
}

TEST_CASE("CBO runs dynamic VALUES expressions at execution time", "[cbo][cbo_client][cbo_dynamic_values]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE cc_values_seq START 10"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	REQUIRE_NO_FAIL(con.Query("SET debug_cbo_budget=0"));
	const string sql = "SELECT label,n FROM (VALUES (nextval('cc_values_seq'), 'first'), (NULL, 'middle'), "
	                   "(nextval('cc_values_seq'), 'last')) v(n,label)";
	con.context->RunFunctionInTransaction([&]() {
		Parser parser(*con.context);
		parser.ParseQuery("PREPARE cc_dynamic_values AS " + sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CHECK(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
	});
	idx_t expression_scans = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		if (data.statement_type == StatementType::EXECUTE_STATEMENT) {
			CHECK(data.reused_statement);
			expression_scans = ClientPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::EXPRESSION_SCAN);
		}
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	REQUIRE_NO_FAIL(con.Query("PREPARE cc_dynamic_values AS " + sql));
	for (int64_t start : {10, 12}) {
		auto result = con.Query("EXECUTE cc_dynamic_values");
		REQUIRE_NO_FAIL(*result);
		REQUIRE(expression_scans == 1);
		REQUIRE(result->Collection().Count() == 3);
		CHECK(result->Collection().GetValue(0, 0) == Value("first"));
		CHECK(result->Collection().GetValue(0, 1) == Value("middle"));
		CHECK(result->Collection().GetValue(0, 2) == Value("last"));
		CHECK(result->Collection().GetValue(1, 0) == Value::BIGINT(start));
		CHECK(result->Collection().GetValue(1, 1).IsNull());
		CHECK(result->Collection().GetValue(1, 2) == Value::BIGINT(start + 1));
	}
	string rows = "(nextval('cc_values_seq'))";
	for (idx_t i = 1; i < STANDARD_VECTOR_SIZE; i++) {
		rows += ",(NULL)";
	}
	rows += ",(nextval('cc_values_seq'))";
	REQUIRE_NO_FAIL(con.Query("PREPARE cc_dynamic_batch AS SELECT * FROM (VALUES " + rows + ") v(i)"));
	auto batch = con.Query("EXECUTE cc_dynamic_batch");
	REQUIRE_NO_FAIL(*batch);
	REQUIRE(expression_scans == 1);
	REQUIRE(batch->Collection().Count() == STANDARD_VECTOR_SIZE + 1);
	CHECK(batch->Collection().GetValue(0, 0) == Value::BIGINT(14));
	CHECK(batch->Collection().GetValue(0, STANDARD_VECTOR_SIZE - 1).IsNull());
	CHECK(batch->Collection().GetValue(0, STANDARD_VECTOR_SIZE) == Value::BIGINT(15));

	REQUIRE_NO_FAIL(con.Query("PREPARE cc_values_error AS SELECT * FROM "
	                          "(VALUES (1 + 2), (CAST('invalid' || nextval('cc_values_seq') AS INTEGER))) v(i)"));
	auto error = con.Query("EXECUTE cc_values_error");
	REQUIRE(error->HasError());
	CHECK(error->GetError().find("Could not convert string 'invalid16'") != string::npos);
	auto recovered = con.Query("EXECUTE cc_dynamic_values");
	REQUIRE_NO_FAIL(*recovered);
	REQUIRE(recovered->Collection().Count() == 3);
	CHECK(recovered->Collection().GetValue(1, 0) == Value::BIGINT(17));
	CHECK(recovered->Collection().GetValue(1, 2) == Value::BIGINT(18));
}

TEST_CASE("CBO VALUES expands every row of its selected input", "[cbo][cbo_client][cbo_values_input]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET debug_cbo_budget=0"));
	REQUIRE_NO_FAIL(con.Query("PREPARE cc_values_subquery AS "
	                          "SELECT i FROM (VALUES ((SELECT min(i) FROM range(2) r(i))), (42)) v(i)"));
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		CHECK(data.reused_statement);
		CHECK(ClientPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::EXPRESSION_SCAN) == 1);
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto subquery = con.Query("EXECUTE cc_values_subquery");
		REQUIRE_NO_FAIL(*subquery);
		REQUIRE(subquery->Collection().Count() == 2);
		CHECK(subquery->Collection().GetValue(0, 0) == Value::BIGINT(0));
		CHECK(subquery->Collection().GetValue(0, 1) == Value::BIGINT(42));
	}
	config.get_result_collector = nullptr;
	REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE cc_unreferenced_values_seq START 10"));
	auto unreachable_subquery = con.Query("SELECT * FROM (VALUES (CASE WHEN false THEN (SELECT "
	                                      "nextval('cc_unreferenced_values_seq')) ELSE 42 END)) v(i)");
	REQUIRE_NO_FAIL(*unreachable_subquery);
	REQUIRE(unreachable_subquery->Collection().Count() == 1);
	CHECK(unreachable_subquery->Collection().GetValue(0, 0) == Value::BIGINT(42));
	auto next_after = con.Query("SELECT nextval('cc_unreferenced_values_seq')");
	REQUIRE_NO_FAIL(*next_after);
	CHECK(next_after->Collection().GetValue(0, 0) == Value::BIGINT(10));
	for (idx_t input_rows : {idx_t(0), idx_t(3), idx_t(STANDARD_VECTOR_SIZE + 3)}) {
		for (bool references_input : {true, false}) {
			CAPTURE(input_rows, references_input);
			auto make_values = [&]() -> unique_ptr<LogicalOperator> {
				unique_ptr<LogicalOperator> result;
				con.context->RunFunctionInTransaction([&]() {
					Parser parser(*con.context);
					parser.ParseQuery("SELECT i FROM range(" + to_string(input_rows) + ") r(i)");
					Planner planner(*con.context);
					planner.CreatePlan(std::move(parser.statements[0]));
					auto binding = planner.plan->GetColumnBindings()[0];
					vector<vector<unique_ptr<Expression>>> rows(2);
					if (references_input) {
						rows[0].push_back(make_uniq<BoundColumnRefExpression>(LogicalType::BIGINT, binding));
					} else {
						rows[0].push_back(make_uniq<BoundConstantExpression>(Value::BIGINT(-2)));
					}
					rows[1].push_back(make_uniq<BoundConstantExpression>(Value::BIGINT(-1)));
					auto values =
					    make_uniq<LogicalExpressionGet>(planner.binder->GenerateTableIndex(),
					                                    vector<LogicalType> {LogicalType::BIGINT}, std::move(rows));
					values->AddChild(std::move(planner.plan));
					values->ResolveOperatorTypes();
					result = std::move(values);
				});
				return result;
			};
			auto plan = make_values();
			con.context->RunFunctionInTransaction(
			    [&]() { CHECK(CostBasedOptimizer::ShouldOptimize(*con.context, *plan)); });
			idx_t scans = 0;
			idx_t estimate = 0;
			config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
				auto &root = data.physical_plan->Root();
				scans = ClientPhysicalCount(root, PhysicalOperatorType::EXPRESSION_SCAN);
				estimate = root.estimated_cardinality;
				return PhysicalResultCollector::GetResultCollector(context, data);
			};
			auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
			config.get_result_collector = nullptr;
			REQUIRE_NO_FAIL(*result);
			CHECK(scans == 1);
			CHECK(estimate == 2 * input_rows);
			REQUIRE(result->Collection().Count() == 2 * input_rows);
			vector<idx_t> counts(input_rows, 0);
			idx_t constants = 0;
			for (idx_t row = 0; row < result->Collection().Count(); row++) {
				auto value = result->Collection().GetValue(0, row).GetValue<int64_t>();
				if (value == -1) {
					constants++;
				} else if (references_input) {
					REQUIRE(value >= 0);
					REQUIRE(idx_t(value) < input_rows);
					counts[idx_t(value)]++;
				} else {
					CHECK(value == -2);
				}
			}
			CHECK(constants == input_rows);
			if (references_input) {
				CHECK(counts == vector<idx_t>(input_rows, 1));
			}
		}
	}
}

TEST_CASE("Empty DISTINCT filters do not allocate local hash tables", "[cbo][cbo_client][cbo_empty_distinct_sink]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET memory_limit='8MiB'"));
	auto observed = PlanningObservation::Register(*con.context);
	for (auto &mode : vector<pair<string, PlanningPath>> {
	         // Exercise the ungrouped sink before the native optimizer splits DISTINCT inputs.
	         {"SET debug_enable_cbo=false; SET disabled_optimizers='distinct_aggregate_rewrite'", PlanningPath::NATIVE},
	         {"RESET disabled_optimizers; SET debug_enable_cbo=true; SET debug_cbo_budget=0", PlanningPath::CBO},
	         {"RESET debug_cbo_budget", PlanningPath::CBO}}) {
		CAPTURE(mode.first);
		REQUIRE_NO_FAIL(con.Query(mode.first));
		auto result = con.Query("SELECT count(DISTINCT i) FILTER (WHERE i%2<0), "
		                        "sum(DISTINCT i+1) FILTER (WHERE i%2<0), "
		                        "count(DISTINCT i+2) FILTER (WHERE i%2<0), "
		                        "count(DISTINCT i+3) FILTER (WHERE i%2<0), "
		                        "count(DISTINCT i) FILTER (WHERE i>=2048) FROM range(4096)t(i)");
		REQUIRE_NO_FAIL(*result);
		CHECK(observed->path == mode.second);
		REQUIRE(result->Collection().Count() == 1);
		auto &row = result->Collection();
		CHECK(row.GetValue(0, 0) == Value::BIGINT(0));
		CHECK(row.GetValue(1, 0).IsNull());
		CHECK(row.GetValue(2, 0) == Value::BIGINT(0));
		CHECK(row.GetValue(3, 0) == Value::BIGINT(0));
		CHECK(row.GetValue(4, 0) == Value::BIGINT(2048));
	}
}

TEST_CASE("CBO executes the prepared grouping key expressions", "[cbo][cbo_client][cbo_prepared_group_keys]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE input_keys AS SELECT i g FROM range(129)t(i)"));
	auto observed = PlanningObservation::Register(*con.context);
	for (auto disabled : {"", "duplicate_groups", "statistics_propagation"}) {
		CAPTURE(disabled);
		REQUIRE_NO_FAIL(con.Query(string("SET disabled_optimizers='") + disabled + "'"));
		for (auto setting : {"SET debug_enable_cbo=false", "SET debug_enable_cbo=true; SET debug_cbo_budget=0",
		                     "RESET debug_cbo_budget"}) {
			CAPTURE(setting);
			REQUIRE_NO_FAIL(con.Query(setting));
			auto result = con.Query("SELECT g FROM input_keys GROUP BY g,abs(g)::TINYINT");
			CHECK(observed->path ==
			      (string(setting) == "SET debug_enable_cbo=false" ? PlanningPath::NATIVE : PlanningPath::CBO));
			REQUIRE(result->HasError());
			CHECK(result->GetErrorType() == ExceptionType::CONVERSION);
			CHECK((result->GetError().find("when casting from source column g") != string::npos) ==
			      (string(disabled) != "statistics_propagation"));
		}
	}
}

TEST_CASE("CBO filters join inputs before evaluating throwing keys", "[cbo][cbo_client][cbo_join_key_errors]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE bad AS SELECT if(i=1,'bad',i::VARCHAR) v FROM range(3)t(i);"
	                          "CREATE TABLE num AS SELECT if(i=1,127,i)::TINYINT v FROM range(3)t(i);"
	                          "CREATE TABLE digits AS SELECT i FROM range(10)t(i)"));
	auto observed = PlanningObservation::Register(*con.context);
	for (auto &mode :
	     vector<pair<string, PlanningPath>> {{"SET debug_enable_cbo=false", PlanningPath::NATIVE},
	                                         {"SET debug_enable_cbo=true; SET debug_cbo_budget=0", PlanningPath::CBO},
	                                         {"SET debug_cbo_budget=4096", PlanningPath::CBO},
	                                         {"RESET debug_cbo_budget", PlanningPath::CBO}}) {
		CAPTURE(mode.first);
		REQUIRE_NO_FAIL(con.Query(mode.first));
		auto check = [&](const string &sql, ExceptionType error) {
			CAPTURE(sql);
			auto result = con.Query(sql);
			CHECK(observed->path == mode.second);
			if (error == ExceptionType::INVALID) {
				CHECK_FALSE(result->HasError());
				if (!result->HasError()) {
					CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(2));
				}
			} else {
				CHECK(result->HasError());
				if (result->HasError()) {
					CHECK(result->GetErrorType() == error);
				}
			}
		};
		const string cast = "SELECT count(*) FROM bad JOIN digits ON v::BIGINT=i";
		const string add = "SELECT count(*) FROM num JOIN digits ON (v+1::TINYINT)::BIGINT=i";
		check(cast, ExceptionType::CONVERSION);
		check(add, ExceptionType::OUT_OF_RANGE);
		check(cast + " WHERE v<>'bad'", ExceptionType::INVALID);
		check(cast + " AND v::INTEGER=i WHERE v<>'bad'", ExceptionType::INVALID);
		check("SELECT count(*) FROM digits JOIN bad ON i=v::BIGINT WHERE v<>'bad'", ExceptionType::INVALID);
		check(add + " WHERE v<127", ExceptionType::INVALID);
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='filter_pushdown,join_order'"));
		check(cast + " WHERE v<>'bad'", ExceptionType::CONVERSION);
		REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));
	}
}

TEST_CASE("CBO preserves evaluation of discarded grouping keys", "[cbo][cbo_client][cbo_group_key_errors]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE keys_to_group AS SELECT i g FROM range(130)t(i)"));
	auto observed = PlanningObservation::Register(*con.context);
	for (auto &mode : vector<pair<string, PlanningPath>> {
	         {"SET debug_enable_cbo=false", PlanningPath::NATIVE},
	         {"SET debug_enable_cbo=true; SET debug_cbo_budget=0", PlanningPath::CBO},
	         {"SET debug_enable_cbo=true; RESET debug_cbo_budget", PlanningPath::CBO}}) {
		CAPTURE(mode.first);
		REQUIRE_NO_FAIL(con.Query(mode.first));
		const string grouped = "SELECT g FROM keys_to_group GROUP BY g, g::TINYINT";
		for (auto &sql :
		     vector<string> {grouped, grouped + " HAVING count(*)>1", "SELECT count(*) FROM (" + grouped + ") q"}) {
			CAPTURE(sql);
			auto result = con.Query(sql);
			CHECK(observed->path == mode.second);
			CHECK(result->HasError());
			if (result->HasError()) {
				CHECK(result->GetErrorType() == ExceptionType::CONVERSION);
			}
		}
		for (auto &sql :
		     vector<string> {grouped + " HAVING g<4", "SELECT g FROM (" + grouped + ") q WHERE g<4",
		                     "SELECT * FROM (SELECT g,g::TINYINT v FROM keys_to_group) q WHERE g<4",
		                     "SELECT * FROM (SELECT g,max(g)::TINYINT v FROM keys_to_group GROUP BY g) q WHERE g<4"}) {
			CAPTURE(sql);
			auto filtered = con.Query(sql);
			REQUIRE_NO_FAIL(*filtered);
			CHECK(observed->path == mode.second);
			CHECK(filtered->Collection().Count() == 4);
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='filter_pushdown'"));
			auto unfiltered = con.Query(sql);
			REQUIRE(unfiltered->HasError());
			CHECK(unfiltered->GetErrorType() == ExceptionType::CONVERSION);
			CHECK(observed->path == mode.second);
			REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));
		}
		auto safe =
		    con.Query("SELECT count(*) FROM (SELECT g FROM keys_to_group GROUP BY g, try_cast(g AS TINYINT)) q");
		REQUIRE_NO_FAIL(*safe);
		CHECK(observed->path == mode.second);
		CHECK(safe->Collection().GetValue(0, 0) == Value::BIGINT(130));
	}
}

TEST_CASE("CBO does not evaluate unused throwing outputs before exploration", "[cbo][cbo_client][cbo_unused_errors]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto observed = PlanningObservation::Register(*con.context);
	for (auto &mode : vector<pair<string, PlanningPath>> {
	         {"SET debug_enable_cbo=false", PlanningPath::NATIVE},
	         {"SET debug_enable_cbo=true; SET debug_cbo_budget=0", PlanningPath::CBO},
	         {"SET debug_enable_cbo=true; RESET debug_cbo_budget", PlanningPath::CBO}}) {
		CAPTURE(mode.first);
		REQUIRE_NO_FAIL(con.Query(mode.first));
		const auto path = mode.second;
		for (bool disabled : {false, true}) {
			REQUIRE_NO_FAIL(
			    con.Query(disabled ? "SET disabled_optimizers='unused_columns'" : "RESET disabled_optimizers"));
			for (const auto &entry :
			     vector<pair<string, int64_t>> {{"SELECT i::TINYINT FROM range(300) t(i)", 300},
			                                    {"SELECT sum(i::TINYINT) FROM range(300) t(i)", 1},
			                                    {"SELECT i%2 g, sum(i::TINYINT) FROM range(300) t(i) GROUP BY g", 2},
			                                    {"SELECT sum(i::TINYINT) OVER () FROM range(300) t(i)", 300}}) {
				CAPTURE(disabled, entry.first);
				auto result = con.Query("SELECT count(*) FROM (" + entry.first + ") q");
				CHECK(observed->path == path);
				if (disabled) {
					REQUIRE(result->HasError());
					CHECK(result->GetErrorType() == ExceptionType::CONVERSION);
				} else {
					REQUIRE_NO_FAIL(*result);
					CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(entry.second));
				}
			}
			auto used = con.Query("SELECT sum(i::TINYINT) FROM range(300) t(i)");
			REQUIRE(used->HasError());
			CHECK(used->GetErrorType() == ExceptionType::CONVERSION);
			CHECK(observed->path == path);
		}
	}
}

TEST_CASE("Unused volatile outputs preserve the client random stream", "[cbo][cbo_client][cbo_unused_volatile]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto observed = PlanningObservation::Register(*con.context);
	auto after = [&](const string &sql, PlanningPath path) {
		REQUIRE_NO_FAIL(con.Query("SELECT setseed(0.25)"));
		REQUIRE_NO_FAIL(con.Query(sql));
		REQUIRE(observed->path == path);
		auto next = con.Query("SELECT random()");
		REQUIRE_NO_FAIL(*next);
		return next->Collection().GetValue(0, 0);
	};
	for (const bool disabled : {false, true}) {
		REQUIRE_NO_FAIL(con.Query(disabled ? "SET disabled_optimizers='unused_columns'" : "RESET disabled_optimizers"));
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		const auto initial = after("SELECT 1", PlanningPath::NATIVE);
		for (const string expr : {"random()", "sum(random())", "i+random()", "sum(random()) OVER ()"}) {
			CAPTURE(disabled, expr);
			const string sql = "SELECT count(*) FROM (SELECT " + expr + " FROM range(13) t(i)) q";
			REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
			const auto expected = after(sql, PlanningPath::NATIVE);
			CHECK((initial == expected) == (!disabled && expr != "sum(random()) OVER ()"));
			REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
			for (auto setting : {"SET debug_cbo_budget=0", "RESET debug_cbo_budget"}) {
				CAPTURE(setting);
				REQUIRE_NO_FAIL(con.Query(setting));
				CHECK(after(sql, PlanningPath::CBO) == expected);
			}
		}
	}
}

TEST_CASE("Unused aggregate states cannot change floating HAVING membership",
          "[cbo][cbo_client][cbo_unused_aggregate_state]") {
	const auto rows = GENERATE(127, 128);
	const bool disabled = GENERATE(false, true);
	const bool first = GENERATE(false, true);
	CAPTURE(rows, disabled, first);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE measures AS SELECT 0::INTEGER g FROM range(" + to_string(rows) + ")"));
	if (disabled) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='unused_columns'"));
	}
	auto observed = PlanningObservation::Register(*con.context);
	const string outputs = first ? "count(*),sum(0.1::DOUBLE)" : "sum(0.1::DOUBLE),count(*)";
	for (const bool lower : {false, true}) {
		const string sql = "SELECT count(*) FROM (SELECT g," + outputs +
		                   " FROM measures GROUP BY g HAVING sum(0.1::DOUBLE)" + (lower ? "<" : ">=") +
		                   "12.8::DOUBLE) t";
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		auto native = con.Query(sql);
		REQUIRE_NO_FAIL(*native);
		REQUIRE(observed->path == PlanningPath::NATIVE);
		const auto expected = native->Collection().GetValue(0, 0);
		CHECK(expected == Value::BIGINT(lower != (disabled && rows == 128)));
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
		for (auto setting : {"RESET debug_cbo_budget", "SET debug_cbo_budget=0"}) {
			CAPTURE(lower, setting);
			REQUIRE_NO_FAIL(con.Query(setting));
			auto result = con.Query(sql);
			REQUIRE_NO_FAIL(*result);
			REQUIRE(observed->path == PlanningPath::CBO);
			REQUIRE(result->Collection().Count() == 1);
			CHECK(result->Collection().GetValue(0, 0) == expected);
		}
	}
}

static void
CheckFloatingGroup(Connection &con, const PlanningObservation &observed, const string &sql, idx_t max_rows = 1,
                   std::initializer_list<const char *> budgets = {"RESET debug_cbo_budget", "SET debug_cbo_budget=0"}) {
	CAPTURE(sql);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	auto native = con.Query(sql);
	REQUIRE_NO_FAIL(*native);
	REQUIRE(native->Collection().Count() <= max_rows);
	REQUIRE(observed.path == PlanningPath::NATIVE);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	for (auto setting : budgets) {
		CAPTURE(setting);
		REQUIRE_NO_FAIL(con.Query(setting));
		auto result = con.Query(sql);
		REQUIRE_NO_FAIL(*result);
		REQUIRE(observed.path == PlanningPath::CBO);
		REQUIRE(result->GetTypes() == native->GetTypes());
		REQUIRE(result->Collection().Count() == native->Collection().Count());
		for (idx_t row = 0; row < native->Collection().Count(); row++) {
			for (idx_t col = 0; col < native->ColumnCount(); col++) {
				auto expected = native->Collection().GetValue(col, row);
				auto actual = result->Collection().GetValue(col, row);
				REQUIRE(actual.IsNull() == expected.IsNull());
				if (!expected.IsNull()) {
					CHECK(actual == expected);
				}
			}
		}
	}
}

TEST_CASE("Sharing a filter operand preserves floating group updates", "[cbo][cbo_client][cbo_shared_filter_update]") {
	const auto disabled = GENERATE("", "common_subexpressions", "statistics_propagation");
	const auto budget = GENERATE("SET debug_cbo_budget=0", "SET debug_cbo_budget=8", "SET debug_cbo_budget=4096",
	                             "RESET debug_cbo_budget");
	CAPTURE(disabled, budget);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE m AS SELECT i,0::INTEGER g FROM range(256) t(i);"
	                          "CREATE TABLE d AS SELECT i,i%2 j FROM range(512) t(i)"));
	REQUIRE_NO_FAIL(con.Query(string("SET disabled_optimizers='") + disabled + "'"));
	auto observed = PlanningObservation::Register(*con.context);
	for (string suffix : {"", " HAVING s>25.6::DOUBLE", " HAVING s<=25.6::DOUBLE"}) {
		CheckFloatingGroup(con, *observed,
		                   "SELECT g,sum(CASE WHEN g=0 THEN 0.1::DOUBLE ELSE 1 END) s,"
		                   "count(CASE WHEN j>=0 THEN 1 END) FILTER (WHERE j>=0) FROM m JOIN d USING(i) GROUP BY g" +
		                       suffix,
		                   1, {budget});
	}
	for (string predicate : {"j>=0", "j>=0 AND j<2", "(j>=0 AND j<2) OR j=0", "(j>=0 AND j<2) OR j<3"}) {
		for (string extra : {"", ",min(j>=0) FILTER (WHERE j=1)"}) {
			const string sql = "SELECT g,sum(CASE WHEN g=0 THEN 0.1::DOUBLE ELSE 1 END) s,count(*) FILTER (WHERE " +
			                   predicate + ")" + extra + " FROM m JOIN d USING(i) GROUP BY g";
			for (string suffix : {"", " HAVING s>25.6::DOUBLE", " HAVING s<=25.6::DOUBLE"}) {
				CheckFloatingGroup(con, *observed, sql + suffix, 1, {budget});
			}
		}
	}
}

TEST_CASE("Shared grouping operands preserve ordered aggregate updates", "[cbo][cbo_client][cbo_shared_order_update]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE t AS SELECT i,(i%2)::INTEGER j,0::INTEGER g,"
	                          "CASE WHEN i=0 THEN 1e16::DOUBLE ELSE 1::DOUBLE END v FROM range(128) t(i)"));
	const auto disabled = GENERATE("", "expression_rewriter");
	CAPTURE(disabled);
	REQUIRE_NO_FAIL(con.Query(string("SET disabled_optimizers='") + disabled + "'"));
	auto observed = PlanningObservation::Register(*con.context);
	auto check = [&](const string &key, const string &ordered) {
		const auto sql = "SELECT g,(" + key + ") k,sum(0.1::DOUBLE) s,count(*) FILTER (WHERE j>=0 AND j<2)," + ordered +
		                 " FROM t GROUP BY g,(" + key + ")";
		for (string having : {"", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"}) {
			CheckFloatingGroup(con, *observed, sql + having + " ORDER BY g,k");
		}
	};
	check("j>=0 AND j<2 AND i>=0", "sum(v ORDER BY j>=0)");
	check("j>=0 AND j<2", "list(i ORDER BY j>=0)");
	check("(j>=0 AND j<2) OR j>2", "list(i ORDER BY j>=0)");
	check("(i>=0 AND j>=0) OR (j<2 AND i<0)", "sum(v ORDER BY i>=0),list(i ORDER BY j>=0,i DESC)");
}

TEST_CASE("Grouping branches share only their own aggregate inputs", "[cbo][cbo_client][cbo_group_filter_sharing]") {
	const auto disabled = GENERATE("", "common_subexpressions", "reorder_filter");
	CAPTURE(disabled);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE t AS SELECT i,(i%2)::INTEGER j,0::INTEGER h,"
	                          "0::INTEGER g,0.125::DOUBLE v FROM range(128) t(i)"));
	REQUIRE_NO_FAIL(con.Query(string("SET disabled_optimizers='") + disabled + "'"));
	auto observed = PlanningObservation::Register(*con.context);
	auto check = [&](const string &other, const string &key) {
		const auto sql = "SELECT grouping(g,h),sum(0.1::DOUBLE) s," + other + " FROM t GROUP BY GROUPING SETS ((g,(" +
		                 key + ")),(h))";
		for (string having : {"", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"}) {
			CheckFloatingGroup(con, *observed, sql + having + " ORDER BY ALL", 2,
			                   {"SET debug_cbo_budget=0", "SET debug_cbo_budget=8", "SET debug_cbo_budget=4096",
			                    "RESET debug_cbo_budget"});
		}
	};
	check("count(*) FILTER (WHERE j>=0 AND j<2)", "j>=0");
	check("count(CASE WHEN j<2 THEN 1 END) FILTER (WHERE j>=0)", "j>=0");
	check("count(*) FILTER (WHERE j>=0 AND j<2),sum(v ORDER BY j>=0)", "j>=0 AND j<2");
	check("count(*) FILTER (WHERE (j>=0 OR j<2) AND j<2)", "(j>=0 OR j<2) AND j<2");
}

TEST_CASE("Shared conditions survive a deferred CASE filter", "[cbo][cbo_client][cbo_shared_case_update]") {
	const auto disabled = GENERATE("", "common_subexpressions", "case_to_filter_aggregate");
	CAPTURE(disabled);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE m AS SELECT i,0::INTEGER g FROM range(256) t(i);"
	                          "CREATE TABLE d AS SELECT i,i%2 j FROM range(512) t(i)"));
	REQUIRE_NO_FAIL(con.Query(string("SET disabled_optimizers='") + disabled + "'"));
	auto observed = PlanningObservation::Register(*con.context);
	for (string other : {"count(CASE WHEN j>=0 THEN 1 END) FILTER (WHERE j>=0)",
	                     "count(CASE WHEN j>=0 AND j<2 THEN 1 END) FILTER (WHERE j>=0)",
	                     "count(CASE WHEN j<2 THEN 1 END) FILTER (WHERE j>=0 AND j<2),bool_or(j>=0)"}) {
		const string sql =
		    "SELECT g,sum(CASE WHEN g=0 THEN 0.1::DOUBLE ELSE 1 END) s," + other + " FROM m JOIN d USING(i) GROUP BY g";
		CheckFloatingGroup(con, *observed, sql, 1, {"SET debug_cbo_budget=8", "RESET debug_cbo_budget"});
		CheckFloatingGroup(con, *observed, sql + " HAVING s>25.6::DOUBLE", 1, {"SET debug_cbo_budget=8"});
	}
}

TEST_CASE("Deferred aggregate filters preserve floating updates when exploration stops",
          "[cbo][cbo_client][cbo_deferred_updates]") {
	const auto disabled = GENERATE("", "case_to_filter_aggregate");
	CAPTURE(disabled);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE m AS SELECT i,0::INTEGER g FROM range(128) t(i);"
	                          "CREATE TABLE d AS SELECT i,i%2 j FROM range(128) t(i)"));
	REQUIRE_NO_FAIL(con.Query(string("SET disabled_optimizers='") + disabled + "'"));
	auto observed = PlanningObservation::Register(*con.context);
	const string total = "SELECT g,sum(CASE WHEN g=0 THEN 0.1::DOUBLE ELSE 1 END) s,";
	const string source = " FROM m JOIN d USING(i) GROUP BY ";
	for (string other : {"count(CASE WHEN j=1 THEN 1 END)", "sum(CASE WHEN j=1 THEN 1 ELSE 0 END)",
	                     "count(CASE WHEN j>=0 THEN 1 END)", "count(CASE WHEN j=1 THEN 1 END),count(*)"}) {
		for (string suffix : {"", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"}) {
			CheckFloatingGroup(con, *observed, total + other + source + "g" + suffix, 1, {"SET debug_cbo_budget=8"});
		}
	}
	CheckFloatingGroup(con, *observed,
	                   total + "count(CASE WHEN j=1 THEN 1 END)" + source + "GROUPING SETS ((g),()) ORDER BY g", 2,
	                   {"SET debug_cbo_budget=8"});
	for (string suffix : {"", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"}) {
		const auto sql = total + "count(CASE WHEN j=1 THEN 1 END),count(DISTINCT j)" + source +
		                 "GROUPING SETS ((g),())" + suffix + " ORDER BY g";
		CheckFloatingGroup(con, *observed, sql, 2, {"SET debug_cbo_budget=8", "SET debug_cbo_budget=4096"});
	}
}

TEST_CASE("Deferred CASE updates survive DISTINCT splitting and shared aggregate inputs",
          "[cbo][cbo_client][cbo_deferred_case_state]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE m AS SELECT i,0::INTEGER g FROM range(128) t(i);"
	                          "CREATE TABLE d AS SELECT i,i%2 j FROM range(128) t(i)"));
	auto observed = PlanningObservation::Register(*con.context);
	const string total = "SELECT g,sum(CASE WHEN g=0 THEN 0.1::DOUBLE ELSE 1 END) s,";
	const string direct = "count(CASE WHEN j=1 THEN 1 END)";
	const string wrapped = "count(coalesce(CASE WHEN j=1 THEN 1 END,NULL))";
	const string source = " FROM m JOIN d USING(i) GROUP BY ";
	for (string keys : {"g", "GROUPING SETS ((g),())"}) {
		for (string suffix : {"", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"}) {
			CheckFloatingGroup(con, *observed,
			                   total + direct + ",count(DISTINCT j)" + source + keys + suffix + " ORDER BY g", 2,
			                   {"RESET debug_cbo_budget"});
		}
	}
	for (auto &pair : {direct + "," + wrapped, wrapped + "," + direct}) {
		CheckFloatingGroup(con, *observed, total + pair + source + "g ORDER BY g");
	}
}

TEST_CASE("Folding filtered companions preserves cascade update order", "[cbo][cbo_client][cbo_filtered_cascade]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE t AS SELECT i,(i%2)::INTEGER j,0::INTEGER h,"
	                          "0::INTEGER g FROM range(128)t(i)"));
	auto observed = PlanningObservation::Register(*con.context);
	const string partial = "count(CASE WHEN j=1 THEN 1 END) FILTER (WHERE j>=0)";
	const string shared = "count(CASE WHEN i>=0 THEN 1 END) FILTER (WHERE j>=0 AND j<2)";
	for (auto &states :
	     vector<string> {partial, partial + "," + shared, shared + ",count(CASE WHEN j>=0 AND j<2 THEN 1 END)"}) {
		const auto sql =
		    "SELECT grouping(g,h),sum(0.1::DOUBLE) s," + states + " FROM t GROUP BY GROUPING SETS ((g,h,(j>=0)),(g))";
		for (string having : {"", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"}) {
			CheckFloatingGroup(con, *observed, sql + having + " ORDER BY ALL", 2,
			                   {"SET debug_cbo_budget=0", "SET debug_cbo_budget=37500", "RESET debug_cbo_budget"});
		}
	}
}

TEST_CASE("CASE conversion preserves clustered companions across grouping set cascades",
          "[cbo][cbo_client][cbo_cascade_updates]") {
	const auto disabled = GENERATE("", "grouping_sets");
	CAPTURE(disabled);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE m AS SELECT i,0::INTEGER g FROM range(128) t(i);"
	                          "CREATE TABLE d AS SELECT i,i%2 j FROM range(128) t(i)"));
	REQUIRE_NO_FAIL(con.Query(string("SET disabled_optimizers='") + disabled + "'"));
	auto observed = PlanningObservation::Register(*con.context);
	const string total = "SELECT g,sum(CASE WHEN g=0 THEN 0.1::DOUBLE ELSE 1 END) s,count(CASE WHEN j=1 THEN 1 END)";
	const string source = " FROM m JOIN d USING(i) GROUP BY GROUPING SETS ";
	for (string suffix : {"", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"}) {
		CheckFloatingGroup(con, *observed, total + source + "((g),())" + suffix + " ORDER BY g", 2);
	}
	for (string other : {",sum(CASE WHEN j=0 THEN 1 END)", ",sum(CASE WHEN j=0 THEN 1 ELSE 0 END)"}) {
		CheckFloatingGroup(con, *observed, total + other + source + "((g),(),()) ORDER BY ALL", 3);
		CheckFloatingGroup(con, *observed, total + other + source + "((g),(j)) ORDER BY ALL", 3);
	}
}

TEST_CASE("An empty grouping set cannot add a clustered update to independent groups",
          "[cbo][cbo_client][cbo_empty_group_count]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE m AS SELECT i,0::INTEGER g FROM range(128) t(i);"
	                          "CREATE TABLE d AS SELECT i,i%2 j FROM range(128) t(i)"));
	auto observed = PlanningObservation::Register(*con.context);
	const string total = "SELECT g,sum(CASE WHEN g=0 THEN 0.1::DOUBLE ELSE 1 END) s,";
	const string scaled = "sum(CASE WHEN j=1 THEN 1 ELSE 0 END)";
	const string source = " FROM m JOIN d USING(i)";
	for (string suffix : {"", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"}) {
		CheckFloatingGroup(con, *observed,
		                   total + scaled + "," + scaled + ",count(DISTINCT j)" + source + " GROUP BY ROLLUP(g)" +
		                       suffix + " ORDER BY g",
		                   2);
	}
	for (string extra : {"", ",count(*)"}) {
		for (string filter : {"", " WHERE m.i<0"}) {
			CheckFloatingGroup(
			    con, *observed,
			    total + scaled + extra + source + filter + " GROUP BY GROUPING SETS ((g),(j),()) ORDER BY ALL", 4);
		}
	}
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='grouping_sets'"));
	for (const auto &other : vector<string> {"count(CASE WHEN j=1 THEN 1 END)", scaled}) {
		for (string suffix : {"", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"}) {
			CheckFloatingGroup(con, *observed, total + other + source + " GROUP BY ROLLUP(g)" + suffix + " ORDER BY g",
			                   2, {"SET debug_cbo_budget=8"});
		}
	}
}

TEST_CASE("Conditional sums use the same nullability proof before and during exploration",
          "[cbo][cbo_client][cbo_conditional_nullability]") {
	const auto disabled = GENERATE("", "statistics_propagation", "case_to_filter_aggregate");
	CAPTURE(disabled);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE m AS SELECT i,0::INTEGER g FROM range(128) t(i);"
	                          "CREATE TABLE d AS SELECT i,i%2 j,CASE WHEN i%3=0 THEN NULL ELSE i%2 END z "
	                          "FROM range(128) t(i)"));
	REQUIRE_NO_FAIL(con.Query(string("SET disabled_optimizers='") + disabled + "'"));
	auto observed = PlanningObservation::Register(*con.context);
	for (string value : {"j", "z"}) {
		const string sql = "SELECT g,sum(CASE WHEN g=0 THEN 0.1::DOUBLE ELSE 1 END) s,"
		                   "sum(CASE WHEN j=1 THEN " +
		                   value + " ELSE 0 END) FROM m JOIN d USING(i) GROUP BY g";
		for (string suffix : {"", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"}) {
			CheckFloatingGroup(con, *observed, sql + suffix, 1,
			                   {"RESET debug_cbo_budget", "SET debug_cbo_budget=4096", "SET debug_cbo_budget=8",
			                    "SET debug_cbo_budget=0"});
		}
	}
}

TEST_CASE("Substituting equal join keys preserves conditional sum updates",
          "[cbo][cbo_client][cbo_conditional_nullability]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE m AS SELECT i,0::INTEGER g FROM range(256) t(i);"
	                          "CREATE TABLE d AS SELECT i%2 j,CASE WHEN i%2=0 THEN i END u FROM range(512) t(i)"));
	auto observed = PlanningObservation::Register(*con.context);
	const string left = "sum(CASE WHEN j=1 THEN m.i ELSE 0 END)";
	const string right = "sum(CASE WHEN j=1 THEN d.u ELSE 0 END)";
	for (const auto &sums : {right, left + "," + right, right + "," + left}) {
		for (string extra : {"", ",sum(m.i*0.2::DOUBLE)"}) {
			const string sql = "SELECT g,sum(CASE WHEN g=0 THEN 0.1::DOUBLE ELSE 1 END)" + extra + "," + sums +
			                   " FROM m JOIN d ON m.i=d.u GROUP BY g";
			CheckFloatingGroup(con, *observed, sql, 1, {"SET debug_cbo_budget=8", "SET debug_cbo_budget=4096"});
		}
	}
}

TEST_CASE("Distinct replay cannot change the update order of an independent floating sum",
          "[cbo][cbo_client][cbo_distinct_updates]") {
	const auto disabled = GENERATE("", "distinct_aggregate_rewrite", "grouping_sets");
	CAPTURE(disabled);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE m AS SELECT 0::INTEGER g,i,i%2 j FROM range(128) t(i)"));
	REQUIRE_NO_FAIL(con.Query(string("SET disabled_optimizers='") + disabled + "'"));
	auto observed = PlanningObservation::Register(*con.context);
	for (string suffix : {"", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"}) {
		const string prefix = "SELECT g,sum(0.1::DOUBLE) s,count(DISTINCT j)";
		for (string other : {"", ",sum(DISTINCT i)", ",count(*)"}) {
			CheckFloatingGroup(con, *observed, prefix + other + " FROM m GROUP BY g" + suffix);
		}
		CheckFloatingGroup(con, *observed,
		                   "SELECT grouping(g),sum(0.1::DOUBLE) s,count(DISTINCT j) FROM m GROUP BY ROLLUP(g)" +
		                       suffix + " ORDER BY 1",
		                   2);
	}
}

TEST_CASE("CBO preserves floating group membership when aggregate states become identical",
          "[cbo][cbo_client][cbo_common_aggregate_state]") {
	const auto disabled = GENERATE("", "common_aggregate", "statistics_propagation");
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE m AS SELECT 0::INTEGER g,i FROM range(128) t(i)"));
	REQUIRE_NO_FAIL(con.Query(string("SET disabled_optimizers='") + disabled + "'"));
	CAPTURE(disabled);
	auto observed = PlanningObservation::Register(*con.context);
	for (string other : {"sum(0.1::DOUBLE)", "sum(0.2::DOUBLE/2)", "sum(0.1::DOUBLE) FILTER (WHERE true)",
	                     "sum(0.1::DOUBLE) FILTER (WHERE i>=0)", "sum(0.1::DOUBLE) FILTER (WHERE i>0)"}) {
		for (string suffix : {"", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"}) {
			const auto sql = "SELECT g,sum(0.1::DOUBLE) s," + other + " t FROM m GROUP BY g" + suffix;
			CheckFloatingGroup(con, *observed, sql);
		}
	}
}

TEST_CASE("Conditional aggregates preserve floating join group membership before exploration",
          "[cbo][cbo_client][cbo_conditional_group_state]") {
	const auto disabled = GENERATE("", "case_to_filter_aggregate", "partial_aggregate_pushdown", "expression_rewriter");
	CAPTURE(disabled);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE m AS SELECT i,0::INTEGER g FROM range(128) t(i);"
	                          "CREATE TABLE d AS SELECT i,i%2 j FROM range(128) t(i)"));
	REQUIRE_NO_FAIL(con.Query(string("SET disabled_optimizers='") + disabled + "'"));
	auto observed = PlanningObservation::Register(*con.context);
	for (string other :
	     {"count(CASE WHEN j=1 THEN 1 END)", "count((CASE WHEN j=1 THEN 1 END)+0)",
	      "count((CASE WHEN j=1 THEN 1 END)*1)", "sum(CASE WHEN j=1 THEN i END)", "count(*) FILTER (WHERE j=1)"}) {
		for (string suffix : {"", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"}) {
			const auto sql = "SELECT g,sum(0.1::DOUBLE) s," + other + " FROM m JOIN d USING(i) GROUP BY g" + suffix;
			CheckFloatingGroup(con, *observed, sql);
		}
	}
	for (string suffix : {"", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"}) {
		const string grouped = " s,count(CASE WHEN j=1 THEN 1 END) FROM ";
		const string join = " JOIN d USING(i) GROUP BY g" + suffix;
		CheckFloatingGroup(con, *observed, "SELECT g,sum(0.1::DOUBLE ORDER BY g)" + grouped + "m" + join);
		CheckFloatingGroup(con, *observed, "SELECT g,sum(0.1::DOUBLE ORDER BY g,i)" + grouped + "m" + join);
		CheckFloatingGroup(con, *observed, "SELECT g,sum(x)" + grouped + "(SELECT i,g,0.1::DOUBLE x FROM m) t" + join);
		CheckFloatingGroup(con, *observed,
		                   "SELECT g,sum(CASE WHEN g=0 THEN 0.1::DOUBLE ELSE 1 END)" + grouped + "m" + join);
	}
	for (string value : {"0.1::DOUBLE", "CASE WHEN g=0 THEN 0.1::DOUBLE ELSE 1 END"}) {
		for (string count : {"count(coalesce(CASE WHEN j=1 THEN 1 END,NULL))",
		                     "count(coalesce(NULL,CASE WHEN j=1 THEN 1 END))", "count(CASE WHEN j=1 THEN 1 END)"}) {
			const auto sql = "SELECT g,sum(" + value + ") s," + count + " FROM m JOIN d USING(i) GROUP BY g";
			for (string suffix : {"", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"}) {
				CheckFloatingGroup(con, *observed, sql + suffix);
			}
		}
	}
}

TEST_CASE("Observe the actual planning path for each client statement", "[cbo][cbo_client][planning_observation]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto observed = PlanningObservation::Register(*con.context);
	REQUIRE_NO_FAIL(con.Query("SELECT 42"));
	REQUIRE(observed->path == PlanningPath::NATIVE);
	REQUIRE(observed->ready >= observed->start);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	auto before = std::chrono::steady_clock::now();
	REQUIRE_NO_FAIL(con.Query("SELECT 42"));
	REQUIRE(observed->path == PlanningPath::CBO);
	REQUIRE(observed->start >= before);
	REQUIRE(observed->ready >= observed->start);
	REQUIRE(observed->ready <= std::chrono::steady_clock::now());
	REQUIRE(observed->outcome == SearchOutcome::COMPLETED);
	REQUIRE(con.Query("SELECT * FROM missing_observation_table")->HasError());
	REQUIRE(observed->path == PlanningPath::UNKNOWN);
	REQUIRE_NO_FAIL(con.Query("SET debug_disable_optimizer=true"));
	REQUIRE_NO_FAIL(con.Query("SELECT 42"));
	REQUIRE(observed->path == PlanningPath::NATIVE);
}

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

TEST_CASE("CBO client costs common expressions and keeps the independent entry paths",
          "[cbo][cbo_client][cbo_cse_client]") {
	DuckDB db(nullptr);
	Connection con(db);
	idx_t scanned = 0;
	RegisterClientLowerProbe(con, scanned);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE cc_cse AS SELECT 0::BIGINT id, 'AbCd' s; "
	                          "SET debug_enable_cbo=true"));

	idx_t projections = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		projections = ClientPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::PROJECTION);
		scanned = 0;
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	auto prepared = con.Prepare("SELECT cc_cse_lower(s) x, cc_cse_lower(s) y, id FROM cc_cse");
	REQUIRE_FALSE(prepared->HasError());
	REQUIRE(prepared->GetStatementProperties().always_require_rebind);
	REQUIRE(scanned == 0);
	const auto execute = [&](idx_t rows, const string &prefix, optional_idx expected_scans) {
		scanned = 0;
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->ColumnCount() == 3);
		CHECK(result->ColumnName(0) == "x");
		CHECK(result->ColumnName(1) == "y");
		CHECK(result->ColumnName(2) == "id");
		CHECK(result->GetTypes() ==
		      vector<LogicalType> {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BIGINT});
		REQUIRE(result->Collection().Count() == rows);
		for (idx_t row = 0; row < rows; row++) {
			const auto suffix = to_string(row);
			const Value value(rows == 1 ? "abcd" : prefix + string(4 - suffix.size(), '0') + suffix);
			CHECK(result->Collection().GetValue(0, row) == value);
			CHECK(result->Collection().GetValue(1, row) == value);
			CHECK(result->Collection().GetValue(2, row) == Value::BIGINT(int64_t(row)));
		}
		if (expected_scans.IsValid()) {
			CHECK(scanned == expected_scans.GetIndex());
			CHECK(projections == (expected_scans.GetIndex() == rows ? 2 : 1));
		}
	};
	execute(1, "", 2);

	const idx_t rows = 65;
	string prefix;
	for (idx_t i = 0; i < 64; i++) {
		prefix += "abcd";
	}
	REQUIRE_NO_FAIL(con.Query("CREATE OR REPLACE TABLE cc_cse AS SELECT i id, "
	                          "repeat('AbCd',64) || lpad(i::VARCHAR,4,'0') s FROM range(65) r(i)"));
	execute(rows, prefix, rows);

	scanned = 0;
	auto aggregate = con.Query("SELECT sum(length(cc_cse_lower(s))) x, max(length(cc_cse_lower(s)) + 1) y FROM cc_cse");
	REQUIRE_NO_FAIL(*aggregate);
	REQUIRE(aggregate->Collection().Count() == 1);
	CHECK(aggregate->Collection().GetValue(0, 0) == Value::HUGEINT(16900));
	CHECK(aggregate->Collection().GetValue(1, 0) == Value::BIGINT(261));
	CHECK(scanned == rows);

	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cc_cse_guard(a INTEGER,b VARCHAR); "
	                          "INSERT INTO cc_cse_guard VALUES (7,'bad'),(NULL,'11'); "
	                          "CREATE SEQUENCE cc_cse_seq"));
	auto guarded = con.Query("SELECT coalesce(a,b::INTEGER+1),coalesce(a,b::INTEGER+2) "
	                         "FROM cc_cse_guard ORDER BY a NULLS LAST");
	REQUIRE_NO_FAIL(*guarded);
	REQUIRE(guarded->Collection().Count() == 2);
	CHECK(guarded->Collection().GetValue(0, 0) == Value::INTEGER(7));
	CHECK(guarded->Collection().GetValue(1, 0) == Value::INTEGER(7));
	CHECK(guarded->Collection().GetValue(0, 1) == Value::INTEGER(12));
	CHECK(guarded->Collection().GetValue(1, 1) == Value::INTEGER(13));
	auto error = con.Query("SELECT coalesce(b::INTEGER,a+1),coalesce(b::INTEGER,a+2) FROM cc_cse_guard");
	REQUIRE(error->HasError());
	CHECK(error->GetErrorType() == ExceptionType::CONVERSION);

	const string filter = " FILTER (WHERE cc_cse_lower(s) <> 'never' AND nextval('cc_cse_seq') > 0)";
	auto volatile_aggregate = con.Query("SELECT count(*)" + filter + ",sum(id)" + filter + " FROM cc_cse");
	REQUIRE_NO_FAIL(*volatile_aggregate);
	REQUIRE(volatile_aggregate->Collection().Count() == 1);
	CHECK(volatile_aggregate->Collection().GetValue(0, 0) == Value::BIGINT(65));
	CHECK(volatile_aggregate->Collection().GetValue(1, 0) == Value::HUGEINT(2080));
	auto sequence = con.Query("SELECT currval('cc_cse_seq')");
	REQUIRE_NO_FAIL(*sequence);
	CHECK(sequence->Collection().GetValue(0, 0) == Value::BIGINT(130));

	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_subexpressions'"));
	execute(rows, prefix, 2 * rows);
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers; SET debug_cbo_budget=0"));
	execute(rows, prefix, 2 * rows);
	REQUIRE_NO_FAIL(con.Query("RESET debug_cbo_budget; SET debug_enable_cbo=false"));
	execute(rows, prefix, optional_idx());
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET enable_optimizer=false"));
	execute(rows, prefix, 2 * rows);
	config.get_result_collector = nullptr;
}

TEST_CASE("CBO client shares wide projection buffers at a tight execution limit", "[cbo][cbo_client][cbo_cse_client]") {
	DuckDB db(nullptr);
	Connection con(db);
	idx_t scanned = 0;
	idx_t peak = 0;
	RegisterClientLowerProbe(con, scanned, &peak);
	const auto rows = 2 * STANDARD_VECTOR_SIZE + 1;
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET temp_directory=''; SET memory_limit='64MB'; "
	                          "CREATE TABLE cc_cse_wide AS SELECT i id, repeat('AbCd',256) || "
	                          "lpad(i::VARCHAR,10,'0') s FROM range(" +
	                          to_string(rows) +
	                          ") r(i); "
	                          "SET debug_enable_cbo=true"));
	const string sql = "SELECT cc_cse_lower(s) x, cc_cse_lower(s) y, id FROM cc_cse_wide";
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		scanned = 0;
		peak = 0;
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_subexpressions'"));
	{
		auto independent = con.Query(sql, ChunkFormat::InMemory());
		REQUIRE_NO_FAIL(*independent);
		REQUIRE(independent->Collection().Count() == rows);
		CHECK(scanned == 2 * rows);
	}
	const auto independent_peak = peak;
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));
	{
		auto shared = con.Query(sql, ChunkFormat::InMemory());
		REQUIRE_NO_FAIL(*shared);
		REQUIRE(shared->Collection().Count() == rows);
		CHECK(scanned == rows);
	}
	const auto shared_peak = peak;
	CAPTURE(shared_peak, independent_peak);
	REQUIRE(independent_peak > shared_peak);
	const auto tight_limit = shared_peak + (independent_peak - shared_peak) / 2;
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='" + to_string(tight_limit) + "B'"));
	auto actual = con.Query(sql, ChunkFormat::InMemory());
	REQUIRE_NO_FAIL(*actual);
	REQUIRE(actual->Collection().Count() == rows);
	string prefix;
	for (idx_t i = 0; i < 256; i++) {
		prefix += "abcd";
	}
	for (idx_t row = 0; row < rows; row++) {
		const auto suffix = to_string(row);
		const Value value(prefix + string(10 - suffix.size(), '0') + suffix);
		CHECK(actual->Collection().GetValue(0, row) == value);
		CHECK(actual->Collection().GetValue(1, row) == value);
		CHECK(actual->Collection().GetValue(2, row) == Value::BIGINT(int64_t(row)));
	}
	CHECK(scanned == rows);
	actual.reset();
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_subexpressions'"));
	auto independent = con.Query(sql, ChunkFormat::InMemory());
	REQUIRE(independent->HasError());
	CHECK(independent->GetErrorType() == ExceptionType::OUT_OF_MEMORY);
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));
	scanned = 0;
	auto recovered = con.Query(sql, ChunkFormat::InMemory());
	REQUIRE_NO_FAIL(*recovered);
	CHECK(recovered->Collection().Count() == rows);
	CHECK(scanned == rows);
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
	auto check = [&](const string &sql, PhysicalOperatorType type, int32_t second) {
		CAPTURE(sql);
		REQUIRE_NO_FAIL(con.Query("PREPARE cc_cached AS " + sql));
		auto cached = ClientData::Get(*con.context).prepared_statements.at(Identifier("cc_cached"));
		REQUIRE(cached->physical_plan);
		auto &root = cached->physical_plan->Root();
		REQUIRE(ClientPhysicalCount(root, type) == 1);
		idx_t calls = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			if (data.statement_type == StatementType::EXECUTE_STATEMENT) {
				CHECK(data.reused_statement == cached);
				CHECK(&data.physical_plan->Root() == &root);
				calls++;
			}
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 3; repeat++) {
			auto rows = con.Query("EXECUTE cc_cached");
			REQUIRE_NO_FAIL(*rows);
			REQUIRE(calls == repeat + 1);
			REQUIRE(rows->RowCount() == 1);
			CHECK(rows->Collection().GetValue(0, 0) == Value::INTEGER(7));
			CHECK(rows->Collection().GetValue(1, 0) == Value::INTEGER(second));
		}
		config.get_result_collector = nullptr;
	};
	// The constant equality folds away. Keep a second join with a nonconstant comparison.
	check("SELECT a.k,b.k FROM (SELECT 7 k) a JOIN (SELECT 7 k) b ON a.k=b.k", PhysicalOperatorType::CROSS_PRODUCT, 7);
	check("SELECT a.k,b.k FROM (VALUES (7),(9)) a(k) JOIN (VALUES (6),(8)) b(k) ON a.k<b.k",
	      PhysicalOperatorType::NESTED_LOOP_JOIN, 8);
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
	string aggregate_plan;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		if (data.statement_type == StatementType::SELECT_STATEMENT) {
			aggregate_plan = data.physical_plan->Root().ToString();
			aggregates = ClientPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::HASH_GROUP_BY);
			aggregates += ClientPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::PERFECT_HASH_GROUP_BY);
		}
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	auto result = con.Query(
	    "SELECT d.k key_name,sum(f.v) total_name FROM cc_fact f JOIN cc_dim d ON f.k=d.k GROUP BY d.k ORDER BY d.k");
	REQUIRE_NO_FAIL(*result);
	INFO(aggregate_plan);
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
	auto hook = [](OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &) {
		static_cast<ClientOptimizerHookInfo &>(*input.info).calls++;
	};
	SECTION("before built-in optimization") {
		extension.pre_optimize_function = hook;
	}
	SECTION("after built-in optimization") {
		extension.optimize_function = hook;
	}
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

TEST_CASE("CBO client preserves default settings ordering and limit", "[cbo][cbo_client]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto expected = con.Query("SELECT name FROM duckdb_settings() ORDER BY name LIMIT 1");
	REQUIRE_NO_FAIL(*expected);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	auto result = con.Query("SELECT name FROM duckdb_settings() ORDER BY name LIMIT 1");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Collection().GetValue(0, 0) == expected->Collection().GetValue(0, 0));
}

TEST_CASE("CBO simple scans copy binding options and read live state on each execution",
          "[cbo][cbo_client][cbo_simple_scans]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	const string settings = "SELECT value FROM duckdb_settings(debug := true) WHERE name='debug_cbo_budget'";
	const string connections = "SELECT count FROM duckdb_connection_count()";
	con.context->RunFunctionInTransaction([&]() {
		for (const auto &entry : vector<pair<string, bool>> {
		         {settings, true}, {connections, true}, {"SELECT count(*) FROM duckdb_secrets()", false}}) {
			CAPTURE(entry.first);
			Parser parser(*con.context);
			parser.ParseQuery(entry.first);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			CHECK(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan) == entry.second);
			CHECK(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan) == entry.second);
		}
	});
	auto read_connections = con.Prepare(connections);
	REQUIRE_FALSE(read_connections->HasError());
	auto check_connections = [&](uint64_t expected) {
		auto result = read_connections->Execute();
		REQUIRE_NO_FAIL(*result);
		CHECK(CHECK_COLUMN(*result, 0, {Value::UBIGINT(expected)}));
	};
	check_connections(1);
	{
		Connection other(db);
		check_connections(2);
	}
	check_connections(1);
	auto read_settings = con.Prepare(settings);
	REQUIRE_FALSE(read_settings->HasError());
	for (auto budget : {"0", "300000"}) {
		REQUIRE_NO_FAIL(con.Query(string("SET debug_cbo_budget=") + budget));
		auto result = read_settings->Execute();
		REQUIRE_NO_FAIL(*result);
		CHECK(CHECK_COLUMN(*result, 0, {Value(budget)}));
	}
}

TEST_CASE("CBO client routes mandatory aggregate DAG lowering before entry",
          "[cbo][cbo_client][cbo_a58_mandatory_entry]") {
	const auto quota = GENERATE(0, 300000);
	const auto population = GENERATE(0, 1, 2);
	CAPTURE(quota, population);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cc_mandatory(k INTEGER); "
	                          "INSERT INTO cc_mandatory VALUES(1),(1),(2),(3),(NULL)"));
	const string sql = "SELECT approx_count_distinct(k) a,histogram(k) h,mode(k) m,entropy(k) e FROM cc_mandatory" +
	                   string(population == 1   ? " WHERE false"
	                          : population == 2 ? " WHERE k IS NULL"
	                                            : "");
	auto expected =
	    con.Query(population == 0 ? "SELECT 3::BIGINT a,map([1,2,3],[2::UBIGINT,1::UBIGINT,1::UBIGINT]) h,"
	                                "1::INTEGER m,1.5::DOUBLE e"
	                              : "SELECT 0::BIGINT a,NULL::MAP(INTEGER,UBIGINT) h,NULL::INTEGER m,0::DOUBLE e");
	REQUIRE_NO_FAIL(*expected);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET debug_cbo_budget=" + std::to_string(quota)));
	vector<PhysicalOperatorType> expected_operators;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		INFO(planner.plan->ToString());
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
		REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
		CostBasedOptimizerOptions options;
		options.optional_work_limit = quota;
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(planner.plan));
		REQUIRE(physical);
		REQUIRE(optimizer.GetInfo().had_incumbent);
		REQUIRE(optimizer.GetInfo().search_finished);
		REQUIRE(optimizer.GetInfo().physical_built);
		expected_operators = ClientPhysicalSequence(physical->Root());
	}
	con.Commit();
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	REQUIRE(prepared->GetStatementProperties().always_require_rebind);
	idx_t collections = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		REQUIRE(ClientPhysicalSequence(data.physical_plan->Root()) == expected_operators);
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->GetTypes() == expected->GetTypes());
		REQUIRE(result->GetNames() == expected->GetNames());
		REQUIRE(result->Collection().Count() == 1);
		for (idx_t col = 0; col < expected->ColumnCount(); col++) {
			REQUIRE(
			    Value::NotDistinctFrom(result->Collection().GetValue(col, 0), expected->Collection().GetValue(col, 0)));
		}
	}
	config.get_result_collector = nullptr;
	REQUIRE(collections == 3);
	if (population == 0) {
		REQUIRE_NO_FAIL(con.Query("DELETE FROM cc_mandatory"));
		auto changed = prepared->Execute();
		REQUIRE_NO_FAIL(*changed);
		REQUIRE(changed->GetTypes() == expected->GetTypes());
		REQUIRE(changed->GetNames() == expected->GetNames());
		REQUIRE(changed->Collection().Count() == 1);
		REQUIRE(changed->Collection().GetValue(0, 0) == Value::BIGINT(0));
		REQUIRE(changed->Collection().GetValue(1, 0).IsNull());
		REQUIRE(changed->Collection().GetValue(2, 0).IsNull());
		REQUIRE(changed->Collection().GetValue(3, 0) == Value::DOUBLE(0));
	}
}

namespace {
optional_ptr<LogicalOperator> ClientFindLogicalType(LogicalOperator &op, LogicalOperatorType type) {
	if (op.type == type) {
		return op;
	}
	for (auto &child : op.children) {
		auto found = ClientFindLogicalType(*child, type);
		if (found) {
			return found;
		}
	}
	return nullptr;
}

struct ClientAdmissionInfo : PlannerExtensionInfo {
	LogicalOperatorType target;
	idx_t seen = 0;
	idx_t admitted = 0;
};

shared_ptr<ClientAdmissionInfo> ObserveClientAdmission(Connection &con, LogicalOperatorType target) {
	auto info = make_shared_ptr<ClientAdmissionInfo>();
	info->target = target;
	PlannerExtension extension;
	extension.planner_info = info;
	extension.post_bind_function = [](PlannerExtensionInput &input, BoundStatement &statement) {
		if (!statement.plan || !input.binder.GetStatementProperties().bound_all_parameters) {
			return;
		}
		vector<reference<LogicalOperator>> pending {*statement.plan};
		while (!pending.empty()) {
			auto &op = pending.back().get();
			pending.pop_back();
			auto &info = static_cast<ClientAdmissionInfo &>(*input.info);
			if (op.type == info.target) {
				info.seen++;
				info.admitted += CostBasedOptimizer::ShouldOptimize(input.context, *statement.plan);
				return;
			}
			for (auto &child : op.children) {
				pending.emplace_back(*child);
			}
		}
	};
	PlannerExtension::Register(DBConfig::GetConfig(*con.context), std::move(extension));
	return info;
}

void CheckAggregateReplay(Connection &con, const string &sql, QueryResult &expected, LogicalOperatorType target,
                          idx_t independent_scans, bool shared) {
	auto statement = con.Prepare(sql);
	REQUIRE_FALSE(statement->HasError());
	auto admission = ObserveClientAdmission(con, target);
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		auto &root = data.physical_plan->Root();
		CHECK(ClientPhysicalCount(root, PhysicalOperatorType::TABLE_SCAN) == independent_scans - idx_t(shared));
		CHECK(ClientPhysicalCount(root, PhysicalOperatorType::CTE_SCAN) == (shared ? 2 : 0));
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t run = 0; run < 3; run++) {
		auto result = run ? statement->Execute() : con.Query(sql);
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->RowCount() == expected.RowCount());
		CHECK(result->GetNames() == expected.GetNames());
		REQUIRE(result->GetTypes() == expected.GetTypes());
		for (idx_t row = 0; row < result->RowCount(); row++) {
			for (idx_t col = 0; col < result->ColumnCount(); col++) {
				CHECK(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                             expected.Collection().GetValue(col, row)));
			}
		}
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 3);
	REQUIRE(admission->seen > 0);
	CHECK(admission->admitted == admission->seen);
}
} // namespace

TEST_CASE("CBO client shares grouped inputs under a quantified MARK",
          "[cbo][cbo_client][cbo_shared_aggregate_client][cbo_shared_mark_root]") {
	const string comparison = GENERATE("IN", "NOT IN", "<> ANY");
	const auto quota = GENERATE(0, 300000);
	const bool disabled = quota && GENERATE(false, true);
	const bool tuple = comparison != "<> ANY" && GENERATE(false, true);
	CAPTURE(comparison, quota, disabled, tuple);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE t AS SELECT nullif(i%4,3) k FROM range(10003) t(i)"));
	const auto sql = string("SELECT k,n,") + (tuple ? "(k,n) " : "k ") + comparison +
	                 (tuple ? " (SELECT k,count(*)" : " (SELECT k") +
	                 " FROM t GROUP BY k HAVING count(*)=2500 OR k=1) AS matched "
	                 "FROM (SELECT k,count(*) n FROM t GROUP BY k) l ORDER BY k NULLS LAST";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	REQUIRE(expected->RowCount() == 4);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET debug_cbo_budget=" + to_string(quota)));
	if (disabled) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_subplan'"));
	}
	CheckAggregateReplay(con, sql, *expected, LogicalOperatorType::LOGICAL_COMPARISON_JOIN, 2, quota && !disabled);
}

TEST_CASE("CBO client shares grouped inputs through a blockwise join",
          "[cbo][cbo_client][cbo_shared_aggregate_client][cbo_shared_any_root]") {
	const string join = GENERATE("LEFT JOIN", "FULL JOIN");
	const auto quota = GENERATE(0, 300000);
	const bool disabled = quota && GENERATE(false, true);
	const bool can_throw = quota && !disabled && GENERATE(false, true);
	CAPTURE(join, quota, disabled, can_throw);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE t AS SELECT nullif(i%4,3) k FROM range(10003) t(i)"));
	const string predicate = can_throw ? "l.k+r.k=2" : "coalesce(l.k,r.k) IS NULL";
	const string sql = "SELECT l.k, l.n, r.n, r.k FROM (SELECT k,count(*) n FROM t GROUP BY k) l " + join +
	                   " (SELECT count(*) n,k FROM t GROUP BY k) r ON " + predicate + " ORDER BY ALL";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	REQUIRE(expected->RowCount() == (join == "LEFT JOIN" ? 4 : (can_throw ? 5 : 7)));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET debug_cbo_budget=" + to_string(quota)));
	if (disabled) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_subplan'"));
	}
	if (quota && !disabled) {
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto node = std::move(planner.plan);
		while (node->children.size() == 1) {
			auto next = std::move(node->children[0]);
			node = std::move(next);
		}
		REQUIRE(node->type == LogicalOperatorType::LOGICAL_ANY_JOIN);
		Memo memo;
		auto group = memo.InsertLogicalPlan(std::move(node));
		auto id = memo.GetRepresentativeExpressionId(group);
		REQUIRE(MemoPattern::MatchesSharedRoot(memo, id));
		const auto &scalar = memo.GetOperatorSnapshot(id).GetScalarProperties([]() {});
		REQUIRE(scalar.can_push_order == !can_throw);
		SearchBudget budget(*con.context, quota);
		auto candidate = NativeCandidatePlan::CreateSharedAggregate(memo, id, budget, *planner.binder,
		                                                            SharedAggregateLayout::AGGREGATE_OUTPUT);
		REQUIRE_FALSE(budget.IsExhausted());
		REQUIRE(bool(candidate) == !can_throw);
		con.Commit();
	}
	CheckAggregateReplay(con, sql, *expected, LogicalOperatorType::LOGICAL_ANY_JOIN, 2,
	                     quota && !disabled && !can_throw);
}

TEST_CASE("CBO client shares projected aggregate inputs of a join", "[cbo][cbo_client][cbo_shared_aggregate_client]") {
	const string join =
	    GENERATE("JOIN", "CROSS JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN", "SEMI JOIN", "ANTI JOIN");
	const bool cross = join == "CROSS JOIN";
	const bool left_only = join == "SEMI JOIN" || join == "ANTI JOIN";
	const bool filtered = GENERATE(false, true);
	const bool inspect_budget = left_only && filtered;
	const auto quota = inspect_budget ? GENERATE(0, 300000, 2000000) : GENERATE(0, 300000);
	const bool disabled = quota == 300000 && GENERATE(false, true);
	CAPTURE(quota, disabled, join, filtered);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE t AS SELECT nullif(i%4,3) k FROM range(10003) t(i)"));
	const string left =
	    filtered ? "SELECT k,count(*) n FROM t GROUP BY k HAVING k<>0" : "SELECT k,count(*) n FROM t GROUP BY k";
	const string right = filtered ? "SELECT n,k FROM (SELECT k,count(*) n FROM t GROUP BY k) q WHERE k<>2"
	                              : "SELECT count(*) n,k FROM t GROUP BY k";
	const string sql = "SELECT l.k AS lk, l.n AS ln" + string(left_only ? "" : ", r.n AS rn, r.k AS rk") + " FROM (" +
	                   left + ") l " + join + " (" + right + ") r" + (cross ? "" : " ON l.k=r.k") +
	                   " ORDER BY lk NULLS LAST, ln NULLS LAST" + (left_only ? "" : ", rk NULLS LAST, rn NULLS LAST");
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	const idx_t side = filtered ? 2 : 4;
	const idx_t matches = side - 1;
	const auto count = cross                                   ? side * side
	                   : join == "FULL JOIN"                   ? side + 1
	                   : join == "ANTI JOIN"                   ? 1
	                   : join == "JOIN" || join == "SEMI JOIN" ? matches
	                                                           : side;
	REQUIRE(expected->RowCount() == count);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET debug_cbo_budget=" + to_string(quota)));
	if (disabled) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_subplan'"));
	}
	const bool shared = quota && !disabled;
	if (inspect_budget && shared) {
		con.BeginTransaction();

		double selected_cost = 0;
		for (bool prune : {false, true}) {
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			CostBasedOptimizerOptions options;
			options.enable_pruning = prune;
			options.optional_work_limit = quota;
			CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
			bool executable = false;
			optimizer.OptimizePhysicalSelectionForTesting(
			    std::move(planner.plan), [&](const Memo &, const SearchEngine &engine, const CostContext &) {
				    for (idx_t i = 0; i < engine.GetContextCount(); i++) {
					    for (auto &record : engine.GetOptimizationContext(OptimizationContextId(i)).cost_contexts) {
						    if (record->IsExecutable() && record->input.operation == CostOperation::CTE) {
							    executable = true;
							    return;
						    }
					    }
				    }
			    });
			auto &info = optimizer.GetInfo();
			const auto ctes = std::count(info.implementations.begin(), info.implementations.end(),
			                             NativePhysicalImplementation::MATERIALIZED_CTE);
			CAPTURE(prune, executable, info.optional_work, info.selected_cost, info.incumbent_cost, ctes,
			        idx_t(info.outcome));
			CHECK(executable);
			if (!prune) {
				selected_cost = info.selected_cost;
			} else {
				CHECK(info.selected_cost == selected_cost);
			}
			CHECK(info.outcome == SearchOutcome::COMPLETED);
			CHECK(info.optional_work <= 300000);
			CHECK(info.selected_cost < info.incumbent_cost);
			CHECK(ctes == 1);
		}
		con.Commit();
	}
	CheckAggregateReplay(
	    con, sql, *expected,
	    cross ? LogicalOperatorType::LOGICAL_CROSS_PRODUCT : LogicalOperatorType::LOGICAL_COMPARISON_JOIN, 2, shared);
}

TEST_CASE("CBO client shares aggregate inputs through distinct set joins",
          "[cbo][cbo_client][cbo_shared_aggregate_client][cbo_shared_distinct_sets]") {
	const auto quota = GENERATE(0, 300000);
	const bool disabled = quota && GENERATE(false, true);
	const bool intersect = GENERATE(false, true);
	const bool left = GENERATE(false, true);
	CAPTURE(left, quota, disabled, intersect);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE a AS SELECT nullif(i%4,3) k FROM range(10003) t(i); "
	                          "CREATE TABLE b(k BIGINT,n BIGINT); INSERT INTO b VALUES "
	                          "(0,2501),(0,2501),(NULL,2500),(NULL,2500),(1,1),(1,1),(NULL,1),(NULL,1)"));
	const string branch = "SELECT k,count(*) FROM a GROUP BY k";
	const string other = "SELECT k,n FROM b";
	const auto nested =
	    "(" + (left ? branch : other) + (intersect ? " INTERSECT " : " EXCEPT ") + (left ? other : branch) + ")";
	const auto sql = branch + " UNION ALL " + nested + " ORDER BY 1 NULLS LAST,2";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	REQUIRE(expected->RowCount() == 6);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET debug_cbo_budget=" + to_string(quota)));
	if (disabled) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_subplan'"));
	}
	CheckAggregateReplay(con, sql, *expected, LogicalOperatorType::LOGICAL_UNION, 3, quota && !disabled);
}

static void CheckAggregateAlternatives(Connection &con, const string &sql) {
	con.BeginTransaction();
	double selected_cost = 0;
	for (bool prune : {false, true}) {
		CAPTURE(prune);
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.enable_pruning = prune;
		options.optional_work_limit = 300000;
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		bool independent = false;
		bool shared = false;
		optimizer.OptimizePhysicalSelectionForTesting(
		    std::move(planner.plan), [&](const Memo &memo, const SearchEngine &engine, const CostContext &best) {
			    for (auto &root : engine.GetOptimizationContext(best.context).cost_contexts) {
				    if (!root->IsExecutable()) {
					    continue;
				    }
				    idx_t producers = 0;
				    idx_t groups = 0;
				    idx_t states = 0;
				    vector<reference<const CostContext>> pending {*root};
				    while (!pending.empty()) {
					    auto &node = pending.back().get();
					    pending.pop_back();
					    producers += node.input.operation == CostOperation::CTE;
					    if (node.expression.IsValid() && memo.IsLogicalExpression(node.expression)) {
						    auto &op = memo.GetOperatorSnapshot(node.expression).GetOperator();
						    if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
							    groups++;
							    states += op.expressions.size();
						    }
					    }
					    for (auto &child : node.children) {
						    pending.emplace_back(*child);
					    }
				    }
				    // Only the left consumer needs COUNT. The independent right branch needs just the key.
				    independent |= producers == 0 && groups == 2 && states == 1;
				    shared |= producers == 1 && groups == 1 && states == 1;
				    CHECK(best.cost.total <= root->cost.total);
			    }
		    });
		const auto &info = optimizer.GetInfo();
		REQUIRE(info.outcome == SearchOutcome::COMPLETED);
		CHECK(independent);
		CHECK(shared);
		if (prune) {
			CHECK(info.selected_cost == selected_cost);
		} else {
			selected_cost = info.selected_cost;
		}
	}
	con.Commit();
}

TEST_CASE("CBO client shares an aggregate through a nested join", "[cbo][cbo_client][cbo_shared_aggregate_client]") {
	const auto quota = GENERATE(0, 300000);
	const bool disabled = quota && GENERATE(false, true);
	const bool join_root = GENERATE(false, true);
	const auto input = join_root ? GENERATE(0, 1, 2, 3) : 0;
	CAPTURE(quota, disabled, join_root, input);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE a AS SELECT nullif(i%4,3) k FROM range(10003) t(i); "
	                          "CREATE TABLE b AS SELECT * FROM (VALUES (0::BIGINT),(0),(2),(4)) t(k)"));
	const string left = input == 0 ? "a" : input == 1 ? "(SELECT k FROM a) p" : "a WHERE k<>1";
	const string right = input == 3 ? "a WHERE k<>0" : left;
	const string branch = "SELECT k,count(*) n FROM " + left + " GROUP BY k";
	const string nested =
	    "SELECT t.k,t.n FROM (SELECT count(*) n,k FROM " + right + " GROUP BY k HAVING k<>2) t LEFT JOIN b ON t.k=b.k";
	const string body = join_root ? "SELECT l.k,l.n FROM (" + branch + ") l JOIN (" + nested + ") r ON l.k=r.k"
	                              : branch + " UNION ALL " + nested;
	const string sql = body + " ORDER BY 1 NULLS LAST,2";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	const idx_t expected_rows = !join_root ? 7 : input == 3 ? 0 : input == 2 ? 2 : 3;
	REQUIRE(expected->RowCount() == expected_rows);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET debug_cbo_budget=" + to_string(quota)));
	if (disabled) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_subplan'"));
	}
	if (join_root && quota && !disabled && input != 3) {
		CheckAggregateAlternatives(con, sql);
	}
	CheckAggregateReplay(con, sql, *expected,
	                     join_root ? LogicalOperatorType::LOGICAL_COMPARISON_JOIN : LogicalOperatorType::LOGICAL_UNION,
	                     3, quota && !disabled && input != 3);
}

TEST_CASE("CBO client preserves independent and shared aggregate consumers",
          "[cbo][cbo_client][cbo_shared_aggregate_client]") {
	const auto quota = GENERATE(0, 300000);
	const auto mode = GENERATE(0, 1, 2, 3, 4, 5);
	CAPTURE(quota, mode);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE share_input AS SELECT i % 4 AS k, i FROM range(100) t(i)"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET debug_cbo_budget=" + to_string(quota)));
	const string branch = "SELECT k, count(*) AS n FROM share_input GROUP BY k";
	string sql = branch + " UNION ALL ";
	const bool explicit_cte = mode == 1 || mode == 3;
	const bool reordered = mode == 3 || mode == 4;
	const bool subset = mode == 5;
	const bool shared = explicit_cte || ((mode == 4 || subset) && quota);
	if (explicit_cte) {
		sql = "WITH q AS MATERIALIZED (" + branch + ") SELECT k,n FROM q UNION ALL ";
		sql += mode == 1 ? "SELECT k,n FROM q" : "SELECT n,k FROM q";
	} else if (subset) {
		sql = "SELECT k, count(*), k FROM share_input GROUP BY k UNION ALL "
		      "SELECT count(*), count(*), count(*) FROM share_input GROUP BY k";
	} else if (mode == 4) {
		sql += "SELECT count(*), k FROM share_input GROUP BY k";
	} else if (mode == 0) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_subplan'"));
		sql += branch;
	} else {
		sql += "SELECT k, count(*) AS n FROM share_input WHERE i < 40 GROUP BY k";
	}
	auto admission = ObserveClientAdmission(con, LogicalOperatorType::LOGICAL_UNION);
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		auto &root = data.physical_plan->Root();
		CHECK(ClientPhysicalCount(root, PhysicalOperatorType::TABLE_SCAN) == (shared ? 1 : 2));
		CHECK(ClientPhysicalCount(root, PhysicalOperatorType::CTE_SCAN) == (shared ? 2 : 0));
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	auto result = con.Query(sql);
	config.get_result_collector = nullptr;
	REQUIRE_NO_FAIL(*result);
	REQUIRE(collections == 1);
	REQUIRE(admission->seen > 0);
	CHECK(admission->admitted == admission->seen);
	REQUIRE(result->Collection().Count() == 8);
	REQUIRE(result->GetTypes().size() == (subset ? 3 : 2));
	vector<pair<int64_t, int64_t>> actual, expected;
	for (idx_t row = 0; row < 8; row++) {
		if (subset) {
			CHECK(result->Collection().GetValue(2, row) == result->Collection().GetValue(0, row));
		}
		actual.emplace_back(result->Collection().GetValue(0, row).GetValue<int64_t>(),
		                    result->Collection().GetValue(1, row).GetValue<int64_t>());
	}
	for (int64_t key = 0; key < 4; key++) {
		expected.emplace_back(key, 25);
		expected.emplace_back(reordered || subset ? 25 : key, reordered ? key : mode == 2 ? 10 : 25);
	}
	std::sort(actual.begin(), actual.end());
	std::sort(expected.begin(), expected.end());
	CHECK(actual == expected);
}

TEST_CASE("CBO client enters shared and nested CTE search without evaluating the producer during planning",
          "[cbo][cbo_client][cbo_a54_cte_client]") {
	const auto quota = GENERATE(0, 300000);
	const auto nested = GENERATE(false, true);
	CAPTURE(quota, nested);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; CREATE TABLE cc_cte(k INTEGER,v INTEGER); "
	                          "INSERT INTO cc_cte VALUES(1,10),(1,20),(2,NULL),(NULL,40); CREATE SEQUENCE cc_cte_seq"));
	REQUIRE_NO_FAIL(con.Query("SELECT nextval('cc_cte_seq')"));
	auto expected = con.Query("SELECT * FROM (VALUES (1,10,10),(1,10,20),(1,20,10),(1,20,20),(2,NULL,NULL)) "
	                          "t(k,v,w) ORDER BY k,v,w");
	REQUIRE_NO_FAIL(*expected);
	const string sql = "WITH q AS MATERIALIZED (SELECT k,v,nextval('cc_cte_seq') n FROM cc_cte)" +
	                   string(nested ? ",r AS MATERIALIZED (SELECT k,v,n FROM q)" : "") +
	                   " SELECT a.k,a.v,b.v,a.n,b.n FROM q a JOIN " + string(nested ? "r" : "q") +
	                   " b ON a.k=b.k ORDER BY a.k,a.v,b.v";
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET debug_cbo_budget=" + std::to_string(quota)));
	auto admission = ObserveClientAdmission(con, LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
		REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
		CostBasedOptimizerOptions options;
		options.optional_work_limit = quota;
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(planner.plan));
		CHECK(optimizer.GetInfo().physical_built);
		CHECK(optimizer.GetInfo().had_incumbent);
		CHECK(std::count(optimizer.GetInfo().implementations.begin(), optimizer.GetInfo().implementations.end(),
		                 NativePhysicalImplementation::MATERIALIZED_CTE) == (nested ? 2 : 1));
		CHECK(ClientPhysicalCount(physical->Root(), PhysicalOperatorType::CTE) == (nested ? 2 : 1));
	}
	con.Commit();
	auto before = con.Query("SELECT currval('cc_cte_seq')");
	REQUIRE_NO_FAIL(*before);
	CHECK(before->Collection().GetValue(0, 0) == Value::BIGINT(1));
	admission->seen = admission->admitted = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		CHECK(ClientPhysicalCount(data.physical_plan->Root(), PhysicalOperatorType::CTE) == (nested ? 2 : 1));
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto result = con.Query(sql);
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 5);
		REQUIRE(result->ColumnCount() == 5);
		for (idx_t row = 0; row < 5; row++) {
			for (idx_t col = 0; col < 3; col++) {
				CHECK(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                             expected->Collection().GetValue(col, row)));
			}
			const idx_t left[] = {1, 1, 2, 2, 3};
			const idx_t right[] = {1, 2, 1, 2, 3};
			CHECK(result->Collection().GetValue(3, row) == Value::BIGINT(1 + 4 * repeat + left[row]));
			CHECK(result->Collection().GetValue(4, row) == Value::BIGINT(1 + 4 * repeat + right[row]));
		}
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 3);
	CHECK(admission->seen >= 3);
	CHECK(admission->admitted == admission->seen);
	auto after = con.Query("SELECT currval('cc_cte_seq')");
	REQUIRE_NO_FAIL(*after);
	CHECK(after->Collection().GetValue(0, 0) == Value::BIGINT(13));
}

TEST_CASE("CBO client CTE parameters and catalog changes use current bindings",
          "[cbo][cbo_client][cbo_a54_cte_client]") {
	const auto quota = GENERATE(0, 300000);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cc_cte_rebind(k INTEGER,v INTEGER); "
	                          "INSERT INTO cc_cte_rebind VALUES(1,10),(1,20),(2,NULL),(NULL,40); "
	                          "SET debug_enable_cbo=true; SET debug_cbo_budget=" +
	                          std::to_string(quota)));
	auto admission = ObserveClientAdmission(con, LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
	auto prepared = con.Prepare("WITH q AS MATERIALIZED (SELECT k,v FROM cc_cte_rebind WHERE k >= $1) "
	                            "SELECT count(*) n,sum(v) s FROM q");
	REQUIRE_FALSE(prepared->HasError());
	admission->seen = admission->admitted = 0;
	auto first = prepared->Execute(1);
	REQUIRE_NO_FAIL(*first);
	REQUIRE(first->Collection().Count() == 1);
	CHECK(first->Collection().GetValue(0, 0) == Value::BIGINT(3));
	CHECK(first->Collection().GetValue(1, 0) == Value::HUGEINT(30));
	auto second = prepared->Execute(2);
	REQUIRE_NO_FAIL(*second);
	CHECK(second->Collection().GetValue(0, 0) == Value::BIGINT(1));
	CHECK(second->Collection().GetValue(1, 0).IsNull());
	const auto bindings = admission->seen;
	REQUIRE_NO_FAIL(con.Query("INSERT INTO cc_cte_rebind VALUES(3,50); "
	                          "ALTER TABLE cc_cte_rebind ADD COLUMN unused INTEGER DEFAULT 7"));
	auto rebound = prepared->Execute(2);
	REQUIRE_NO_FAIL(*rebound);
	CHECK(rebound->ColumnName(0) == "n");
	CHECK(rebound->ColumnName(1) == "s");
	CHECK(rebound->Collection().GetValue(0, 0) == Value::BIGINT(2));
	CHECK(rebound->Collection().GetValue(1, 0) == Value::HUGEINT(50));
	CHECK(admission->seen > bindings);
	CHECK(admission->admitted == admission->seen);
	CHECK(admission->admitted > 0);
}

TEST_CASE("CBO client CTE capability checks reject invalid scopes and admit keyed recursion",
          "[cbo][cbo_client][cbo_a54_cte_client]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cc_cte_scope(k INTEGER); SET debug_enable_cbo=true"));
	con.BeginTransaction();
	SECTION("orphan consumer") {
		auto consumer = make_uniq<LogicalCTERef>(TableIndex(10), TableIndex(11),
		                                         vector<LogicalType> {LogicalType::INTEGER}, vector<Identifier> {"k"});
		CHECK_FALSE(CostBasedOptimizer::CanOptimize(*con.context, *consumer));
	}
	SECTION("self reference in nonrecursive producer") {
		Parser parser(*con.context);
		parser.ParseQuery("WITH q AS MATERIALIZED (SELECT k FROM cc_cte_scope) SELECT k FROM q");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
		auto &cte = planner.plan->Cast<LogicalMaterializedCTE>();
		cte.children[0] = make_uniq<LogicalCTERef>(
		    TableIndex(999), cte.table_index, vector<LogicalType> {LogicalType::INTEGER}, vector<Identifier> {"k"});
		CHECK_FALSE(CostBasedOptimizer::CanOptimize(*con.context, cte));
	}
	SECTION("consumer layout") {
		Parser parser(*con.context);
		parser.ParseQuery("WITH q AS MATERIALIZED (SELECT k FROM cc_cte_scope) SELECT k FROM q");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		planner.plan->ResolveOperatorTypes();
		auto consumer = ClientFindLogicalType(*planner.plan, LogicalOperatorType::LOGICAL_CTE_REF);
		REQUIRE(consumer);
		SECTION("different arity") {
			consumer->Cast<LogicalCTERef>().chunk_types.push_back(LogicalType::INTEGER);
		}
		SECTION("different type") {
			consumer->Cast<LogicalCTERef>().chunk_types[0] = LogicalType::VARCHAR;
		}
		SECTION("recurring reference") {
			consumer->Cast<LogicalCTERef>().is_recurring = true;
		}
		CHECK_FALSE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
	}
	SECTION("duplicate producers") {
		Parser parser(*con.context);
		parser.ParseQuery(
		    "WITH q AS MATERIALIZED (SELECT k FROM cc_cte_scope),r AS MATERIALIZED (SELECT k FROM q) SELECT k FROM r");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
		auto &outer = planner.plan->Cast<LogicalMaterializedCTE>();
		auto inner = ClientFindLogicalType(*outer.children[1], LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
		REQUIRE(inner);
		inner->Cast<LogicalMaterializedCTE>().table_index = outer.table_index;
		auto consumer = ClientFindLogicalType(*inner->children[1], LogicalOperatorType::LOGICAL_CTE_REF);
		REQUIRE(consumer);
		consumer->Cast<LogicalCTERef>().cte_index = outer.table_index;
		CHECK_FALSE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
	}
	SECTION("keyed recursive CTE") {
		Parser parser(*con.context);
		parser.ParseQuery(
		    "WITH RECURSIVE q(k) USING KEY(k) AS (SELECT 1 UNION SELECT k+1 FROM q WHERE k<3) SELECT sum(k) FROM q");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CHECK(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
	}
	con.Rollback();
}

TEST_CASE("CBO client searches correlated native plans and repeats the selected prepared graph",
          "[cbo][cbo_client][cbo_a54_correlated_client]") {
	const auto quota = GENERATE(0, 300000);
	const auto kind = GENERATE(0, 1, 2, 3, 4);
	CAPTURE(quota, kind);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cc_corr_outer(id INTEGER,k INTEGER,v INTEGER); "
	                          "INSERT INTO cc_corr_outer VALUES(1,1,10),(2,1,10),(3,1,20),(4,2,10),(5,NULL,0),(6,3,0); "
	                          "CREATE TABLE cc_corr_inner(k INTEGER,v INTEGER,p INTEGER[]); "
	                          "INSERT INTO cc_corr_inner VALUES(1,15,[1,NULL]),(1,25,[]),(1,25,[2]),"
	                          "(2,5,NULL),(NULL,7,[7]),(3,NULL,[3])"));
	string sql;
	string oracle;
	if (kind == 0) {
		sql = "SELECT o.id,l.v,l.p FROM cc_corr_outer o, LATERAL "
		      "(SELECT i.v,i.p FROM cc_corr_inner i WHERE i.k=o.k AND i.v>o.v GROUP BY i.v,i.p) l "
		      "ORDER BY o.id,l.v,l.p";
		oracle = "SELECT * FROM (VALUES (1,15,[1,NULL]),(1,25,[]),(1,25,[2]),"
		         "(2,15,[1,NULL]),(2,25,[]),(2,25,[2]),(3,25,[]),(3,25,[2])) t(id,v,p) ORDER BY id,v,p";
	} else if (kind == 1) {
		sql = "SELECT o.id FROM cc_corr_outer o WHERE EXISTS "
		      "(SELECT 1 FROM cc_corr_inner i WHERE i.k=o.k AND i.v>o.v) ORDER BY o.id";
		oracle = "SELECT * FROM (VALUES (1),(2),(3)) t(id) ORDER BY id";
	} else if (kind == 2) {
		sql = "SELECT o.id FROM cc_corr_outer o WHERE NOT EXISTS "
		      "(SELECT 1 FROM cc_corr_inner i WHERE i.k=o.k AND i.v>o.v) ORDER BY o.id";
		oracle = "SELECT * FROM (VALUES (4),(5),(6)) t(id) ORDER BY id";
	} else if (kind == 3) {
		sql = "SELECT o.id,(SELECT sum(i.v) FROM cc_corr_inner i WHERE i.k=o.k AND i.v>o.v) s "
		      "FROM cc_corr_outer o ORDER BY o.id";
		oracle = "SELECT * FROM (VALUES (1,65::HUGEINT),(2,65::HUGEINT),(3,50::HUGEINT),"
		         "(4,NULL),(5,NULL),(6,NULL)) t(id,s) ORDER BY id";
	} else {
		sql = "SELECT o.id,(SELECT count(*) FROM cc_corr_inner i WHERE i.k=o.k AND i.v>o.v) n "
		      "FROM cc_corr_outer o ORDER BY o.id";
		oracle = "SELECT * FROM (VALUES (1,3::BIGINT),(2,3::BIGINT),(3,2::BIGINT),"
		         "(4,0::BIGINT),(5,0::BIGINT),(6,0::BIGINT)) t(id,n) ORDER BY id";
	}
	auto expected = con.Query(oracle);
	REQUIRE_NO_FAIL(*expected);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET debug_cbo_budget=" + std::to_string(quota)));
	vector<PhysicalOperatorType> expected_operators;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		INFO(planner.plan->ToString());
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
		REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
		CostBasedOptimizerOptions options;
		options.optional_work_limit = quota;
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(planner.plan));
		REQUIRE(physical);
		expected_operators = ClientPhysicalSequence(physical->Root());
		CHECK(optimizer.GetInfo().physical_built);
		CHECK(optimizer.GetInfo().had_incumbent);
	}
	con.Commit();
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	REQUIRE(prepared->GetStatementProperties().always_require_rebind);
	idx_t collections = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		CHECK(ClientPhysicalSequence(data.physical_plan->Root()) == expected_operators);
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		CHECK(result->GetTypes() == expected->GetTypes());
		CHECK(result->GetNames() == expected->GetNames());
		REQUIRE(result->Collection().Count() == expected->Collection().Count());
		for (idx_t row = 0; row < expected->Collection().Count(); row++) {
			for (idx_t col = 0; col < expected->ColumnCount(); col++) {
				CHECK(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                             expected->Collection().GetValue(col, row)));
			}
		}
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 3);
}

TEST_CASE("CBO mark metadata requires typed null-safe correlation keys and native hash state",
          "[cbo][cbo_client][cbo_a54_correlated_client]") {
	LogicalComparisonJoin join(JoinType::MARK);
	join.mark_index = TableIndex(3);
	join.children.push_back(make_uniq<LogicalDummyScan>(TableIndex(1)));
	join.children.push_back(make_uniq<LogicalDummyScan>(TableIndex(2)));
	auto condition = [&](ExpressionType comparison) {
		return JoinCondition(
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))),
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(2), ProjectionIndex(0))),
		    comparison);
	};
	join.conditions.push_back(condition(ExpressionType::COMPARE_NOT_DISTINCT_FROM));
	join.mark_types = {LogicalType::INTEGER};
	CHECK(NativeAdmission::IsSupported(join, NativePhysicalImplementation::HASH_JOIN, 2));
	CHECK_FALSE(NativeAdmission::IsSupported(join, NativePhysicalImplementation::NESTED_LOOP_JOIN, 2));
	join.mark_types[0] = LogicalType::VARCHAR;
	CHECK_FALSE(NativeAdmission::IsSupported(join, NativePhysicalImplementation::HASH_JOIN, 2));
	join.mark_types[0] = LogicalType::INTEGER;
	join.conditions[0] = condition(ExpressionType::COMPARE_EQUAL);
	CHECK_FALSE(NativeAdmission::IsSupported(join, NativePhysicalImplementation::HASH_JOIN, 2));
	join.conditions[0] = condition(ExpressionType::COMPARE_NOT_DISTINCT_FROM);
	join.conditions.push_back(condition(ExpressionType::COMPARE_EQUAL));
	CHECK(NativeAdmission::IsSupported(join, NativePhysicalImplementation::HASH_JOIN, 2));
	CHECK_FALSE(NativeAdmission::IsSupported(join, NativePhysicalImplementation::NESTED_LOOP_JOIN, 2));
	join.conditions.back() = condition(ExpressionType::COMPARE_NOT_DISTINCT_FROM);
	CHECK_FALSE(NativeAdmission::IsSupported(join, NativePhysicalImplementation::HASH_JOIN, 2));
	join.conditions.back() = condition(ExpressionType::COMPARE_EQUAL);
	join.conditions.push_back(condition(ExpressionType::COMPARE_EQUAL));
	CHECK_FALSE(NativeAdmission::IsSupported(join, NativePhysicalImplementation::HASH_JOIN, 2));
	join.conditions.pop_back();
	join.conditions.pop_back();
	join.duplicate_eliminated_columns.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))));
	CHECK_FALSE(NativeAdmission::IsSupported(join, NativePhysicalImplementation::HASH_JOIN, 2));
}

TEST_CASE("CBO singleton preparation does not turn an empty preserving join into a cross product",
          "[cbo][cbo_client][cbo_a54_correlated_client]") {
	DuckDB db(nullptr);
	Connection con(db);
	LogicalComparisonJoin join(JoinType::LEFT);
	join.children.push_back(make_uniq<LogicalDummyScan>(TableIndex(1)));
	join.children.push_back(
	    make_uniq<LogicalEmptyResult>(vector<LogicalType> {LogicalType::INTEGER},
	                                  vector<ColumnBinding> {ColumnBinding(TableIndex(2), ProjectionIndex(0))}));
	join.ResolveOperatorTypes();
	CHECK_FALSE(CostBasedOptimizer::CanOptimize(*con.context, join));
	auto grouped = make_uniq<LogicalAggregate>(TableIndex(2), TableIndex(4), vector<unique_ptr<Expression>> {});
	grouped->groups.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(1)));
	grouped->children.push_back(std::move(join.children[1]));
	join.children[1] = std::move(grouped);
	join.ResolveOperatorTypes();
	CHECK_FALSE(CostBasedOptimizer::CanOptimize(*con.context, join));
}

TEST_CASE("CBO correlated quantified MARK plans keep per-group empty and NULL semantics",
          "[cbo][cbo_client][cbo_a54_quantified_client]") {
	const auto quota = GENERATE(0, 300000);
	const auto threads = GENERATE(1, 2);
	const auto kind = GENERATE(0, 1, 2, 3);
	CAPTURE(quota, threads, kind);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(threads)));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cc_quant_outer(id INTEGER,k INTEGER,v INTEGER); "
	                          "INSERT INTO cc_quant_outer VALUES(1,1,10),(2,1,20),(3,2,10),(4,3,10),"
	                          "(5,4,NULL),(6,5,NULL),(7,NULL,7),(8,6,1),(9,1,NULL); "
	                          "CREATE TABLE cc_quant_inner(k INTEGER,v INTEGER); "
	                          "INSERT INTO cc_quant_inner VALUES(1,10),(1,NULL),(2,NULL),(5,5),(NULL,7),(6,2),(6,3)"));
	const string predicates[] = {"o.v = ANY", "o.v NOT IN", "o.v < ALL", "o.v <> ANY"};
	const string values[] = {"(1,true),(2,NULL),(3,NULL),(4,false),(5,false),(6,NULL),(7,false),(8,false),(9,NULL)",
	                         "(1,false),(2,NULL),(3,NULL),(4,true),(5,true),(6,NULL),(7,true),(8,true),(9,NULL)",
	                         "(1,false),(2,false),(3,NULL),(4,true),(5,true),(6,NULL),(7,true),(8,true),(9,NULL)",
	                         "(1,NULL),(2,true),(3,NULL),(4,false),(5,false),(6,NULL),(7,false),(8,true),(9,NULL)"};
	const auto sql = "SELECT o.id," + predicates[kind] +
	                 " (SELECT i.v FROM cc_quant_inner i WHERE i.k=o.k) m FROM cc_quant_outer o ORDER BY o.id";
	auto expected = con.Query("SELECT * FROM (VALUES " + values[kind] + ") t(id,m) ORDER BY id");
	REQUIRE_NO_FAIL(*expected);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET debug_cbo_budget=" + std::to_string(quota)));
	vector<PhysicalOperatorType> expected_operators;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		INFO(planner.plan->ToString());
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
		REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
		CostBasedOptimizerOptions options;
		options.optional_work_limit = quota;
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(planner.plan));
		REQUIRE(physical);
		CHECK(optimizer.GetInfo().physical_built);
		CHECK(optimizer.GetInfo().had_incumbent);
		expected_operators = ClientPhysicalSequence(physical->Root());
	}
	con.Commit();
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	REQUIRE(prepared->GetStatementProperties().always_require_rebind);
	idx_t collections = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		CHECK(ClientPhysicalSequence(data.physical_plan->Root()) == expected_operators);
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		CHECK(result->GetTypes() == expected->GetTypes());
		CHECK(result->GetNames() == expected->GetNames());
		REQUIRE(result->Collection().Count() == 9);
		for (idx_t row = 0; row < 9; row++) {
			for (idx_t col = 0; col < 2; col++) {
				CHECK(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                             expected->Collection().GetValue(col, row)));
			}
		}
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 3);
}

namespace {
void ClientDistinctData(Connection &con, idx_t threads) {
	REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(threads) +
	                          "; CREATE TABLE cc_distinct(k INTEGER,v INTEGER,s VARCHAR,l INTEGER[]); "
	                          "INSERT INTO cc_distinct VALUES "
	                          "(1,10,'a',[1,NULL]),(1,10,'a',[1,NULL]),(1,30,'A',[2]),"
	                          "(2,20,'b',[]),(2,NULL,'B',NULL),(NULL,40,NULL,[NULL]),(NULL,50,NULL,[NULL])"));
}

void ClientDistinctRows(QueryResult &result, QueryResult &expected, bool ordered = true, int64_t sequence_offset = 0) {
	REQUIRE_NO_FAIL(result);
	REQUIRE(result.GetTypes() == expected.GetTypes());
	REQUIRE(result.GetNames() == expected.GetNames());
	REQUIRE(result.Collection().Count() == expected.Collection().Count());
	vector<bool> seen(expected.Collection().Count(), false);
	for (idx_t row = 0; row < result.Collection().Count(); row++) {
		bool found = false;
		for (idx_t target = 0; target < expected.Collection().Count(); target++) {
			if (seen[target] || (ordered && target != row)) {
				continue;
			}
			bool equal = true;
			for (idx_t col = 0; col < result.ColumnCount(); col++) {
				auto expected_value = expected.Collection().GetValue(col, target);
				if (sequence_offset && col == 1) {
					expected_value = Value::BIGINT(expected_value.GetValue<int64_t>() + sequence_offset);
				}
				equal = equal && Value::NotDistinctFrom(result.Collection().GetValue(col, row), expected_value);
			}
			if (equal) {
				seen[target] = found = true;
				break;
			}
		}
		REQUIRE(found);
	}
}
} // namespace

TEST_CASE("CBO DISTINCT follows the native binder aggregate and FIRST preparation",
          "[cbo][cbo_client][cbo_a5_distinct_entry]") {
	const auto quota = GENERATE(0, 300000);
	const auto kind = GENERATE(0, 1, 2, 3, 4, 5, 6);
	CAPTURE(quota, kind);
	DuckDB db(nullptr);
	Connection con(db);
	ClientDistinctData(con, kind == 4 || kind == 6 ? 1 : 2);
	const vector<string> queries {
	    "SELECT DISTINCT k,l FROM cc_distinct ORDER BY k NULLS LAST,l NULLS LAST",
	    "SELECT DISTINCT ON(k) k,v,s FROM cc_distinct ORDER BY k NULLS LAST,v DESC NULLS FIRST",
	    "SELECT k,v FROM (SELECT DISTINCT ON(k%2) k,v FROM cc_distinct "
	    "ORDER BY k%2 NULLS LAST,k DESC NULLS LAST,v DESC NULLS LAST) q ORDER BY k NULLS LAST",
	    "SELECT v FROM (SELECT DISTINCT ON(s COLLATE NOCASE) v FROM cc_distinct "
	    "ORDER BY s COLLATE NOCASE,v DESC NULLS LAST) q ORDER BY v",
	    "SELECT k,v FROM (SELECT DISTINCT ON(k) k,v FROM "
	    "(SELECT k,v FROM cc_distinct ORDER BY v DESC NULLS LAST) t) q ORDER BY k NULLS LAST",
	    "SELECT DISTINCT k,l FROM cc_distinct WHERE false ORDER BY k NULLS LAST,l NULLS LAST",
	    "SELECT DISTINCT ON(k) k,nextval('cc_distinct_seq') n FROM cc_distinct "
	    "ORDER BY k NULLS LAST,v DESC NULLS LAST"};
	const vector<string> oracles {"SELECT k::INTEGER k,l::INTEGER[] l FROM (VALUES (1,[1,NULL]),(1,[2]),"
	                              "(2,[]),(2,NULL),(NULL,[NULL])) t(k,l) ORDER BY k NULLS LAST,l NULLS LAST",
	                              "SELECT * FROM (VALUES (1,30,'A'),(2,NULL,'B'),(NULL,50,NULL)) t(k,v,s)",
	                              "SELECT * FROM (VALUES (1,30),(2,20),(NULL,50)) t(k,v)",
	                              "SELECT * FROM (VALUES (20),(30),(50)) t(v)",
	                              "SELECT * FROM (VALUES (1,30),(2,20),(NULL,50)) t(k,v)",
	                              "SELECT NULL::INTEGER k,NULL::INTEGER[] l WHERE false",
	                              "SELECT * FROM (VALUES (1,4::BIGINT),(2,5::BIGINT),(NULL,8::BIGINT)) t(k,n)"};
	if (kind == 6) {
		REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE cc_distinct_seq; SELECT nextval('cc_distinct_seq')"));
	}
	auto expected = con.Query(oracles[kind]);
	REQUIRE_NO_FAIL(*expected);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET debug_cbo_budget=" + std::to_string(quota)));
	vector<PhysicalOperatorType> operators;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(queries[kind]);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		idx_t aggregates = 0;
		idx_t preserves_input = 0;
		vector<reference<LogicalOperator>> pending {*planner.plan};
		while (!pending.empty()) {
			auto &op = pending.back().get();
			pending.pop_back();
			REQUIRE(op.type != LogicalOperatorType::LOGICAL_DISTINCT);
			if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				aggregates++;
				preserves_input += op.Cast<LogicalAggregate>().preserve_input_order;
			}
			for (auto &child : op.children) {
				pending.emplace_back(*child);
			}
		}
		REQUIRE(aggregates == 1);
		REQUIRE(preserves_input == (kind == 4 ? 1 : 0));
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
		REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
		CostBasedOptimizerOptions options;
		options.optional_work_limit = quota;
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(planner.plan));
		REQUIRE(physical);
		REQUIRE(optimizer.GetInfo().had_incumbent);
		REQUIRE(optimizer.GetInfo().physical_built);
		operators = ClientPhysicalSequence(physical->Root());
	}
	con.Commit();
	if (kind == 6) {
		auto current = con.Query("SELECT currval('cc_distinct_seq')");
		REQUIRE_NO_FAIL(*current);
		REQUIRE(current->Collection().GetValue(0, 0) == Value::BIGINT(1));
	}
	auto prepared = con.Prepare(queries[kind]);
	REQUIRE_FALSE(prepared->HasError());
	REQUIRE(prepared->GetStatementProperties().always_require_rebind);
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		REQUIRE(ClientPhysicalSequence(data.physical_plan->Root()) == operators);
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto result = prepared->Execute();
		ClientDistinctRows(*result, *expected, true, kind == 6 ? int64_t(7 * repeat) : 0);
	}
	config.get_result_collector = nullptr;
	REQUIRE(collections == 3);
	if (kind == 6) {
		auto current = con.Query("SELECT currval('cc_distinct_seq')");
		REQUIRE_NO_FAIL(*current);
		REQUIRE(current->Collection().GetValue(0, 0) == Value::BIGINT(22));
	}
}

TEST_CASE("CBO prepares valid legacy DISTINCT logical inputs before admission",
          "[cbo][cbo_client][cbo_a5_distinct_legacy]") {
	const auto quota = GENERATE(0, 300000);
	const auto kind = GENERATE(0, 1, 2, 3, 4, 5);
	const auto positional = GENERATE(false, true);
	CAPTURE(quota, kind, positional);
	DuckDB db(nullptr);
	Connection con(db);
	ClientDistinctData(con, 1);
	auto legacy = [&]() {
		unique_ptr<LogicalOperator> result;
		con.context->RunFunctionInTransaction([&]() {
			Parser parser(*con.context);
			parser.ParseQuery(kind == 0   ? "SELECT k,l FROM cc_distinct"
			                  : kind == 2 ? "SELECT k,v FROM cc_distinct ORDER BY v DESC NULLS LAST"
			                  : kind == 4 ? "SELECT a.k,a.v,b.v FROM cc_distinct a "
			                                "JOIN cc_distinct b ON a.k=b.k"
			                              : "SELECT k,v FROM cc_distinct");
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			planner.plan->ResolveOperatorTypes();
			auto wrap = [&](unique_ptr<LogicalOperator> child) {
				auto bindings = child->GetColumnBindings();
				auto types = child->types;
				auto key = [&](idx_t col) -> unique_ptr<Expression> {
					unique_ptr<Expression> expr;
					if (positional) {
						expr = make_uniq<BoundReferenceExpression>(types[col], col);
					} else {
						expr = make_uniq<BoundColumnRefExpression>(types[col], bindings[col]);
					}
					if (kind == 5) {
						return BoundCastExpression::AddCastToType(*con.context, std::move(expr), LogicalType::BIGINT);
					}
					return expr;
				};
				auto distinct =
				    make_uniq<LogicalDistinct>(kind == 0 ? DistinctType::DISTINCT : DistinctType::DISTINCT_ON);
				for (idx_t col = 0; col < (kind == 0 ? bindings.size() : 1); col++) {
					distinct->distinct_targets.push_back(key(col));
				}
				if (kind == 1 || kind == 3 || kind == 4 || kind == 5) {
					distinct->order_by = make_uniq<BoundOrderModifier>();
					distinct->order_by->orders.emplace_back(OrderType::DESCENDING, OrderByNullType::NULLS_FIRST,
					                                        key(1));
				}
				distinct->children.push_back(std::move(child));
				distinct->ResolveOperatorTypes();
				return distinct;
			};
			if (kind == 4) {
				auto join = ClientFindLogicalType(*planner.plan, LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
				REQUIRE(join);
				join->children[0] = wrap(std::move(join->children[0]));
				result = std::move(planner.plan);
			} else {
				result = wrap(std::move(planner.plan));
				if (kind == 3) {
					auto bindings = result->GetColumnBindings();
					auto filter = make_uniq<LogicalFilter>(BoundComparisonExpression::Create(
					    ExpressionType::COMPARE_GREATERTHAN,
					    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, bindings[1]),
					    make_uniq<BoundConstantExpression>(Value::INTEGER(20))));
					filter->children.push_back(std::move(result));
					vector<unique_ptr<Expression>> expressions;
					expressions.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, bindings[1]));
					expressions.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, bindings[0]));
					auto projection =
					    make_uniq<LogicalProjection>(planner.binder->GenerateTableIndex(), std::move(expressions));
					projection->children.push_back(std::move(filter));
					projection->ResolveOperatorTypes();
					result = std::move(projection);
				}
			}
		});
		return result;
	};
	const vector<string> oracles {
	    "SELECT k::INTEGER col0,l::INTEGER[] col1 FROM (VALUES (1,[1,NULL]),(1,[2]),"
	    "(2,[]),(2,NULL),(NULL,[NULL])) t(k,l)",
	    "SELECT * FROM (VALUES (1,30),(2,NULL),(NULL,50)) t(col0,col1)",
	    "SELECT * FROM (VALUES (1,30),(2,20),(NULL,50)) t(col0,col1)",
	    "SELECT * FROM (VALUES (30,1),(50,NULL)) t(col0,col1)",
	    "SELECT * FROM (VALUES (1,30,10),(1,30,10),(1,30,30),(2,NULL,20),(2,NULL,NULL)) t(col0,col1,col2)"};
	auto expected = con.Query(oracles[kind == 5 ? 1 : kind]);
	REQUIRE_NO_FAIL(*expected);
	auto control = con.Query(make_uniq<LogicalPlanStatement>(legacy()));
	ClientDistinctRows(*control, *expected, false);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET debug_cbo_budget=" + std::to_string(quota)));
	vector<PhysicalOperatorType> operators;
	con.BeginTransaction();
	{
		Planner planner(*con.context);
		planner.CreatePlan(make_uniq<LogicalPlanStatement>(legacy()));
		INFO(planner.plan->ToString());
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
		REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
		idx_t aggregates = 0;
		idx_t preserves_input = 0;
		vector<reference<LogicalOperator>> pending {*planner.plan};
		while (!pending.empty()) {
			auto &op = pending.back().get();
			pending.pop_back();
			REQUIRE(op.type != LogicalOperatorType::LOGICAL_DISTINCT);
			if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				aggregates++;
				preserves_input += op.Cast<LogicalAggregate>().preserve_input_order;
			}
			for (auto &child : op.children) {
				pending.emplace_back(*child);
			}
		}
		REQUIRE(aggregates == 1);
		REQUIRE(preserves_input == (kind == 2 ? 1 : 0));
		CostBasedOptimizerOptions options;
		options.optional_work_limit = quota;
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(planner.plan));
		REQUIRE(physical);
		REQUIRE(optimizer.GetInfo().had_incumbent);
		REQUIRE(optimizer.GetInfo().physical_built);
		operators = ClientPhysicalSequence(physical->Root());
	}
	con.Commit();
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		REQUIRE(ClientPhysicalSequence(data.physical_plan->Root()) == operators);
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto result = con.Query(make_uniq<LogicalPlanStatement>(legacy()));
		ClientDistinctRows(*result, *expected, false);
	}
	config.get_result_collector = nullptr;
	REQUIRE(collections == 3);
}

TEST_CASE("Planner rejects invalid positional DISTINCT keys before column pruning", "[cbo][cbo_a5_distinct_legacy]") {
	DuckDB db(nullptr);
	Connection con(db);
	const auto index = GENERATE(0, 1);
	auto distinct = make_uniq<LogicalDistinct>(DistinctType::DISTINCT);
	con.context->RunFunctionInTransaction([&]() {
		Parser parser(*con.context);
		parser.ParseQuery("SELECT 1::INTEGER");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		distinct->children.push_back(std::move(planner.plan));
		distinct->distinct_targets.push_back(
		    make_uniq<BoundReferenceExpression>(index == 0 ? LogicalType::VARCHAR : LogicalType::INTEGER, index));
		distinct->ResolveOperatorTypes();
	});
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(distinct)));
	REQUIRE(result->HasError());
	REQUIRE(result->GetError().find("DISTINCT key does not match its input column") != string::npos);
}

TEST_CASE("CBO evaluates checked equality keys on their own hash join inputs", "[cbo][cbo_client][cbo_checked_keys]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE keys_t(i INTEGER, d DATE)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO keys_t VALUES (1,'2020-01-01'), (2,'2020-01-02'), (NULL,NULL)"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	const string query = "SELECT count(*) FROM keys_t a JOIN keys_t b ON ";
	con.context->RunFunctionInTransaction([&]() {
		for (auto &entry : vector<pair<string, bool>> {{"a.i+1=b.i AND a.d<b.d", true},
		                                               {"a.d+1=b.d AND a.i=b.i", true},
		                                               {"a.i+random()=b.i", false},
		                                               {"__internal_barrier(a.i)+1=b.i", false},
		                                               {"a.i+1<b.i", false}}) {
			CAPTURE(entry.first);
			Parser parser(*con.context);
			parser.ParseQuery(query + entry.first);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			CHECK(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan) == entry.second);
		}
	});
	auto result = con.Query(query + "a.i+1=b.i AND a.d<b.d");
	REQUIRE_NO_FAIL(*result);
	CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(1));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO keys_t VALUES (2147483647,'2020-01-03')"));
	auto overflow = con.Query(query + "a.i=b.i+1");
	REQUIRE(overflow->HasError());
	CHECK(overflow->GetError().find("Overflow") != string::npos);
}

static CostBasedOptimizerInfo
CheckPricedOperators(Connection &con, const string &sql, bool prune,
                     const std::function<void(const LogicalOperator &, const CostContext &)> &visit) {
	CostBasedOptimizerInfo info;
	con.context->RunFunctionInTransaction([&]() {
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.enable_pruning = prune;
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		auto inspect = [&](const Memo &memo, const SearchEngine &engine, const CostContext &winner) {
			CHECK(winner.IsExecutable());
			for (idx_t i = 0; i < engine.GetContextCount(); i++) {
				for (auto &record : engine.GetOptimizationContext(OptimizationContextId(i)).cost_contexts) {
					if (record->IsExecutable()) {
						visit(memo.GetOperatorSnapshot(record->expression).GetOperator(), *record);
					}
				}
			}
		};
		auto selection = optimizer.OptimizePhysicalSelectionForTesting(std::move(planner.plan), inspect);
		auto physical = SealAndTranslate(*con.context, std::move(selection.root));
		REQUIRE(physical);
		info = optimizer.GetInfo();
		REQUIRE(!info.stages.empty());
		CHECK(info.stages.back().had_plan);
		CHECK(info.had_incumbent);
		CHECK(info.optional_work <= options.optional_work_limit);
		CHECK(info.selected_cost <= info.incumbent_cost);
	});
	return info;
}

TEST_CASE("CBO prices CTE reads and partial aggregation for grouped consumers", "[cbo][cbo_cte_pricing]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE orders AS SELECT i, i%100 k FROM range(10000) t(i)"));
	const bool grouped = GENERATE(true, false);
	const bool multiway = GENERATE(true, false);
	CAPTURE(grouped, multiway);
	const string extra = multiway ? " JOIN orders o ON o.i=a.k" : "";
	const string producer = grouped ? "SELECT k, min(i) v FROM orders WHERE i<8000 GROUP BY k"
	                                : "SELECT k, i AS v FROM orders WHERE i<8000";
	const bool prune = GENERATE(false, true);
	CAPTURE(prune);
	const string sql = "WITH a AS (SELECT k, sum(i) v FROM orders WHERE i>1 GROUP BY k), "
	                   "b AS (" +
	                   producer +
	                   ") "
	                   "SELECT a.v, count(*) FROM a JOIN b USING(k)" +
	                   extra + " GROUP BY a.v ORDER BY a.v";
	bool reader = false;
	bool partial = false;
	bool sort = false;
	auto info = CheckPricedOperators(con, sql, prune, [&](const LogicalOperator &op, const CostContext &cost) {
		reader |= op.type == LogicalOperatorType::LOGICAL_CTE_REF;
		sort |= cost.input.operation == CostOperation::SORT;
		if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			for (auto &expr : op.expressions) {
				partial |=
				    expr->Cast<BoundAggregateExpression>().StateExportMode() == AggregateStateExportMode::STATE_EXPORT;
			}
		}
	});
	CHECK(reader);
	CHECK(partial);
	CHECK(sort);
	CHECK(info.selected_cost < info.incumbent_cost);
}

TEST_CASE("CBO continues to price grouped inputs after rewriting a conditional CTE", "[cbo][cbo_cte_case]") {
	const auto disabled = GENERATE(false, true);
	const auto pruning = GENERATE(false, true);
	const auto keep_keys = GENERATE(false, true);
	const auto dominant = GENERATE(false, true);
	const auto mixed = GENERATE(false, true);
	CAPTURE(disabled, dominant, keep_keys, pruning, mixed);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE d AS SELECT i, i%4 g FROM range(100) t(i); "
	                          "CREATE TABLE f AS SELECT i%100 k, i v FROM range(200000) t(i); ANALYZE"));
	if (disabled) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='case_to_filter_aggregate'"));
	} else if (keep_keys) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='column_lifetime'"));
	}
	const string other = dominant ? "100" : "50000000";
	const string extra = mixed ? "sum(v) t, " : "";
	const string sql = "WITH a AS MATERIALIZED (SELECT i%4 g, sum(i) s FROM range(" + other +
	                   ") t(i) GROUP BY 1), "
	                   "b AS MATERIALIZED (SELECT g, " +
	                   extra +
	                   "sum(CASE WHEN v>10 THEN 1 ELSE 0 END) n "
	                   "FROM f JOIN d ON k=i GROUP BY g) SELECT * FROM a JOIN b USING(g)";
	con.context->RunFunctionInTransaction([&]() {
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.enable_pruning = pruning;
		if (mixed) {
			options.optional_work_limit = keep_keys ? 37500 : 51304;
		}
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		auto plan = optimizer.Optimize(std::move(planner.plan));
		const auto &info = optimizer.GetInfo();
		CHECK(info.optional_work <= options.optional_work_limit);
		CHECK(info.outcome != SearchOutcome::COST_THRESHOLD_WITH_PLAN);
		if (dominant && !disabled) {
			CHECK(info.selected_cost < info.incumbent_cost);
			for (const auto &stage : info.stages) {
				if (stage.had_plan) {
					CHECK(info.selected_cost <= stage.best_cost);
				}
			}
			vector<reference<const PhysicalOperator>> pending {plan->Root()};
			idx_t producers = 0;
			while (!pending.empty()) {
				auto &node = pending.back().get();
				pending.pop_back();
				if (node.type == PhysicalOperatorType::HASH_JOIN && node.children.size() == 2 &&
				    (node.children[0].get().type == PhysicalOperatorType::TABLE_SCAN ||
				     node.children[1].get().type == PhysicalOperatorType::TABLE_SCAN)) {
					if (!mixed) {
						CHECK(node.types.size() == (keep_keys ? 4 : 2));
					}
					auto partial = ClientPhysicalCount(node, PhysicalOperatorType::HASH_GROUP_BY) +
					               ClientPhysicalCount(node, PhysicalOperatorType::PERFECT_HASH_GROUP_BY);
					CHECK(partial == 1);
					producers++;
				}
				for (auto &child : node.children) {
					pending.emplace_back(child.get());
				}
			}
			CHECK(producers == 1);
		}
	});
}

TEST_CASE("CBO keeps cheaper CTE hash builds through further exploration", "[cbo][cbo_cte_build]") {
	const auto shape = GENERATE(0, 1, 2);
	const auto pruning = GENERATE(false, true);
	CAPTURE(shape, pruning);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	for (bool disabled : {false, true}) {
		if (disabled) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='build_side_probe_side'"));
		}
		con.context->RunFunctionInTransaction([&]() {
			Parser parser(*con.context);
			const string consumer =
			    shape == 1 ? "SELECT count(*) FROM b JOIN a ON b.i=a.i WHERE b.i+a.i>2" : "SELECT count(*) FROM b";
			const string suffix =
			    shape == 2 ? " SELECT t.i,count(*) FROM range(100) t(i) JOIN a ON t.i=a.i JOIN range(1000000) u(i) ON "
			                 "t.i=u.i GROUP BY t.i"
			               : ", b AS MATERIALIZED (SELECT a.i FROM a JOIN range(1000000) t(i) ON t.i=a.i) " + consumer;
			parser.ParseQuery("WITH a AS MATERIALIZED (SELECT i FROM range(10) t(i))" + suffix);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			CostBasedOptimizerOptions options;
			options.enable_pruning = pruning;
			CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
			auto plan = optimizer.Optimize(std::move(planner.plan));
			auto &info = optimizer.GetInfo();
			CHECK(info.optional_work <= options.optional_work_limit);
			CHECK(info.outcome != SearchOutcome::COST_THRESHOLD_WITH_PLAN);
			if (!disabled) {
				CHECK(info.selected_cost < info.incumbent_cost);
				CHECK(info.selected_join_alternatives > 0);
			}
		});
	}
}

TEST_CASE("CBO keeps join alternatives competitive after pricing a CTE consumer TopN", "[cbo][cbo_cte_sort]") {
	const bool reverse_build = GENERATE(false, true);
	const bool disabled = GENERATE(false, true);
	const bool pruning = GENERATE(false, true);
	CAPTURE(reverse_build, disabled, pruning);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	if (disabled) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='top_n'"));
	}
	const string input =
	    reverse_build ? "a JOIN range(100000) x(i) ON a.i=x.i" : "range(30000000) x(i) LEFT JOIN a ON x.i=a.i";
	con.context->RunFunctionInTransaction([&]() {
		Parser parser(*con.context);
		parser.ParseQuery("WITH a AS MATERIALIZED (SELECT i FROM range(10) t(i)), "
		                  "b AS MATERIALIZED (SELECT i FROM range(12) t(i)) "
		                  "SELECT x.i,a.i,b.i FROM " +
		                  input + " LEFT JOIN b ON x.i=b.i ORDER BY a.i,x.i LIMIT 20");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.enable_pruning = pruning;
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		auto plan = optimizer.Optimize(std::move(planner.plan));
		const auto &info = optimizer.GetInfo();
		CHECK(info.optional_work <= options.optional_work_limit);
		CHECK(info.outcome != SearchOutcome::COST_THRESHOLD_WITH_PLAN);
		vector<reference<const PhysicalOperator>> pending {plan->Root()};
		bool top_n = false;
		while (!pending.empty()) {
			auto &node = pending.back().get();
			pending.pop_back();
			top_n |= node.type == PhysicalOperatorType::TOP_N;
			for (auto &child : node.children) {
				pending.emplace_back(child.get());
			}
		}
		CHECK(top_n == !disabled);
		if (!disabled) {
			CHECK(info.selected_cost < info.incumbent_cost);
			if (reverse_build) {
				CHECK(info.selected_join_alternatives > 0);
			}
		}
	});
}

TEST_CASE("CBO estimates grouped extrema against the source key domain", "[cbo][cbo_extrema_domain]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE fact AS SELECT i%10 k,i id,i%100 bucket FROM range(10000) t(i)"));
	con.context->RunFunctionInTransaction([&]() {
		auto estimate = [&](string expression) {
			Parser parser(*con.context);
			parser.ParseQuery("SELECT * FROM (SELECT k," + expression +
			                  " v FROM fact GROUP BY k) d JOIN fact f ON d.v=f." +
			                  (expression == "min(bucket)" ? "bucket" : "id"));
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			CostBasedOptimizerOptions options;
			options.stages = vector<SearchStage> {{SearchStageId(0), vector<RuleId> {}}};
			CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
			double rows = 0;
			optimizer.OptimizePhysicalSelectionForTesting(
			    std::move(planner.plan), [&](const Memo &, const SearchEngine &, const CostContext &best) {
				    rows = best.input.output.local_rows;
			    });
			return rows;
		};
		auto rows = estimate("min(id)");
		CHECK(rows > 0);
		CHECK(rows < 100);
		CHECK(estimate("max(id)") == rows);
		CHECK(estimate("min(bucket)") > rows);
		CHECK(estimate("sum(id)") == 10000);
	});
}

TEST_CASE("CBO estimates comparison joins from proven key ranges", "[cbo][cbo_filter_stage][cbo_join_key_ranges]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE zeros AS SELECT 0::BIGINT k FROM range(11)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ones AS SELECT 1::BIGINT k FROM range(13)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE mixed AS SELECT CASE WHEN i%2=0 THEN 0::BIGINT END k FROM range(13) t(i)"));
	con.context->RunFunctionInTransaction([&]() {
		auto estimate = [&](const string &left, const string &right, const string &op = "=") {
			Parser parser(*con.context);
			parser.ParseQuery("SELECT * FROM " + left + " l JOIN " + right + " r ON l.k " + op + " r.k");
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			CostBasedOptimizerOptions options;
			options.optional_work_limit = 0;
			CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
			optional_idx rows;
			optimizer.OptimizePhysicalSelectionForTesting(
			    std::move(planner.plan), [&](const Memo &, const SearchEngine &, const CostContext &best) {
				    rows = best.statistics->estimated_rows;
			    });
			return rows.GetIndex();
		};
		const string constant = "(SELECT 0::BIGINT k FROM range(7))";
		CHECK(estimate(constant, constant) == 49);
		CHECK(estimate("zeros", constant) == 77);
		CHECK(estimate(constant, "zeros") == 77);
		CHECK(estimate("zeros", "ones") == 0);
		CHECK(estimate("mixed", "ones") == 0);
		const string nulls = "(SELECT NULL::BIGINT k FROM range(7))";
		CHECK(estimate("zeros", nulls) == 0);
		CHECK(estimate("zeros", "ones", "<") == 143);
		CHECK(estimate("ones", "zeros", "<=") == 0);
		CHECK(estimate("mixed", "ones", ">=") == 0);
		CHECK(estimate("zeros", "zeros", "<>") == 0);
		CHECK(estimate("zeros", "zeros", "IS NOT DISTINCT FROM") == 121);
		CHECK(estimate(nulls, nulls, "IS NOT DISTINCT FROM") == 49);
		CHECK(estimate(nulls, nulls, "IS DISTINCT FROM") == 0);
		CHECK(estimate(nulls, "ones", "IS DISTINCT FROM") == 91);
		CHECK(estimate("mixed", "ones", "IS DISTINCT FROM") == 169);
		CHECK(estimate("mixed", "ones", "<>") < 169);
		CHECK(estimate("mixed", "mixed", "IS NOT DISTINCT FROM") < 169);
		auto nullable = estimate("zeros", "mixed");
		CHECK(nullable > 0);
		CHECK(nullable < 143);
	});
}

TEST_CASE("CBO estimates retained dimension keys in either join orientation", "[cbo][cbo_filter_stage]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE fact AS SELECT i%10 k FROM range(10000) t(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE wider AS SELECT i%20 k FROM range(10000) t(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE shifted AS SELECT i%20+5 k FROM range(10000) t(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE dim AS SELECT i k, i%2 flag FROM range(10) t(i)"));
	con.context->RunFunctionInTransaction([&]() {
		auto estimate = [&](string input) {
			Parser parser(*con.context);
			parser.ParseQuery("SELECT * FROM " + input + " ON dim.k=fact.k");
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			CostBasedOptimizerOptions options;
			options.stages = vector<SearchStage> {{SearchStageId(0), vector<RuleId> {}}};
			CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
			double rows = 0;
			optimizer.OptimizePhysicalSelectionForTesting(
			    std::move(planner.plan), [&](const Memo &, const SearchEngine &, const CostContext &best) {
				    rows = best.input.output.local_rows;
			    });
			return rows;
		};
		const string filtered = "(SELECT * FROM dim WHERE flag=1) dim";
		CHECK(estimate("fact JOIN dim") == 10000);
		auto rows = estimate("fact JOIN " + filtered);
		CHECK(rows > 0);
		CHECK(rows < 10000);
		CHECK(estimate(filtered + " JOIN fact") == rows);
		CHECK(estimate("wider fact JOIN " + filtered) == rows / 2);
		CHECK(estimate(filtered + " JOIN wider fact") == rows / 2);
		CHECK(estimate("shifted fact JOIN " + filtered) == 10000);
	});
}

TEST_CASE("CBO preserves floating sums over unmatched rows under limited search", "[cbo][cbo_outer_float_order]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto observed = PlanningObservation::Register(*con.context);
	string sql, bound, order;
	idx_t quota;
	SECTION("range join") {
		quota = GENERATE(512, 1024, 2048);
		REQUIRE_NO_FAIL(
		    con.Query("CREATE TABLE l AS SELECT i,(i*79)%3000 k,i%7 j,(i%37)*0.1::DOUBLE v FROM range(3000)t(i);"
		              "CREATE TABLE r AS SELECT i%3000 k,i%9 j FROM range(301)t(i)"));
		bound = "4870.2";
		sql = "SELECT count(r.k),sum(l.v),count(*) FROM l LEFT JOIN r ON l.k<r.k WHERE r.k IS NULL";
	}
	SECTION("duplicate equality matches") {
		quota = 37500;
		REQUIRE_NO_FAIL(
		    con.Query("CREATE TABLE l AS SELECT i,(i*79)%513 k,i%7 j,(i%37)*0.1::DOUBLE v FROM range(513)t(i);"
		              "CREATE TABLE r AS SELECT (i%513)*2 k,i%9 j FROM range(4096)t(i)"));
		bound = "120.49999999999999";
		order = " ORDER BY l.j";
		sql = "SELECT count(r.k),sum(l.v),count(*) FROM l LEFT JOIN r ON l.k=r.k WHERE r.k IS NULL GROUP BY l.j";
	}
	CAPTURE(quota);
	REQUIRE_NO_FAIL(con.Query("SET debug_cbo_budget=" + to_string(quota)));
	vector<string> suffixes {"", " HAVING sum(l.v)>=", " HAVING sum(l.v)<"};
	for (const auto &suffix : suffixes) {
		auto query = sql + (suffix.empty() ? suffix : suffix + bound + "::DOUBLE") + order;
		CAPTURE(query);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		auto reference = con.Query(query);
		REQUIRE_NO_FAIL(*reference);
		REQUIRE(observed->path == PlanningPath::NATIVE);
		for (bool cbo : {false, true, true}) {
			REQUIRE_NO_FAIL(con.Query(cbo ? "SET debug_enable_cbo=true" : "SET debug_enable_cbo=false"));
			auto result = con.Query(query);
			REQUIRE_NO_FAIL(*result);
			REQUIRE(observed->path == (cbo ? PlanningPath::CBO : PlanningPath::NATIVE));
			REQUIRE(result->GetTypes() == reference->GetTypes());
			auto &actual = result->Collection();
			auto &expected = reference->Collection();
			REQUIRE(actual.Count() == expected.Count());
			for (idx_t row = 0; row < expected.Count(); row++) {
				for (idx_t col = 0; col < reference->ColumnCount(); col++) {
					CHECK(actual.GetValue(col, row) == expected.GetValue(col, row));
				}
			}
		}
	}
}

TEST_CASE("CBO recosts a winning implementation after exploration invalidates the incumbent",
          "[cbo][cbo_incumbent_rebind]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE items AS SELECT i, i%4 g FROM range(100) t(i); ANALYZE"));
	const auto quota = GENERATE(4096, 8192);
	const bool capped_final_stage = GENERATE(false, true);
	const bool pruning = GENERATE(false, true);
	CAPTURE(quota, pruning, capped_final_stage);
	con.context->RunFunctionInTransaction([&]() {
		Parser parser(*con.context);
		parser.ParseQuery("SELECT a.i, count(b.i) FROM items a LEFT JOIN items b ON a.i=b.i "
		                  "WHERE b.i IS NULL OR b.i<0 GROUP BY a.i ORDER BY a.i");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.optional_work_limit = quota;
		options.enable_pruning = pruning;
		if (capped_final_stage) {
			options.stages =
			    vector<SearchStage> {{SearchStageId(7), vector<RuleId> {}, 512}, {SearchStageId(19), nullopt, 512}};
		}
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		optimizer.OptimizePhysicalSelectionForTesting(
		    std::move(planner.plan), [&](const Memo &, const SearchEngine &engine, const CostContext &best) {
			    REQUIRE(best.IsExecutable());
			    REQUIRE_FALSE(engine.GetStageResults().empty());
			    if (capped_final_stage) {
				    REQUIRE(engine.GetStageResults().size() == 2);
				    CHECK(engine.GetStageResults().back().result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
			    }
			    auto &first = engine.GetStageResults().front().result.best;
			    REQUIRE(first);
			    REQUIRE_FALSE(first->cost.deferred_admission);
			    CHECK_FALSE(best.cost.deferred_admission);
			    CHECK(best.cost.total <= first->cost.total);
			    CHECK(best.cost.peak_memory_bytes <= first->cost.peak_memory_bytes);
		    });
		CHECK(optimizer.GetInfo().optional_work <= options.optional_work_limit);
	});
}

TEST_CASE("CBO prices both join orientations after simplifying filtered outer aggregates", "[cbo][cbo_small_outer]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE small_input AS SELECT i, i%3 j FROM range(1000) t(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE large_input AS SELECT i, i%3 j FROM range(10000) t(i)"));
	const auto bound = GENERATE(0, 5);
	con.context->RunFunctionInTransaction([&]() {
		auto check = [&](const string &table, const string &group, const string &predicate, bool inner,
		                 bool distinct = false, const string &condition = "a.i=b.i", const string &extra = "") {
			CAPTURE(bound, table, group, predicate, distinct, condition, extra);
			Parser parser(*con.context);
			const string argument = distinct ? "DISTINCT b.i" : "b.i";
			parser.ParseQuery("SELECT count(" + argument + ")" + extra + " FROM small_input a LEFT JOIN " + table +
			                  " b ON " + condition + " WHERE " + predicate + " " + group);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			CostBasedOptimizerOptions options;
			if (distinct) {
				options.stages = vector<SearchStage> {{SearchStageId(0), vector<RuleId> {}}, {SearchStageId(1)}};
			}
			CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
			unordered_set<JoinType> priced;
			optimizer.OptimizePhysicalSelectionForTesting(
			    std::move(planner.plan), [&](const Memo &memo, const SearchEngine &engine, const CostContext &best) {
				    CHECK(best.IsExecutable());
				    for (idx_t i = 0; i < engine.GetContextCount(); i++) {
					    for (auto &record : engine.GetOptimizationContext(OptimizationContextId(i)).cost_contexts) {
						    auto &op = memo.GetOperatorSnapshot(record->expression).GetOperator();
						    if (record->IsExecutable() && op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
							    priced.insert(op.Cast<LogicalComparisonJoin>().join_type);
						    }
					    }
				    }
			    });
			// When no key satisfies the comparison, only unmatched rows survive.
			CHECK(priced.count(bound ? JoinType::LEFT : JoinType::ANTI));
			CHECK(priced.count(bound ? JoinType::RIGHT : JoinType::RIGHT_ANTI));
			CHECK(priced.count(JoinType::INNER) == inner);
			const auto &info = optimizer.GetInfo();
			REQUIRE(!info.stages.empty());
			CHECK(info.stages.back().had_plan);
			CHECK(info.had_incumbent);
			CHECK(info.selected_cost <= info.incumbent_cost);
			CHECK(info.optional_work <= options.optional_work_limit);
		};
		const auto predicate = "b.i IS NULL OR b.i<" + to_string(bound);
		check("small_input", "GROUP BY a.i", predicate, false);
		check("small_input", "", predicate, bound > 0);
		check("large_input", "", predicate, bound > 0);
		if (bound) {
			check("small_input", "", predicate, true, true);
			check("small_input", "", predicate, true, true, "a.i=b.i", ",count(b.i)");
			check("small_input", "", predicate, true, true, "a.i=b.i", ",count(b.j)");
			check("small_input", "", predicate, true, true, "a.i=b.i", ",count(sign(b.i))");
			check("small_input", "", predicate, true, true, "a.i=b.i", ",count(lower(b.j::VARCHAR))");
			check("small_input", "", predicate, false, true, "a.i=b.i", ",count(coalesce(b.j, 0))");
			check("small_input", "", predicate, false, true, "a.i=b.i", ",count(b.i::TINYINT)");
			check("small_input", "", predicate, false, true, "a.i=b.i", ",count(sign(a.i))");
			check("small_input", "", "b.j IS NULL OR b.j<5", true, true, "a.i=b.i", ",count(b.j) FILTER (WHERE a.j=1)");
			check("small_input", "", predicate, true, true, "a.i=b.i", ",count(b.i) FILTER (WHERE a.j=b.j)");
			check("small_input", "", predicate, false, true, "a.i=b.i", ",count(b.i) FILTER (WHERE random()>0.5)");
			check("small_input", "", predicate, false, true, "a.i=b.i", ",count(b.i) FILTER (WHERE a.i::TINYINT>1)");
			check("small_input", "", predicate, false, true, "a.i=b.i", ",count(a.i)");
			check("small_input", "", predicate, true, false, "a.i=b.i AND a.j=b.j");
			check("small_input", "", predicate, true, false, "a.i<b.i");
			check("small_input", "", predicate, true, true, "a.i<>b.i", ",count(b.j)");
			check("small_input", "", predicate, true, false, "a.i=b.i AND a.j<b.j");
			check("small_input", "", predicate, false, false, "a.i<b.i", ",count(a.j)");
			check("small_input", "", predicate, true, false, "a.j IS NOT DISTINCT FROM b.j AND a.i=b.i");
			check("small_input", "", predicate, true, true, "a.j=b.j AND a.i IS NOT DISTINCT FROM b.i", ",count(b.j)");
			check("small_input", "", predicate, false, false, "a.j IS NOT DISTINCT FROM b.j AND a.i=b.i",
			      ",count(a.j)");
			check("small_input", "", predicate, false, true, "a.i IS NOT DISTINCT FROM b.i", ",count(b.j)");
			check("large_input", "", predicate, true, true, "b.j=a.j AND b.i=a.i");
			check("large_input", "GROUP BY a.i", predicate, false, false, "a.i=b.i AND a.j=b.j");
			check("large_input", "", "coalesce(b.i, 0)<5", true, true);
			check("large_input", "GROUP BY a.i", predicate, false, true);
			check("large_input", "", "b.i<5 OR b.i IS NOT DISTINCT FROM NULL", true);
			check("large_input", "", "b.i<5 OR b.i IS NULL OR b.i<5", true);
			check("large_input", "", "coalesce(b.i, 0)<5", true);
			check("large_input", "", "CASE WHEN b.i IS NULL THEN true ELSE b.i<5 END", true);
		}
	});
}

TEST_CASE("CBO prices compressed and uncompressed orders over joins across limit boundaries", "[cbo][cbo_join_topn]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE f AS SELECT i, i%13 k FROM range(10000) t(i)"));
	auto disabled = GENERATE(false, true);
	if (disabled) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='top_n'"));
	}
	con.context->RunFunctionInTransaction([&]() {
		auto check = [&](const string &from, const string &limit, bool binary) {
			CAPTURE(from, limit, disabled);
			Parser parser(*con.context);
			parser.ParseQuery("SELECT a.i,b.i FROM f a JOIN f b ON a.k=b.k " + from + " ORDER BY a.i,b.i LIMIT " +
			                  limit);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			CostBasedOptimizerOptions options;
			CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
			unordered_set<double> sort_widths, topn_widths;
			auto inspect = [&](const Memo &, const SearchEngine &engine, const CostContext &best) {
				CHECK(best.IsExecutable());
				for (idx_t i = 0; i < engine.GetContextCount(); i++) {
					for (auto &record : engine.GetOptimizationContext(OptimizationContextId(i)).cost_contexts) {
						if (!record->IsExecutable()) {
							continue;
						}
						auto &input = record->input;
						if (input.operation == CostOperation::SORT) {
							sort_widths.insert(input.output.width_bytes);
						} else if (input.operation == CostOperation::TOP_N) {
							topn_widths.insert(input.output.width_bytes);
						}
					}
				}
			};
			optimizer.OptimizePhysicalSelectionForTesting(std::move(planner.plan), inspect);
			const auto &info = optimizer.GetInfo();
			CHECK(info.had_incumbent);
			CHECK(info.stages.back().had_plan);
			CHECK(info.selected_cost <= info.incumbent_cost);
			CHECK(info.optional_work <= options.optional_work_limit);
			CHECK_FALSE(sort_widths.empty());
			if (disabled) {
				CHECK(topn_widths.empty());
			}
			if (binary) {
				CHECK(info.outcome == SearchOutcome::COMPLETED);
				CHECK(sort_widths.size() >= 2);
				if (!disabled) {
					CHECK(topn_widths == sort_widths);
				}
			}
		};
		string filter = "WHERE a.i<100 AND b.i<100";
		for (auto limit : {"10", "2047", "2048", "2049", "10 OFFSET 122870", "10 OFFSET 122871", "10 OFFSET 500000"}) {
			check(filter, limit, true);
		}
		check("", "10", true);
		check("JOIN f c ON c.i=a.k " + filter, "10", false);
	});
}

TEST_CASE("CBO prices both orientations of a filtered outer join under a scalar aggregate", "[cbo][cbo_filter_stage]") {
	const bool empty = GENERATE(true, false);
	const bool prune = GENERATE(true, false);
	CAPTURE(empty, prune);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1;CREATE TABLE fact(i BIGINT, k BIGINT)"));
	if (!empty) {
		REQUIRE_NO_FAIL(con.Query("INSERT INTO fact SELECT i,i%100 FROM range(10000) t(i)"));
	}
	const string sql = "SELECT count(b.i), sum(b.i), min(b.i), max(b.i), avg(b.i) "
	                   "FROM fact a LEFT JOIN fact b ON a.i=b.k WHERE b.i IS NULL OR b.i BETWEEN 1 AND 10";
	unordered_set<JoinType> priced;
	auto info = CheckPricedOperators(con, sql, prune, [&](const LogicalOperator &op, const CostContext &) {
		if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			priced.insert(op.Cast<LogicalComparisonJoin>().join_type);
		}
	});
	CHECK(priced.count(JoinType::LEFT));
	CHECK(priced.count(JoinType::RIGHT));
	if (!empty) {
		CHECK(info.selected_cost < info.incumbent_cost);
	}
}

TEST_CASE("CBO prices DISTINCT alternatives alongside scan, join and ordering choices", "[cbo][cbo_distinct_pricing]") {
	const bool prune = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE fact AS SELECT i, i%10 k FROM range(10000) t(i);"
	                          "CREATE VIEW src AS SELECT * FROM fact"));
	enum class Input { SCAN, JOIN, ORDERED_SCAN };
	auto check = [&](const string &sql, idx_t distinct_count, Input input, bool expect_split) {
		double baseline = 0;
		for (bool disabled : {true, false}) {
			CAPTURE(sql, prune, disabled);
			REQUIRE_NO_FAIL(con.Query(disabled ? "SET disabled_optimizers='distinct_aggregate_rewrite'"
			                                   : "RESET disabled_optimizers"));
			bool priced_original = false;
			bool priced_count = false;
			bool reader = false;
			bool comparison = false;
			bool sort = false;
			auto info = CheckPricedOperators(con, sql, prune, [&](const LogicalOperator &op, const CostContext &cost) {
				comparison |= op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN;
				sort |= cost.input.operation == CostOperation::SORT;
				reader |= op.type == LogicalOperatorType::LOGICAL_CTE_REF;
				if (op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
					return;
				}
				idx_t distinct = 0;
				for (auto &expr : op.expressions) {
					auto &aggregate = expr->Cast<BoundAggregateExpression>();
					distinct += aggregate.IsDistinct();
					priced_count |=
					    !aggregate.IsDistinct() && aggregate.Function().GetName().GetIdentifierName() == "count";
				}
				priced_original |= !op.expressions.empty() && distinct == distinct_count;
			});
			CHECK(priced_original);
			if (input == Input::JOIN) {
				CHECK(comparison);
			}
			if (input == Input::ORDERED_SCAN) {
				CHECK(sort);
			}
			if (disabled) {
				baseline = info.selected_cost;
				if (distinct_count) {
					CHECK_FALSE(priced_count);
				}
			} else if (expect_split) {
				CHECK(priced_count);
				CHECK(info.aggregate_candidates > 0);
				CHECK(info.selected_cost < baseline);
				if (distinct_count == 2) {
					CHECK(reader);
				}
			} else {
				CHECK(info.selected_cost <= baseline);
			}
		}
	};
	string counts = "SELECT count(DISTINCT a.i),count(DISTINCT a.k) FROM fact a ";
	check(counts + "WHERE a.i < 500", 2, Input::SCAN, true);
	check(counts + "JOIN fact b ON a.i=b.i", 2, Input::JOIN, true);
	string mixed = "SELECT count(DISTINCT a.k),sum(a.i) FROM src a JOIN src b ON a.i=b.i ";
	check(mixed + "WHERE b.i<500", 1, Input::JOIN, true);
	check(mixed + "JOIN src c ON c.i=b.i WHERE b.i<500", 1, Input::JOIN, false);
	check("SELECT count(DISTINCT k) FROM src WHERE i<500 AND i IN (SELECT i FROM src WHERE k=2)", 1, Input::JOIN, true);
	check("SELECT k,count(DISTINCT i) FROM fact WHERE i<500 GROUP BY k ORDER BY k", 1, Input::ORDERED_SCAN, true);
	check("SELECT k,count(*) FROM fact WHERE i<500 GROUP BY k ORDER BY k", 0, Input::ORDERED_SCAN, false);
}

TEST_CASE("CBO prices filters before expanding aggregate inputs", "[cbo][cbo_client][cbo_filter_stage]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE fact AS SELECT i, i%3 k FROM range(10000) t(i)"));
	const string input = " FROM fact a JOIN fact b ON a.k=b.k WHERE a.i<10 AND b.i<10";
	string query;

	SECTION("grouped") {
		query = "SELECT a.k,count(*)" + input + " GROUP BY a.k";
	}
	SECTION("scalar distinct") {
		query = "SELECT count(DISTINCT a.k)" + input;
	}
	SECTION("mixed distinct") {
		query = "SELECT count(DISTINCT a.k),count(*)" + input;
	}
	for (auto mode : {0, 1, 2}) {
		CAPTURE(mode);
		if (mode == 2) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='filter_pushdown'"));
		}
		con.context->RunFunctionInTransaction([&]() {
			Parser parser(*con.context);
			parser.ParseQuery(query);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			CostBasedOptimizerOptions options;
			if (mode == 1) {
				options.stages = vector<SearchStage> {{SearchStageId(0), vector<RuleId> {}}};
			}
			CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
			auto plan = optimizer.Optimize(std::move(planner.plan));
			auto &info = optimizer.GetInfo();
			REQUIRE(info.optional_work <= options.optional_work_limit);
			if (mode == 0) {
				CHECK(info.outcome != SearchOutcome::COST_THRESHOLD_WITH_PLAN);
				CHECK(info.join_candidates > 0);
				CHECK(info.aggregate_candidates > 0);
				CHECK(info.selected_cost < info.incumbent_cost);
			} else if (mode == 1) {
				REQUIRE(info.stages.size() == 1);
				CHECK(info.logical_candidates == 0);
			} else {
				CHECK(info.outcome != SearchOutcome::COST_THRESHOLD_WITH_PLAN);
			}
		});
	}
}

TEST_CASE("CBO prices join column lifetimes alongside conditional aggregates", "[cbo][cbo_client][cbo_join_layout]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE f AS SELECT i%100 k,i%7 v,i%3 c FROM range(100000) t(i); "
	                          "CREATE TABLE d AS SELECT i k,i%11 g FROM range(100) t(i)"));
	const bool both = GENERATE(true, false);
	CAPTURE(both);
	string keys = both ? "d.g,f.c" : "d.g";
	const string sql = "SELECT " + keys +
	                   ",sum(CASE WHEN f.v=1 THEN 1 ELSE 0 END),sum(CASE WHEN f.v=2 THEN 1 ELSE 0 END) "
	                   "FROM f JOIN d ON f.k=d.k GROUP BY " +
	                   keys;
	auto baseline = con.Query(sql + " ORDER BY " + keys);
	REQUIRE_NO_FAIL(*baseline);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	const bool disabled = GENERATE(false, true);
	const bool partial = GENERATE(false, true);
	CAPTURE(disabled, partial);
	string excluded = disabled ? "column_lifetime" : "";
	if (!partial) {
		excluded += disabled ? ",partial_aggregate_pushdown" : "partial_aggregate_pushdown";
	}
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='" + excluded + "'"));
	con.context->RunFunctionInTransaction([&]() {
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizer optimizer(*planner.binder, *con.context);
		optimizer.OptimizePhysicalSelectionForTesting(
		    std::move(planner.plan), [&](const Memo &memo, const SearchEngine &, const CostContext &root) {
			    reference<const CostContext> node = root;
			    while (node.get().input.operation != CostOperation::HASH_JOIN) {
				    REQUIRE(node.get().children.size() == 1);
				    node = *node.get().children[0];
			    }
			    auto &join =
			        memo.GetOperatorSnapshot(node.get().expression).GetOperator().Cast<LogicalComparisonJoin>();
			    const auto &left = memo.GetOperatorSnapshot(node.get().children.at(0)->expression).GetOperator();
			    if (partial) {
				    REQUIRE(left.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
				    REQUIRE(left.expressions.size() == 2);
				    for (auto &expression : left.expressions) {
					    auto &aggregate = expression->Cast<BoundAggregateExpression>();
					    CHECK(aggregate.StateExportMode() == AggregateStateExportMode::STATE_EXPORT);
					    CHECK(bool(aggregate.GetFilter()));
				    }
			    } else {
				    REQUIRE(left.type == LogicalOperatorType::LOGICAL_GET);
			    }
			    // Retain the two filtered states or the raw value, plus the optional group key.
			    const idx_t payload = (partial ? 2 : 1) + (both ? 1 : 0);
			    CHECK(join.left_projection_map.size() == (disabled ? 0 : payload));
			    CHECK(join.right_projection_map.size() == (disabled ? 0 : 1));
		    });
	});
	auto actual = con.Query(sql + " ORDER BY " + keys);
	REQUIRE_NO_FAIL(*actual);
	REQUIRE(actual->Equals(*baseline));
}

TEST_CASE("CBO accounts for sort keys that outgrow inline storage", "[cbo][cbo_client][cbo_sort_heap]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE keys(s VARCHAR, i INTEGER, b BIGINT, j INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO keys VALUES ('x',1,2,3)"));
	con.context->RunFunctionInTransaction([&]() {
		auto quote = [&](const string &keys) {
			Parser parser(*con.context);
			parser.ParseQuery("SELECT " + keys + " FROM keys ORDER BY " + keys);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			CostBasedOptimizerOptions options;
			options.stages = vector<SearchStage> {{SearchStageId(0), vector<RuleId> {}}};
			CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
			double bytes = 0, work = 0;
			optimizer.OptimizePhysicalSelectionForTesting(
			    std::move(planner.plan), [&](const Memo &, const SearchEngine &engine, const CostContext &) {
				    for (idx_t i = 0; i < engine.GetContextCount(); i++) {
					    for (auto &record : engine.GetOptimizationContext(OptimizationContextId(i)).cost_contexts) {
						    if (record->IsExecutable() && record->input.operation == CostOperation::SORT) {
							    work = record->input.extra_cpu_work;
							    bytes = record->input.sort_key_bytes + record->input.sort_payload_bytes;
						    }
					    }
				    }
			    });
			return make_pair(bytes, work);
		};
		auto narrow = quote("s,i").first;
		REQUIRE(narrow > 0);
		CHECK(quote("s,b").first > narrow);
		auto inlined = quote("i,j");
		auto external = quote("i,b");
		REQUIRE(inlined.first > 0);
		CHECK(inlined.first == external.first);
		CHECK(inlined.second < external.second);
	});
}

TEST_CASE("CBO prices partitioned orders alongside sort and TopN across scan limits",
          "[cbo][cbo_client][cbo_scan_limit]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE ordered_keys AS SELECT i::INTEGER k FROM range(5000000) t(i)"));
	string sql = "SELECT k FROM ordered_keys ORDER BY k LIMIT 5";
	CostBasedOptimizerOptions options;
	bool topn = true;
	optional<bool> split = true;
	SECTION("ordered filtered input") {
		sql = "SELECT k FROM ordered_keys WHERE k < 1000 ORDER BY k";
		split = nullopt;
		topn = false;
	}
	SECTION("ordered single CTE reader") {
		sql = "WITH f AS (SELECT k FROM ordered_keys WHERE k < 1000) SELECT k FROM f ORDER BY k";
		split = nullopt;
		topn = false;
	}
	SECTION("price distinct alternatives before splitting their grouped inputs") {
		sql = "SELECT k % 10 AS g, count(DISTINCT k) FROM ordered_keys GROUP BY g ORDER BY g";
		split = nullopt;
		topn = false;
	}
	SECTION("ordered groups without a filter") {
		sql = "SELECT k,count(*) FROM ordered_keys GROUP BY k ORDER BY count(*) DESC,k LIMIT 10";
		split = nullopt;
	}
	SECTION("ordered filtered groups") {
		sql = "SELECT k, count(*) FROM ordered_keys WHERE k < 1000 GROUP BY k ORDER BY k LIMIT 10";
		split = nullopt;
	}

	SECTION("partitioning disabled") {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partitioned_execution'"));
		split = false;
	}
	SECTION("limits around the vector boundary") {
		const auto limit = GENERATE(5, 2047, 2048, 2049);
		sql = "SELECT k FROM ordered_keys ORDER BY k LIMIT " + to_string(limit);
	}
	SECTION("one default row group") {
		sql += " OFFSET 122875";
	}
	SECTION("beyond a default row group") {
		sql += " OFFSET 122876";
	}
	SECTION("deep offset reduced by row group pruning") {
		sql += " OFFSET 4000000";
	}
	SECTION("deep offset without pruning") {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='row_group_pruner'"));
		sql += " OFFSET 4000000";
	}
	SECTION("explicit rules") {
		options.stages = vector<SearchStage> {{SearchStageId(0)}};
	}
	SECTION("explicit repricing after completed exploration") {
		options.stages = vector<SearchStage> {{SearchStageId(0)}, {SearchStageId(7), vector<RuleId> {}}};
	}
	SECTION("without TopN") {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='top_n'"));
		topn = false;
	}
	optional<double> unpruned_cost;
	optional<double> cheapest_split_inputs;
	auto search = [&]() {
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		CAPTURE(sql);
		bool found_split = false;
		bool priced_split = false;
		bool priced_topn = false;
		bool priced_sort = false;
		bool found_topn = false;
		bool found_sort = false;
		optimizer.OptimizePhysicalSelectionForTesting(
		    std::move(planner.plan), [&](const Memo &memo, const SearchEngine &engine, const CostContext &best) {
			    CHECK(best.IsExecutable());
			    for (idx_t i = 0; i < engine.GetContextCount(); i++) {
				    for (auto &record : engine.GetOptimizationContext(OptimizationContextId(i)).cost_contexts) {
					    if (!record->IsExecutable()) {
						    continue;
					    }
					    auto id = record->expression;
					    auto type = memo.GetOperatorSnapshot(id).GetOperator().type;
					    if (memo.GetPartitionedOrderSource(id).IsValid()) {
						    priced_split = true;
						    if (!options.enable_pruning) {
							    CHECK(record->cost.child_cost <= record->cost.total);
							    if (!cheapest_split_inputs || record->cost.child_cost < *cheapest_split_inputs) {
								    cheapest_split_inputs = record->cost.child_cost;
							    }
						    }
					    }
					    priced_sort |= type == LogicalOperatorType::LOGICAL_ORDER_BY;
					    priced_topn |= type == LogicalOperatorType::LOGICAL_TOP_N;
				    }
			    }
			    for (idx_t i = 0; i < memo.GetGroupCount(); i++) {
				    for (auto id : memo.GetLogicalGroupExpressions(GroupId(i))) {
					    auto type = memo.GetOperatorSnapshot(id).GetOperator().type;
					    found_split |= memo.GetPartitionedOrderSource(id).IsValid();
					    found_topn |= type == LogicalOperatorType::LOGICAL_TOP_N;
					    found_sort |= type == LogicalOperatorType::LOGICAL_ORDER_BY;
				    }
			    }
		    });
		CHECK(found_sort);
		CHECK(found_topn == topn);
		CHECK(priced_sort);
		CHECK(priced_topn == topn);
		const auto &info = optimizer.GetInfo();
		if (!options.enable_pruning) {
			unpruned_cost = info.selected_cost;
		} else if (unpruned_cost) {
			CHECK(info.selected_cost == *unpruned_cost);
		}
		if (split) {
			CHECK(found_split == *split);
			if (options.enable_pruning && *split && !priced_split) {
				// Even the cheapest complete set of UNION inputs must exceed the admitted root cost.
				REQUIRE(cheapest_split_inputs);
				CHECK(*cheapest_split_inputs > info.selected_cost);
			} else {
				CHECK(priced_split == *split);
			}
		}
		REQUIRE(!info.stages.empty());
		auto &last = info.stages.back();
		if (options.stages) {
			CHECK(last.stage == options.stages->back().id);
		} else if (info.stages.size() > 1) {
			auto &previous = info.stages[info.stages.size() - 2];
			if (previous.outcome == SearchOutcome::COMPLETED) {
				CHECK(std::find(last.exploration_rules.begin(), last.exploration_rules.end(), true) !=
				      last.exploration_rules.end());
			}
		}
		CHECK(info.had_incumbent);
		CHECK(info.selected_cost <= info.incumbent_cost);
		CHECK(info.optional_work <= options.optional_work_limit);
	};
	if (split && *split) {
		options.enable_pruning = false;
		con.context->RunFunctionInTransaction(search);
		options.enable_pruning = true;
	}
	con.context->RunFunctionInTransaction(search);
}

TEST_CASE("CBO retains a completed price only across unchanged automatic stages", "[cbo][cbo_completed_price]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	const bool explicit_stages = GENERATE(false, true);
	const bool filtered = GENERATE(false, true);
	CAPTURE(explicit_stages, filtered);
	con.context->RunFunctionInTransaction([&]() {
		Parser parser(*con.context);
		parser.ParseQuery(string("SELECT g,sum(v),count(*) FROM "
		                         "(SELECT i%13 a,i%11 b,(i%37)*0.1::DOUBLE v FROM range(31) t(i)) f "
		                         "JOIN (SELECT i%13 a,i%3 g FROM range(53) t(i)) d USING(a) "
		                         "JOIN (SELECT i%11 b FROM range(71) t(i)) e USING(b) ") +
		                  (filtered ? "WHERE g>=0 " : "") + "GROUP BY g ORDER BY g");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.optional_work_limit = 300000;
		if (explicit_stages) {
			options.stages =
			    vector<SearchStage> {{SearchStageId(7), vector<RuleId> {}}, {SearchStageId(19), vector<RuleId> {}}};
		}
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		optimizer.OptimizePhysicalSelectionForTesting(
		    std::move(planner.plan), [&](const Memo &, const SearchEngine &engine, const CostContext &best) {
			    REQUIRE(best.IsExecutable());
			    const auto &stages = engine.GetStageResults();
			    REQUIRE(stages.size() >= 2);
			    for (idx_t i = 0; i < 2; i++) {
				    REQUIRE(stages[i].result.outcome == SearchOutcome::COMPLETED);
				    REQUIRE(stages[i].result.best);
			    }
			    const auto &first = stages[0].result.best;
			    const auto &second = stages[1].result.best;
			    if (explicit_stages || filtered) {
				    CHECK(second->key->stage == stages[1].stage);
			    } else {
				    CHECK(first == second);
				    CHECK(second->key->stage == stages[0].stage);
			    }
		    });
	});
}
