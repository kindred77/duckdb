#include "duckdb.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/execution/operator/helper/physical_result_sink.hpp"
#include "duckdb/execution/operator/set/physical_cte.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include "duckdb/parallel/pipeline_broadcast_exchange.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/planner.hpp"

#include <iostream>
#include <stdexcept>

using namespace duckdb;

static void Check(bool condition, const char *message) {
	if (!condition) {
		throw std::runtime_error(message);
	}
}

static void CheckResult(const QueryResult &result) {
	if (result.HasError()) {
		throw std::runtime_error(result.GetError());
	}
}

int main() {
	try {
		DuckDB db(nullptr);
		Connection con(db);
		CheckResult(*con.Query("SET threads=2; SET preserve_insertion_order=true; CREATE TABLE producer(k INTEGER); "
		                       "INSERT INTO producer VALUES (1), (2), (3)"));
		const string sql = "WITH q AS MATERIALIZED (SELECT k FROM producer) SELECT k FROM q";
		auto prepared = con.Prepare(sql);
		Check(!prepared->HasError(), "prepare");
		con.BeginTransaction();
		Memo memo;
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 200000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, false);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		const auto search = engine.Optimize(root, required);
		Check(search.outcome == SearchOutcome::COMPLETED && bool(search.best), "search completion");
		shared_ptr<const CostContext> adaptive;
		for (auto &candidate : engine.GetOptimizationContext(search.best->context).cost_contexts) {
			if (candidate->IsExecutable() && candidate->cost.feasible &&
			    candidate->input.operation == CostOperation::CTE &&
			    candidate->input.cte_policy == CTEExecutionPolicy::ADAPTIVE) {
				adaptive = candidate;
				break;
			}
		}
		Check(bool(adaptive), "adaptive candidate");
		Check(bool(adaptive->cost.deferred_memory), "conditional memory estimate");
		auto increment = [&](double CostEstimate::*field) {
			return adaptive->cost.*field - adaptive->children[0]->cost.*field - adaptive->children[1]->cost.*field;
		};
		std::cout << "estimate root_read=" << increment(&CostEstimate::read_bytes)
		          << " root_write=" << increment(&CostEstimate::write_bytes)
		          << " conditional_peak=" << adaptive->cost.deferred_memory->conditional_peak_bytes << std::endl;
		auto selected = NativePlanSelection::Extract(memo, root, *adaptive, provider, budget, *planner.binder);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan =
		    NativePhysicalPlanBuilder::Plan(*con.context, std::move(selected.logical), selected.recipes);
		Check(owner.physical_plan->Root().type == PhysicalOperatorType::CTE, "root type");
		auto &fixed = owner.physical_plan->Root().Cast<PhysicalCTE>();
		Check(bool(fixed.exchange) && fixed.exchange->SupportsBatchIndex(), "producer batch index");
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		con.Commit();
		auto &config = ClientConfig::GetConfig(*con.context);
		idx_t collectors = 0;
		for (bool batch_ordered : {true, false, true}) {
			config.get_result_collector = [&](ClientContext &, PreparedStatementData &data) {
				Check(&data.physical_plan->Root() == &fixed, "fixed physical root");
				collectors++;
				const auto order = batch_ordered ? ResultOrdering::BATCH_INDEX_ORDERED : ResultOrdering::SOURCE_ORDERED;
				return make_uniq<PhysicalResultSink>(*data.physical_plan, data, order);
			};
			auto result = prepared->Execute();
			config.get_result_collector = nullptr;
			CheckResult(*result);
			Check(result->Collection().Count() == 3, "result rows");
			for (idx_t row = 0; row < 3; row++) {
				Check(result->Collection().GetValue(0, row) == Value::INTEGER(row + 1), "ordered result");
			}
			auto modes = fixed.exchange->GetConsumerSummary();
			Check(fixed.pipeline_selection_state == CTEPipelineSelectionState::RESOLVED, "pipeline selection resolved");
			Check(fixed.GetExecutionMode() == CTEExecutionMode::STREAMING_FANOUT, "streaming fanout");
			Check(modes.direct == idx_t(batch_ordered) && modes.buffered == idx_t(!batch_ordered) &&
			          modes.materialized == 0 && modes.unresolved == 0,
			      "outer sink selects expected CTE consumer mode");
			Check(fixed.working_table->Count() == 0, "empty working table");
			std::cout << "execute batch_ordered=" << batch_ordered << " direct=" << modes.direct
			          << " buffered=" << modes.buffered << " materialized=" << modes.materialized
			          << " working_table_rows=" << fixed.working_table->Count() << std::endl;
		}
		Check(collectors == 3, "fixed root repeated executions");
	} catch (const std::exception &exception) {
		std::cerr << exception.what() << std::endl;
		return 1;
	}
}
