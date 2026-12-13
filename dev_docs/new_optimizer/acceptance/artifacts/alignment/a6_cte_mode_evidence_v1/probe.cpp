#include "duckdb/common/exception/conversion_exception.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/thread.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/parallel/pipeline_broadcast_exchange.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/execution/operator/set/physical_cte.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/execution/window_plan.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include "duckdb/optimizer/cbo/cost_based_optimizer.hpp"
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

#include <algorithm>
#include <chrono>

#include <iostream>
#include <stdexcept>
#include "duckdb.hpp"
using namespace duckdb;
#define REQUIRE(...) do { if (!(__VA_ARGS__)) throw std::runtime_error(#__VA_ARGS__); } while (false)
#define CHECK(...) REQUIRE(__VA_ARGS__)
#define REQUIRE_FALSE(...) REQUIRE(!(__VA_ARGS__))
static void CheckResult(const QueryResult &r) { if (r.HasError()) throw std::runtime_error(r.GetError()); }
template <typename T> static void CheckResult(const unique_ptr<T> &r) { CheckResult(*r); }
#define REQUIRE_NO_FAIL(...) CheckResult(__VA_ARGS__)
static void RunMode(CTEExecutionMode mode) {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; CREATE TABLE cs_cte_modes(k INTEGER,v INTEGER); "
	                          "INSERT INTO cs_cte_modes VALUES(1,10),(2,NULL),(NULL,30)"));
	const string body = "WITH q AS MATERIALIZED (SELECT k,v FROM cs_cte_modes) ";
	string sql;
	string oracle;
	if (mode == CTEExecutionMode::STREAMING_FANOUT) {
		sql = body + "SELECT sum(k) s FROM q";
		oracle = "SELECT 3::HUGEINT s";
	} else if (mode == CTEExecutionMode::MATERIALIZED) {
		sql = body + "SELECT a.k,a.v,b.k,b.v FROM (SELECT k,v FROM q ORDER BY k,v) a,"
		             "(SELECT k,v FROM q ORDER BY k,v) b ORDER BY a.k,a.v,b.k,b.v";
		oracle = "SELECT a.k,a.v,b.k,b.v FROM (VALUES (1,10),(2,NULL),(NULL,30)) a(k,v),"
		         "(VALUES (1,10),(2,NULL),(NULL,30)) b(k,v) ORDER BY a.k,a.v,b.k,b.v";
	} else {
		sql = body + "SELECT a.s,b.k,b.v FROM (SELECT sum(k) s FROM q) a,"
		             "(SELECT k,v FROM q ORDER BY k,v) b ORDER BY b.k,b.v";
		oracle = "SELECT 3::HUGEINT s,k,v FROM (VALUES (1,10),(2,NULL),(NULL,30)) t(k,v) ORDER BY k,v";
	}
	auto expected = con.Query(oracle);
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	optional_ptr<PhysicalOperator> fixed;
	con.BeginTransaction();
	{
		Memo memo;
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 200000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		const auto &plan = *result.best;
		REQUIRE(plan.input.operation == CostOperation::CTE);
		REQUIRE(plan.cost.deferred_memory);
		REQUIRE(plan.children.size() == 2);
		auto delta = [&](double CostEstimate::*field) {
			return plan.cost.*field - plan.children[0]->cost.*field - plan.children[1]->cost.*field;
		};
		std::cout << "priced " << int(mode) << " producer_rows " << plan.input.inputs[0].local_rows
		          << " producer_width " << plan.input.inputs[0].width_bytes
		          << " own_reads " << delta(&CostEstimate::read_bytes)
		          << " own_writes " << delta(&CostEstimate::write_bytes)
		          << " startup " << plan.cost.startup << " producer_total " << plan.children[0]->cost.total
		          << " conditional_peak " << plan.cost.deferred_memory->conditional_peak_bytes
		          << " required_peak " << plan.cost.deferred_memory->required_peak_bytes << std::endl;
		auto parameters = provider.GetRecipe(result.best->implementation).cte_parameters;
		REQUIRE(parameters);
		CHECK(parameters->threads == 2);
		CHECK(parameters->producer_types == vector<LogicalType> {LogicalType::INTEGER, LogicalType::INTEGER});
		CHECK(parameters->producer_source_order == result.best->children[0]->properties.native_source_order);
		CHECK(parameters->producer_batch_index == result.best->children[0]->properties.native_source_batch_index);
		auto selected = NativePlanSelection::Extract(memo, root, *result.best, provider, budget, *planner.binder);
		REQUIRE_FALSE(selected.recipes.empty());
		CHECK(selected.recipes[0].cte_parameters == parameters);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan =
		    NativePhysicalPlanBuilder::Plan(*con.context, std::move(selected.logical), selected.recipes);
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		fixed = owner.physical_plan->Root();
		REQUIRE(fixed->type == PhysicalOperatorType::CTE);
	}
	con.Commit();
	idx_t collections = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		REQUIRE(&data.physical_plan->Root() == fixed.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		CHECK(result->GetTypes() == expected->GetTypes());
		REQUIRE(result->Collection().Count() == expected->Collection().Count());
		for (idx_t row = 0; row < expected->Collection().Count(); row++) {
			for (idx_t col = 0; col < expected->ColumnCount(); col++) {
				CHECK(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                             expected->Collection().GetValue(col, row)));
			}
		}
		auto &cte = fixed->Cast<PhysicalCTE>();
		CHECK(cte.pipeline_selection_state == CTEPipelineSelectionState::RESOLVED);
		CHECK(cte.GetExecutionMode() == mode);
		REQUIRE(cte.working_table);
		REQUIRE(cte.exchange);
		auto mode_summary = cte.exchange->GetConsumerSummary();
		std::cout << "executed " << int(mode) << " repeat " << repeat << " direct " << mode_summary.direct
		          << " buffered " << mode_summary.buffered << " materialized " << mode_summary.materialized
		          << " unresolved " << mode_summary.unresolved << " stored_rows " << cte.working_table->Count()
		          << std::endl;
		CHECK(cte.working_table->Count() == (mode == CTEExecutionMode::STREAMING_FANOUT ? 0 : 3));
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 3);
}
int main() {
	try {
		for (auto mode : {CTEExecutionMode::STREAMING_FANOUT, CTEExecutionMode::MATERIALIZED,
		                  CTEExecutionMode::HYBRID_FANOUT}) {
			RunMode(mode);
		}
	} catch (const std::exception &ex) {
		std::cerr << ex.what() << std::endl;
		return 1;
	}
}
