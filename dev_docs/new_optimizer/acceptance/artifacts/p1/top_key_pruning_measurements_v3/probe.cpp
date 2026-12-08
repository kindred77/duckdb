#include "duckdb.hpp"
#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"

#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>

#include "duckdb/optimizer/cbo/cost_based_optimizer.hpp"
#include "duckdb/optimizer/topn_optimizer.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/main/profiler/profiling_node.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include <chrono>
#include <thread>

using namespace duckdb;

static void Check(bool condition, const string &message) {
	if (!condition) {
		throw std::runtime_error(message);
	}
}

static void Query(Connection &con, const string &sql) {
	auto result = con.Query(sql);
	Check(!result->HasError(), result->HasError() ? result->GetError() : "");
}

static void DumpCost(std::ostream &out, const Memo &memo, const BestPlan &plan, idx_t depth = 0) {
	Check(depth < 1000, "cost graph depth limit");
	auto &cost = plan.cost;
	double child_cpu = 0, child_read = 0, child_write = 0;
	for (auto &child : plan.children) {
		child_cpu += child->cost.cpu_work;
		child_read += child->cost.read_bytes;
		child_write += child->cost.write_bytes;
	}
	out << "{\"operator\":\"" << LogicalOperatorToString(memo.GetOperatorSnapshot(plan.expression).GetOperator().type)
	    << "\",\"expression\":" << plan.expression.index << ",\"implementation\":" << plan.implementation.index
	    << ",\"enforcer\":" << (plan.enforcer ? "true" : "false") << ",\"total\":" << cost.total
	    << ",\"startup\":" << cost.startup << ",\"rows\":" << cost.local_rows << ",\"groups\":" << cost.groups
	    << ",\"group_state_bytes\":" << cost.group_state_bytes << ",\"build_rows\":" << cost.build_rows
	    << ",\"probe_rows\":" << cost.probe_rows << ",\"threads\":" << cost.threads << ",\"cpu\":" << cost.cpu_work
	    << ",\"own_cpu\":" << cost.cpu_work - child_cpu << ",\"read_bytes\":" << cost.read_bytes
	    << ",\"own_read_bytes\":" << cost.read_bytes - child_read << ",\"write_bytes\":" << cost.write_bytes
	    << ",\"own_write_bytes\":" << cost.write_bytes - child_write
	    << ",\"peak_memory_bytes\":" << cost.peak_memory_bytes << ",\"spill_bytes\":" << cost.spill_bytes
	    << ",\"statistics_unknown\":" << (cost.statistics_unknown ? "true" : "false") << ",\"children\":[";
	for (idx_t i = 0; i < plan.children.size(); i++) {
		if (i) {
			out << ',';
		}
		DumpCost(out, memo, *plan.children[i], depth + 1);
	}
	out << "]}";
}

struct FixedPlan {
	unique_ptr<PreparedStatement> prepared;
	optional_ptr<const PhysicalOperator> root;
};

struct ResetCollector {
	ClientConfig &config;
	~ResetCollector() {
		config.get_result_collector = nullptr;
	}
};

static FixedPlan BuildFixed(Connection &con, const string &sql, bool pruned, idx_t threads, const string &output) {
	auto prepared = con.Prepare(sql);
	Check(!prepared->HasError(), prepared->HasError() ? prepared->GetError() : "");
	con.BeginTransaction();
	{
		shared_ptr<Binder> binder;
		unique_ptr<LogicalOperator> logical;
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			binder = planner.binder;
			TopN topn(*con.context);
			auto raw = topn.Optimize(std::move(planner.plan));
			raw->ResolveOperatorTypes();
			Memo source;
			auto root = source.InsertLogicalPlan(std::move(raw));
			SearchBudget budget(*con.context, 1000000);
			vector<MemoBinding> bindings;
			auto pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_TOP_N,
			                                                  {MemoPattern::CreateProjectionAggregatePattern()});
			for (idx_t i = 0; i < source.GetGroupCount(); i++) {
				auto group = GroupId(i);
				if (source.ResolveGroup(group) != group) {
					continue;
				}
				Check(NativeRuleAdapter::EnumerateBindings(source, group, pattern, budget,
				                                           [&](const MemoBinding &binding) {
					                                           bindings.push_back(binding);
					                                           return true;
				                                           }) == MemoMatchResult::COMPLETED,
				      "binding enumeration did not complete");
			}
			Check(bindings.size() == 1, "expected one grouped TopN root binding");
			auto binding = bindings[0];
			auto chosen = binding.expression;
			if (pruned) {
				vector<idx_t> mapping;
				auto candidate = NativeCandidatePlan::CreateTopKeyRewrite(source, binding, budget, *binder, mapping);
				Check(bool(candidate), "native certified TopKey candidate missing");
				auto inserted = source.InsertEquivalentPlan(binding.group, std::move(*candidate), mapping);
				Check(bool(inserted), "certified root insertion failed");
				chosen = inserted->expression;
			}
			logical = NativeRuleFragment::ExtractLogicalPlan(
			    source, root,
			    [&](GroupId group) {
				    return source.ResolveGroup(group) == source.ResolveGroup(binding.group)
				               ? chosen
				               : source.GetRepresentativeExpressionId(group);
			    },
			    budget, *binder);
		}
		Check(CostBasedOptimizer::CanOptimize(*con.context, *logical), "extracted root is not executable by CBO");
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(logical));
		SearchBudget budget(*con.context, 1000000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEnvironment environment;
		environment.resources.memory_limit_bytes = 512.0 * 1024 * 1024;
		environment.resources.max_threads = threads;
		environment.topology.workers_per_host = threads;
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, required, environment);
		Check(result.best && result.outcome == SearchOutcome::COMPLETED, "fixed physical search did not complete");
		std::ofstream costs(output + "/costs_" + (pruned ? "1" : "0") + ".json");
		costs << std::setprecision(17);
		DumpCost(costs, memo, *result.best);
		costs << '\n';
		Check(costs.good(), "cost report write failed");
		auto selected = NativePlanSelection::Extract(memo, root, *result.best, provider, budget, *binder);
		auto physical = NativePhysicalPlanBuilder::Plan(*con.context, std::move(selected.logical), selected.recipes);
		idx_t keys = 0;
		vector<reference<PhysicalOperator>> nodes {physical->Root()};
		while (!nodes.empty()) {
			auto &node = nodes.back().get();
			nodes.pop_back();
			keys += node.type == PhysicalOperatorType::TOP_KEY_FILTER;
			for (auto &child : node.children) {
				nodes.push_back(child);
			}
		}
		Check(keys == (pruned ? 1 : 0), "wrong fixed TopKey variant");
		std::ofstream plan(output + "/physical_" + (pruned ? "1" : "0") + ".txt");
		plan << physical->Root().ToString(con.context.get());
		Check(plan.good(), "physical plan write failed");
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = std::move(physical);
		owner.properties.always_require_rebind = false;
	}
	con.Commit();
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	return {std::move(prepared), owner.physical_plan->Root()};
}

static FixedPlan BuildAuto(Connection &con, const string &sql, idx_t threads, const string &output) {
	Query(con, "SET disabled_optimizers='compressed_materialization'");
	auto prepared = con.Prepare(sql);
	Check(!prepared->HasError(), prepared->HasError() ? prepared->GetError() : "");
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.optional_work_limit = 1000000;
		options.environment.resources.memory_limit_bytes = 512.0 * 1024 * 1024;
		options.environment.resources.max_threads = threads;
		options.environment.topology.workers_per_host = threads;
		CostBasedOptimizer cbo(*planner.binder, *con.context, options);
		auto physical = cbo.Optimize(std::move(planner.plan));
		auto &info = cbo.GetInfo();
		Check(info.had_incumbent && info.search_finished && info.physical_built &&
		          info.outcome == SearchOutcome::COMPLETED,
		      "public CBO search/build did not complete");
		idx_t keys = 0;
		vector<reference<PhysicalOperator>> pending {physical->Root()};
		while (!pending.empty()) {
			auto &node = pending.back().get();
			pending.pop_back();
			keys += node.type == PhysicalOperatorType::TOP_KEY_FILTER;
			for (auto &child : node.children) {
				pending.push_back(child);
			}
		}
		Check(keys <= 1, "unexpected public CBO TopKey count");
		std::ofstream costs(output + "/costs_2.json");
		costs << std::setprecision(17) << "{\"selected_cost\":" << info.selected_cost << ",\"top_key_count\":" << keys
		      << ",\"optional_work\":" << info.optional_work << ",\"mandatory_work\":" << info.mandatory_work
		      << ",\"logical_candidates\":" << info.logical_candidates << ",\"groups\":" << info.groups
		      << ",\"expressions\":" << info.expressions << "}\n";
		Check(costs.good(), "public CBO info report write failed");
		std::ofstream plan(output + "/physical_2.txt");
		plan << physical->Root().ToString(con.context.get());
		Check(plan.good(), "public CBO physical plan write failed");
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = std::move(physical);
		owner.properties.always_require_rebind = false;
	}
	con.Commit();
	Query(con, "SET disabled_optimizers='compressed_materialization,group_by_top_key'");
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	return {std::move(prepared), owner.physical_plan->Root()};
}

static void VerifyOracle(QueryResult &expected, const string &distribution, idx_t groups, idx_t limit, idx_t rows) {
	Check(expected.GetTypes() == vector<LogicalType> {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::HUGEINT},
	      "independent oracle type mismatch");
	Check(expected.Collection().Count() == MinValue(groups, limit), "independent fixture row count mismatch");
	const idx_t repeats = rows / groups;
	idx_t inverse = 0;
	if (distribution == "permuted") {
		for (idx_t i = 0; i < groups; i++) {
			if ((i * 37) % groups == 1) {
				inverse = i;
				break;
			}
		}
		Check(inverse > 0, "permutation multiplier is not invertible");
	}
	auto values = expected.Collection().GetRows();
	for (idx_t key = 0; key < expected.Collection().Count(); key++) {
		idx_t sum;
		if (distribution == "permuted") {
			auto first = (key * inverse) % groups;
			sum = repeats * first + groups * repeats * (repeats - 1) / 2;
		} else {
			auto first = (distribution == "ascending" ? key : groups - 1 - key) * repeats;
			sum = repeats * (2 * first + repeats - 1) / 2;
		}
		Check(Value::NotDistinctFrom(values.GetValue(0, key), Value::BIGINT(int64_t(key))), "independent key mismatch");
		Check(Value::NotDistinctFrom(values.GetValue(1, key), Value::BIGINT(int64_t(repeats))),
		      "independent count mismatch");
		Check(Value::NotDistinctFrom(values.GetValue(2, key), Value::HUGEINT(hugeint_t(int64_t(sum)))),
		      "independent sum mismatch");
	}
}

static void Verify(QueryResult &actual, QueryResult &expected) {
	Check(!actual.HasError(), actual.HasError() ? actual.GetError() : "");
	Check(actual.GetTypes() == expected.GetTypes(), "result type mismatch");
	Check(actual.Collection().Count() == expected.Collection().Count(), "result row count mismatch");
	auto got = actual.Collection().GetRows();
	auto want = expected.Collection().GetRows();
	for (idx_t row = 0; row < actual.Collection().Count(); row++) {
		for (idx_t column = 0; column < actual.ColumnCount(); column++) {
			Check(Value::NotDistinctFrom(got.GetValue(column, row), want.GetValue(column, row)),
			      "complete group aggregate result mismatch");
		}
	}
}

static void DumpProfile(Connection &con, idx_t variant, idx_t repeat) {
	QueryProfiler::Get(*con.context).GetRootUnderLock([&](optional_ptr<ProfilingNode> root) {
		Check(bool(root), "profile tree missing");
		vector<reference<ProfilingNode>> pending {*root};
		idx_t node_id = 0;
		while (!pending.empty()) {
			auto &node = pending.back().get();
			pending.pop_back();
			auto &info = node.GetOperatorMetrics();
			std::cout << "{\"event\":\"profile\",\"variant\":" << variant << ",\"repeat\":" << repeat
			          << ",\"node\":" << node_id++ << ",\"operator\":\"" << PhysicalOperatorToString(info.operator_type)
			          << "\",\"rows\":" << info.elements_returned << ",\"rows_scanned\":" << info.rows_scanned
			          << ",\"row_groups_scanned\":" << info.row_groups_scanned << ",\"operator_seconds\":" << info.time
			          << ",\"buffer_peak_bytes\":" << info.system_peak_buffer_manager_memory
			          << ",\"temp_peak_bytes\":" << info.system_peak_temp_directory_size << "}\n";
			for (auto &child : node.children) {
				pending.push_back(*child);
			}
		}
	});
}

int main(int argc, char **argv) {
	try {
		Check(argc == 6 || (argc == 7 && (string(argv[6]) == "wrong_root" || string(argv[6]) == "preflight")),
		      "usage: probe ascending|descending|permuted THREADS K GROUPS EXISTING_OUTPUT [wrong_root|preflight]");
		const bool wrong_root = argc == 7 && string(argv[6]) == "wrong_root";
		const bool preflight = argc == 7 && string(argv[6]) == "preflight";
		const string distribution = argv[1];
		const idx_t threads = std::stoull(argv[2]), limit = std::stoull(argv[3]), groups = std::stoull(argv[4]);
		const idx_t rows = 300000;
		Check((distribution == "ascending" || distribution == "descending" || distribution == "permuted") &&
		          (threads == 1 || threads == 2) && (limit == 4 || limit == 1000) && (groups == 60000 || groups == 8) &&
		          rows % groups == 0,
		      "invalid bounded measurement case");
		string key;
		if (distribution == "ascending") {
			key = "i//" + std::to_string(rows / groups);
		} else if (distribution == "descending") {
			key = std::to_string(groups - 1) + "-i//" + std::to_string(rows / groups);
		} else {
			key = "(i*37)%" + std::to_string(groups);
		}
		const string setup = "CREATE TABLE measure_source AS SELECT (" + key + ")::BIGINT k,i::BIGINT v FROM range(" +
		                     std::to_string(rows) + ") r(i); ANALYZE measure_source";
		const string sql =
		    "SELECT k,count(*) n,sum(v) s FROM measure_source GROUP BY k ORDER BY k ASC NULLS LAST LIMIT " +
		    std::to_string(limit);
		DuckDB db(nullptr), oracle_db(nullptr);
		Connection con(db), oracle(oracle_db);
		Query(con,
		      "SET threads=" + std::to_string(threads) +
		          "; SET external_threads=1; SET memory_limit='512MB'; "
		          "SET debug_enable_cbo=false; SET disabled_optimizers='compressed_materialization,group_by_top_key'; "
		          "SET max_execution_time=10000; SET autoload_known_extensions=false; SET "
		          "autoinstall_known_extensions=false");
		Query(oracle,
		      "SET threads=1; SET external_threads=1; SET memory_limit='512MB'; SET debug_enable_cbo=false; "
		      "SET disabled_optimizers='compressed_materialization,group_by_top_key'; SET max_execution_time=10000");
		Check(TaskScheduler::GetScheduler(*con.context).NumberOfThreads() == threads,
		      "scheduler thread count mismatch");
		Query(con, setup);
		Query(oracle, setup);
		auto expected = oracle.Query(sql);
		Check(!expected->HasError(), expected->HasError() ? expected->GetError() : "");
		VerifyOracle(*expected, distribution, groups, limit, rows);
		std::ofstream(string(argv[5]) + "/fixture.sql") << setup << ";\n" << sql << ";\n";
		vector<FixedPlan> plans;
		for (bool pruned : {false, true}) {
			plans.push_back(BuildFixed(con, sql, pruned, threads, argv[5]));
		}
		plans.push_back(BuildAuto(con, sql, threads, argv[5]));
		auto &config = ClientConfig::GetConfig(*con.context);
		ResetCollector reset {config};
		optional_ptr<const PhysicalOperator> selected_root;
		idx_t collections = 0;
		auto execute = [&](idx_t variant, const string &phase, idx_t cohort, idx_t pair, idx_t block, idx_t slot) {
			Check(phase == "profile" || !config.enable_profiler, "profiling must be disabled for timing");
			selected_root = wrong_root ? plans[(variant + 1) % plans.size()].root : plans[variant].root;
			config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
				Check(&data.physical_plan->Root() == selected_root.get(), "fixed execution root identity mismatch");
				collections++;
				return PhysicalResultCollector::GetResultCollector(context, data);
			};
			auto start = std::chrono::steady_clock::now();
			auto result = plans[variant].prepared->Execute();
			auto end = std::chrono::steady_clock::now();
			config.get_result_collector = nullptr;
			Verify(*result, *expected);
			const auto ms = std::chrono::duration<double, std::milli>(end - start).count();
			std::cout << "{\"event\":\"execution\",\"phase\":\"" << phase << "\",\"variant\":" << variant
			          << ",\"cohort\":" << cohort << ",\"pair\":" << pair << ",\"block\":" << block
			          << ",\"slot\":" << slot << ",\"milliseconds\":" << ms << ",\"verified\":true}\n";
		};
		Query(con, "SET enable_profiling='no_output'");
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			for (idx_t variant : {idx_t(0), idx_t(1), idx_t(2)}) {
				execute(variant, "profile", 0, 0, repeat, variant);
				DumpProfile(con, variant, repeat);
			}
		}
		Query(con, "RESET enable_profiling");
		if (preflight) {
			Check(collections == 6, "unexpected preflight exact-root execution count");
			std::cout << "{\"event\":\"complete\",\"fixed_executions\":" << collections << "}\n";
			return 0;
		}
		std::cout << "{\"event\":\"idle\",\"seconds\":60}" << std::endl;
		std::this_thread::sleep_for(std::chrono::seconds(60));
		for (idx_t cohort = 0; cohort < 2; cohort++) {
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				for (idx_t variant : {idx_t(0), idx_t(1), idx_t(2)}) {
					execute(variant, "warmup", cohort, 0, repeat, variant);
				}
			}
			for (idx_t pair = 0; pair < 3; pair++) {
				const idx_t first = pair == 2 ? 1 : 0;
				const idx_t second = pair == 0 ? 1 : 2;
				for (idx_t block = 0; block < 7; block++) {
					idx_t slot = 0;
					for (idx_t variant : {first, second, second, first}) {
						execute(variant, "timed", cohort, pair + 1, block, slot++);
					}
				}
			}
		}
		Check(collections == 186, "unexpected exact-root execution count");
		std::cout << "{\"event\":\"complete\",\"fixed_executions\":" << collections << "}\n";
		return 0;
	} catch (std::exception &error) {
		std::cerr << error.what() << '\n';
		return 1;
	}
}
