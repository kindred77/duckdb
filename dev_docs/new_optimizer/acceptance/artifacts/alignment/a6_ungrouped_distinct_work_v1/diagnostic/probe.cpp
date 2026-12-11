#include "duckdb.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/optimizer/cbo/cost_based_optimizer.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/storage/buffer_manager.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>

using namespace duckdb;

#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_hash_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_perfecthash_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_ungrouped_aggregate.hpp"
#include "duckdb/execution/operator/set/physical_cte.hpp"
#include "duckdb/parallel/pipeline_broadcast_exchange.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"

static void Require(bool ok, const string &message) {
	if (!ok) {
		throw std::runtime_error(message);
	}
}
static void Query(Connection &con, const string &sql) {
	auto result = con.Query(sql);
	Require(!result->HasError(), result->HasError() ? result->GetError() : "");
}
struct AggregateMeasuredPlan {
	unique_ptr<PreparedStatement> prepared;
	optional_ptr<PhysicalOperator> root;
	double cost = std::numeric_limits<double>::max();
	idx_t context = 0;
	string strategy;
};
static idx_t Classify(const LogicalOperator &root, bool avg) {
	idx_t avgs = 0, sums = 0, counts = 0, distinct = 0, ctes = 0;
	vector<const_reference<LogicalOperator>> pending {root};
	while (!pending.empty()) {
		auto &node = pending.back().get();
		pending.pop_back();
		ctes += node.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE;
		if (node.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			for (auto &expr : node.expressions) {
				auto &agg = expr->Cast<BoundAggregateExpression>();
				auto name = agg.Function().GetName();
				avgs += name == "avg";
				sums += name == "sum" || name == "sum_no_overflow";
				counts += name == "count" || name == "count_star";
				distinct += agg.IsDistinct();
			}
		}
		for (auto &child : node.children) {
			pending.push_back(*child);
		}
	}
	if (avg) {
		if (avgs == 1 && sums == 1) {
			return 0;
		}
		if (!avgs && sums == 1 && counts == 1) {
			return 1;
		}
	} else {
		if (distinct == 2 && !ctes) {
			return 0;
		}
		if (!distinct && ctes == 1) {
			return 1;
		}
	}
	return 2;
}

static void CheckPhysical(PhysicalOperator &root, bool avg, const string &strategy) {
	idx_t avgs = 0, sums = 0, counts = 0, distinct = 0, ctes = 0;
	vector<reference<PhysicalOperator>> pending {root};
	while (!pending.empty()) {
		auto &node = pending.back().get();
		pending.pop_back();
		ctes += node.type == PhysicalOperatorType::CTE;
		optional_ptr<const vector<unique_ptr<Expression>>> expressions;
		if (node.type == PhysicalOperatorType::HASH_GROUP_BY) {
			expressions = node.Cast<PhysicalHashAggregate>().grouped_aggregate_data.aggregates;
		}
		if (node.type == PhysicalOperatorType::PERFECT_HASH_GROUP_BY) {
			expressions = node.Cast<PhysicalPerfectHashAggregate>().aggregates;
		}
		if (node.type == PhysicalOperatorType::UNGROUPED_AGGREGATE) {
			expressions = node.Cast<PhysicalUngroupedAggregate>().aggregates;
		}
		if (expressions) {
			for (auto &expr : *expressions) {
				auto &agg = expr->Cast<BoundAggregateExpression>();
				auto name = agg.Function().GetName();
				avgs += name == "avg";
				sums += name == "sum" || name == "sum_no_overflow";
				counts += name == "count" || name == "count_star";
				distinct += agg.IsDistinct();
			}
		}
		for (auto &child : node.children) {
			pending.push_back(child);
		}
	}
	if (avg) {
		Require(strategy == "original" ? avgs == 1 && sums == 1 : avgs == 0 && sums == 1 && counts == 1,
		        "Physical AVG strategy mismatch");
	} else {
		Require(strategy == "original" ? distinct == 2 && ctes == 0 : distinct == 0 && ctes == 1,
		        "Physical DISTINCT strategy mismatch");
	}
}
static void ObserveCTE(PhysicalOperator &root, idx_t variant) {
	vector<reference<PhysicalOperator>> pending {root};
	while (!pending.empty()) {
		auto &node = pending.back().get();
		pending.pop_back();
		if (node.type == PhysicalOperatorType::CTE) {
			auto &cte = node.Cast<PhysicalCTE>();
			Require(cte.pipeline_selection_state != CTEPipelineSelectionState::UNRESOLVED,
			        "CTE selection unresolved after execution");
			Require(cte.exchange != nullptr, "CTE exchange absent");
			auto summary = cte.exchange->GetConsumerSummary();
			std::cout << "{\"kind\":\"cte_mode\",\"variant\":" << variant
			          << ",\"execution_mode\":" << idx_t(cte.GetExecutionMode()) << ",\"direct\":" << summary.direct
			          << ",\"buffered\":" << summary.buffered << ",\"materialized\":" << summary.materialized << "}"
			          << std::endl;
		}
		for (auto &child : node.children) {
			pending.push_back(child);
		}
	}
}
static void Install(Connection &con, const string &sql, AggregateMeasuredPlan &v, unique_ptr<PhysicalPlan> plan,
                    double cost, idx_t context, string strategy) {
	auto p = con.Prepare(sql);
	Require(!p->HasError(), "Prepare failed");
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(p->GetName()));
	owner.physical_plan = std::move(plan);
	owner.properties.always_require_rebind = false;
	v.root = owner.physical_plan->Root();
	v.prepared = std::move(p);
	v.cost = cost;
	v.context = context;
	v.strategy = std::move(strategy);
}
int main(int argc, char **argv) {
	try {
		Require(argc == 5, "usage: probe avg|distinct main_narrow|holdout_narrow|main_wide|holdout_wide "
		                   "preflight|measure none|root|values");
		const bool avg = string(argv[1]) == "avg";
		Require(avg || string(argv[1]) == "distinct", "Unknown family");
		const string size = argv[2], phase = argv[3], negative = argv[4];
		Require(size == "main_narrow" || size == "holdout_narrow" || size == "main_wide" || size == "holdout_wide",
		        "Unknown fixture");
		Require(phase == "preflight" || phase == "measure", "Unknown phase");
		Require(negative == "none" || negative == "root" || negative == "values", "Unknown negative");
		Require(phase != "measure" || negative == "none", "Negative timing prohibited");
		const bool main = size == "main_narrow" || size == "main_wide";
		const bool wide = size == "main_wide" || size == "holdout_wide";
		const idx_t n = main ? 8388608 : 16777216;
		const idx_t groups = main ? 32 : wide ? 65537 : 257;
		const idx_t dx = wide ? (main ? 131072 : 131071) : (main ? 256 : 257);
		const idx_t dy = wide ? (main ? 262144 : 262139) : (main ? 512 : 509);
		const int64_t scale = wide ? int64_t(1) << 48 : 1;
		DuckDB db(nullptr);
		Connection con(db);
		Query(con, "SET threads=1; SET external_threads=1; SET memory_limit='256MB'; "
		           "SET autoinstall_known_extensions=false; SET autoload_known_extensions=false; SET "
		           "max_execution_time=30000");
		vector<vector<Value>> expected;
		string sql;
		if (avg) {
			Query(con, "CREATE TABLE inputs(g INTEGER,x " + string(wide ? "BIGINT" : "INTEGER") + ")");
			Query(con, "INSERT INTO inputs SELECT i%" + to_string(groups) +
			               ",CASE WHEN i%5=0 THEN NULL ELSE (CAST(i%101 AS BIGINT)-50)*" + to_string(scale) +
			               " END FROM range(" + to_string(n) + ") t(i)");
			vector<hugeint_t> sums(groups, hugeint_t(0));
			vector<int64_t> counts(groups, 0);
			for (idx_t i = 0; i < n; i++) {
				if (i % 5) {
					sums[i % groups] += hugeint_t((int64_t(i % 101) - 50) * scale);
					counts[i % groups]++;
				}
			}
			for (idx_t g = 0; g < groups; g++) {
				expected.push_back({Value::INTEGER(g),
				                    Value::DOUBLE(Hugeint::Cast<double>(sums[g]) / double(counts[g])),
				                    Value::HUGEINT(sums[g])});
			}
			sql = "SELECT g,avg(x) a,sum(x) s FROM inputs GROUP BY g";
		} else {
			Query(con, "CREATE TABLE inputs AS SELECT CASE WHEN i%5=0 THEN NULL ELSE i%" + to_string(dx) + " END x,i%" +
			               to_string(dy) + " y FROM range(" + to_string(n) + ") t(i)");
			vector<bool> seenx(dx, false), seeny(dy, false);
			idx_t cx = 0, cy = 0;
			for (idx_t i = 0; i < n; i++) {
				if (i % 5 && !seenx[i % dx]) {
					seenx[i % dx] = true;
					cx++;
				}
				if (!seeny[i % dy]) {
					seeny[i % dy] = true;
					cy++;
				}
			}
			expected = {{Value::BIGINT(cx), Value::BIGINT(cy)}};
			sql = "SELECT count(DISTINCT x) x,count(DISTINCT y) y FROM inputs";
		}
		auto check = [&](QueryResult &result) {
			Require(!result.HasError(), result.HasError() ? result.GetError() : "");
			Require(result.RowCount() == expected.size(), "Row count mismatch");
			auto rows = result.Collection().GetRows();
			vector<bool> matched(expected.size(), false);
			for (idx_t row = 0; row < result.RowCount(); row++) {
				bool found = false;
				const idx_t first = avg ? idx_t(rows.GetValue(0, row).GetValue<int32_t>()) : 0;
				Require(first < expected.size(), "Unexpected group key");
				const idx_t last = avg ? first + 1 : expected.size();
				for (idx_t e = first; e < last; e++) {
					if (matched[e]) {
						continue;
					}
					bool equal = true;
					Require(result.ColumnCount() == expected[e].size(), "Column count mismatch");
					for (idx_t col = 0; col < expected[e].size(); col++) {
						Require(result.GetTypes()[col] == expected[e][col].type(), "Type mismatch");
						equal &= Value::NotDistinctFrom(rows.GetValue(col, row), expected[e][col]);
					}
					if (equal) {
						matched[e] = true;
						found = true;
						break;
					}
				}
				Require(found && negative != "values", "Independent tuple oracle mismatch");
			}
		};
		auto native = con.Query(sql);
		check(*native);
		vector<AggregateMeasuredPlan> variants(3);
		std::cout << std::setprecision(17);
		{
			con.BeginTransaction();
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			Optimizer optimizer(*planner.binder, *con.context);
			SearchBudget budget(*con.context, 2000000);
			auto normalized = NativeRuleAdapter::NormalizeInput(optimizer, std::move(planner.plan), budget);
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(normalized));
			NativeRuleRegistry registry;
			RegisterNativeAggregateRules(registry);
			NativeRuleSearch rules(optimizer, memo, budget, registry);
			Require(rules.Explore() == SchedulerResult::COMPLETED, "Conditional search exploration incomplete");
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
			SearchEngine engine(memo, statistics, budget, provider, false);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEnvironment environment;
			environment.resources.max_threads = 1;
			environment.resources.memory_limit_bytes = 268435456;
			auto selected = engine.Optimize(root, required, environment);
			Require(selected.best && selected.outcome == SearchOutcome::COMPLETED, "Conditional search incomplete");
			for (auto &cost : engine.GetOptimizationContext(selected.best->context).cost_contexts) {
				if (!cost->IsExecutable()) {
					continue;
				}
				auto fixed = NativePlanSelection::Extract(memo, root, *cost, provider, budget, *planner.binder);
				auto kind = Classify(*fixed.logical, avg);
				if (kind > 1) {
					continue;
				}
				std::cout << "{\"kind\":\"candidate\",\"variant\":" << kind << ",\"context\":" << cost->id.index
				          << ",\"cost\":" << cost->cost.total << "}" << std::endl;
				if (cost->cost.total >= variants[kind].cost) {
					continue;
				}
				auto physical = NativePhysicalPlanBuilder::Plan(*con.context, std::move(fixed.logical), fixed.recipes);
				Install(con, sql, variants[kind], std::move(physical), cost->cost.total, cost->id.index,
				        kind ? "shared" : "original");
			}
			Parser direct_parser(*con.context);
			direct_parser.ParseQuery(sql);
			Planner direct_planner(*con.context);
			direct_planner.CreatePlan(std::move(direct_parser.statements[0]));
			CostBasedOptimizer direct(*direct_planner.binder, *con.context);
			auto logical = direct.OptimizeLogicalForInspection(std::move(direct_planner.plan));
			const auto &info = direct.GetInfo();
			std::cout << "{\"kind\":\"public_search\",\"outcome\":" << idx_t(info.outcome)
			          << ",\"optional_work\":" << info.optional_work << ",\"mandatory_work\":" << info.mandatory_work
			          << ",\"aggregate_candidates\":" << info.aggregate_candidates
			          << ",\"logical_candidates\":" << info.logical_candidates
			          << ",\"pruned\":" << info.pruned_candidates << ",\"groups\":" << info.groups
			          << ",\"expressions\":" << info.expressions << ",\"incumbent_cost\":" << info.incumbent_cost
			          << ",\"selected_cost\":" << info.selected_cost << "}" << std::endl;
			for (auto &stage : info.stages) {
				std::cout << "{\"kind\":\"public_stage\",\"id\":" << stage.stage.index
				          << ",\"outcome\":" << idx_t(stage.outcome) << ",\"optional_work\":" << stage.optional_work
				          << ",\"best_cost\":" << stage.best_cost << "}" << std::endl;
			}
			auto strategy = Classify(*logical, avg);
			Require(strategy < 2, "Unclassified public plan");
			Parser physical_parser(*con.context);
			physical_parser.ParseQuery(sql);
			Planner physical_planner(*con.context);
			physical_planner.CreatePlan(std::move(physical_parser.statements[0]));
			CostBasedOptimizer physical_optimizer(*physical_planner.binder, *con.context);
			auto physical = physical_optimizer.Optimize(std::move(physical_planner.plan));
			Require(physical_optimizer.GetInfo().selected_cost == direct.GetInfo().selected_cost,
			        "Public logical/physical cost mismatch");
			Install(con, sql, variants[2], std::move(physical), direct.GetInfo().selected_cost, 0,
			        strategy ? "shared" : "original");
		}
		con.Commit();
		idx_t active = 0, calls = 0, executions = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			Require(negative != "root" && &data.physical_plan->Root() == variants[active].root.get(),
			        "Fixed root rebound");
			calls++;
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		auto execute = [&](idx_t index) {
			active = index;
			auto start = std::chrono::steady_clock::now();
			auto result = variants[index].prepared->Execute();
			result->Collection();
			auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			check(*result);
			executions++;
			return ms;
		};
		for (idx_t i = 0; i < variants.size(); i++) {
			Require(variants[i].prepared != nullptr, "Missing conditional variant");
			CheckPhysical(*variants[i].root, avg, variants[i].strategy);
			std::cout << "{\"kind\":\"variant\",\"index\":" << i << ",\"strategy\":\"" << variants[i].strategy
			          << "\",\"cost\":" << variants[i].cost << "}" << std::endl;
			std::cout << "physical_plan_begin " << i << "\n"
			          << variants[i].root->ToString() << "\nphysical_plan_end" << std::endl;
			execute(i);
			execute(i);
			ObserveCTE(*variants[i].root, i);
		}
		if (phase == "measure") {
			std::cout << "{\"kind\":\"idle\",\"seconds\":60}" << std::endl;
			std::this_thread::sleep_for(std::chrono::seconds(60));
			for (idx_t cohort = 0; cohort < 2; cohort++) {
				for (idx_t i = 0; i < 3; i++) {
					execute(i);
					execute(i);
				}
				for (idx_t other : {idx_t(1), idx_t(2)}) {
					for (idx_t block = 0; block < 7; block++) {
						for (idx_t index : {idx_t(0), other, other, idx_t(0)}) {
							auto ms = execute(index);
							std::cout << "{\"kind\":\"timing\",\"cohort\":" << cohort << ",\"pair\":" << other
							          << ",\"block\":" << block << ",\"variant\":" << index << ",\"ms\":" << ms
							          << ",\"verified\":true}" << std::endl;
						}
					}
				}
			}
		}
		config.get_result_collector = nullptr;
		Require(calls == executions, "Collector count mismatch");
		std::cout << "{\"kind\":\"complete\",\"executions\":" << executions << ",\"collector_calls\":" << calls
		          << ",\"rows\":" << expected.size() << ",\"verified\":true}" << std::endl;
		return 0;
	} catch (std::exception &error) {
		std::cerr << error.what() << std::endl;
		return 1;
	}
}
