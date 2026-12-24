#include "duckdb.hpp"
#include "duckdb/optimizer/cbo/optimizer/cost_based_optimizer.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/storage/buffer_manager.hpp"

#include <chrono>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sys/resource.h>

using namespace duckdb;
using Clock = std::chrono::steady_clock;

static void Check(bool valid, const string &message) {
	if (!valid) {
		throw std::runtime_error(message);
	}
}

static void Query(Connection &con, const string &sql) {
	auto result = con.Query(sql);
	Check(!result->HasError(), result->HasError() ? result->GetError() : "");
}

static uint64_t ResidentKB() {
	std::ifstream status("/proc/self/status");
	string line;
	while (std::getline(status, line)) {
		if (line.find("VmRSS:") == 0) {
			return std::stoull(line.substr(6));
		}
	}
	throw std::runtime_error("missing VmRSS");
}

static double CPUSeconds(const timeval &value) {
	return double(value.tv_sec) + double(value.tv_usec) / 1000000.0;
}

static int64_t Inverse(int64_t value, int64_t modulus) {
	int64_t a = value, b = modulus, x = 1, y = 0;
	while (b) {
		auto quotient = a / b;
		auto remainder = a % b;
		a = b;
		b = remainder;
		auto next = x - quotient * y;
		x = y;
		y = next;
	}
	Check(a == 1, "fixture permutation is not invertible");
	return (x % modulus + modulus) % modulus;
}

struct Candidate {
	unique_ptr<PreparedStatement> prepared;
	optional_ptr<const PhysicalOperator> root;
	CostBasedOptimizerInfo info;
	double bind_select_build_ms = 0;
	idx_t sort_width = 0;
};

static Candidate Build(Connection &con, const string &sql, const string &kind, const string &output) {
	Candidate result;
	result.prepared = con.Prepare(sql);
	Check(!result.prepared->HasError(), result.prepared->HasError() ? result.prepared->GetError() : "");
	con.BeginTransaction();
	auto start = Clock::now();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto logical = std::move(planner.plan);
	if (kind == "compressed") {
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(logical));
		Optimizer native(*planner.binder, *con.context);
		SearchBudget budget(*con.context, 300000);
		NativeRuleRegistry registry;
		RegisterNativeCompressionRules(registry);
		NativeRuleSearch rules(native, memo, budget, registry);
		Check(rules.Explore() == SchedulerResult::COMPLETED, "compression generation exhausted quota");
		Check(!rules.GetCandidateRecords().empty(), "no compressed alternative");
		unordered_map<idx_t, GroupExpressionId> choices;
		for (auto &record : rules.GetCandidateRecords()) {
			choices.emplace(memo.ResolveGroup(record.target).index, record.insertion.expression);
		}
		logical = NativeRuleFragment::ExtractLogicalPlan(
		    memo, root,
		    [&](GroupId group) {
			    auto entry = choices.find(group.index);
			    return entry == choices.end() ? GroupExpressionId() : entry->second;
		    },
		    budget, *planner.binder);
	}
	CostBasedOptimizerOptions options;
	options.optional_work_limit = kind == "auto" ? 300000 : 0;
	CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
	auto physical = optimizer.Optimize(std::move(logical));
	result.info = optimizer.GetInfo();
	result.bind_select_build_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(result.prepared->GetName()));
	owner.physical_plan = std::move(physical);
	owner.properties.always_require_rebind = false;
	result.root = owner.physical_plan->Root();
	idx_t sorts = 0;
	vector<reference<const PhysicalOperator>> pending {*result.root};
	while (!pending.empty()) {
		auto &op = pending.back().get();
		pending.pop_back();
		if (op.type == PhysicalOperatorType::ORDER_BY) {
			sorts++;
			Check(op.children.size() == 1, "unexpected sort arity");
			for (auto &type : op.children[0].get().GetTypes()) {
				result.sort_width += GetTypeIdSize(type.InternalType());
			}
		}
		for (auto &child : op.children) {
			pending.push_back(child);
		}
	}
	Check(sorts == 1, "candidate must contain exactly one native sort");
	std::ofstream plan(output + "/" + kind + "_plan.txt");
	plan << result.root->ToString(con.context.get());
	con.Commit();
	return result;
}

static void Verify(QueryResult &result, idx_t rows, idx_t strings, int64_t inverse) {
	Check(!result.HasError(), result.HasError() ? result.GetError() : "");
	Check(result.ColumnCount() == strings + 2 && result.Collection().Count() == rows, "result layout/count mismatch");
	Check(result.GetTypes()[0] == LogicalType::BIGINT && result.GetTypes()[1] == LogicalType::BIGINT,
	      "integer metadata");
	for (idx_t j = 0; j < strings; j++) {
		Check(result.GetTypes()[j + 2] == LogicalType::VARCHAR, "string metadata");
	}
	auto values = result.Collection().GetRows();
	for (idx_t row = 0; row < rows; row++) {
		auto id = int64_t(row) * inverse % int64_t(rows);
		Check(values.GetValue(0, row).GetValue<int64_t>() == int64_t(row), "sort key mismatch");
		Check(values.GetValue(1, row).GetValue<int64_t>() == id, "row identity mismatch");
		int64_t power = 10;
		for (idx_t j = 1; j <= strings; j++) {
			if (j > 1) {
				power *= 100;
			}
			auto value = values.GetValue(j + 1, row);
			if (id % int64_t(16 + j) == 0) {
				Check(value.IsNull(), "NULL payload mismatch");
			} else {
				auto text = std::to_string(id % power);
				text.insert(0, 2 * j - 1 - text.size(), '0');
				Check(!value.IsNull() && value.GetValue<string>() == text, "string payload mismatch");
			}
		}
	}
}

int main(int argc, char **argv) {
	try {
		Check(argc == 6, "usage: measure_compression ROWS STRINGS CYCLES COHORTS OUTPUT");
		idx_t rows = std::stoull(argv[1]), strings = std::stoull(argv[2]);
		idx_t cycles = std::stoull(argv[3]), cohorts = std::stoull(argv[4]);
		Check(rows > 1 && strings <= 6, "fixture bounds");
		string output = argv[5];
		auto inverse = Inverse(7919, int64_t(rows));
		DuckDB db(nullptr);
		Connection con(db);
		Query(con, "SET threads=1; SET memory_limit='1GB'; SET autoload_known_extensions=false; "
		           "SET autoinstall_known_extensions=false; SET enable_logging=true; SET warnings_as_errors=true; "
		           "SET max_execution_time=30000");
		string fixture = "CREATE TABLE calibration AS SELECT (i*7919)%" + std::to_string(rows) + " AS k,i AS id";
		string sql = "SELECT k,id";
		int64_t power = 10;
		for (idx_t j = 1; j <= strings; j++) {
			if (j > 1) {
				power *= 100;
			}
			auto name = "s" + std::to_string(j);
			fixture += ",CASE WHEN i%" + std::to_string(16 + j) + "=0 THEN NULL ELSE lpad((i%" + std::to_string(power) +
			           ")::VARCHAR," + std::to_string(2 * j - 1) + ",'0') END AS " + name;
			sql += "," + name;
		}
		fixture += " FROM range(" + std::to_string(rows) + ") t(i); ANALYZE calibration;";
		sql += " FROM calibration ORDER BY k,id";
		std::ofstream(output + "/fixture.sql") << fixture << '\n';
		std::ofstream(output + "/query.sql") << sql << ";\n";
		Query(con, fixture);
		auto plain = Build(con, sql, "plain", output);
		auto compressed = Build(con, sql, "compressed", output);
		auto automatic = Build(con, sql, "auto", output);
		Check(compressed.sort_width < plain.sort_width, "compression did not narrow the sort tuple");
		Check(automatic.sort_width == plain.sort_width || automatic.sort_width == compressed.sort_width,
		      "automatic plan is outside the two-candidate oracle");
		optional_ptr<const PhysicalOperator> expected_root;
		idx_t collections = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			Check(&data.physical_plan->Root() == expected_root.get(), "fixed physical plan was replaced");
			collections++;
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		std::cout << std::setprecision(17) << "{\"rows\":" << rows << ",\"strings\":" << strings
		          << ",\"plain_cost\":" << plain.info.selected_cost
		          << ",\"compressed_cost\":" << compressed.info.selected_cost
		          << ",\"auto_cost\":" << automatic.info.selected_cost << ",\"auto_choice\":\""
		          << (automatic.sort_width == plain.sort_width ? "plain" : "compressed")
		          << "\",\"plain_width\":" << plain.sort_width << ",\"compressed_width\":" << compressed.sort_width
		          << ",\"bind_select_build_ms\":[" << plain.bind_select_build_ms << ','
		          << compressed.bind_select_build_ms << ',' << automatic.bind_select_build_ms << "],\"samples\":[";
		bool first = true;
		for (idx_t cohort = 0; cohort < cohorts; cohort++) {
			for (auto candidate_ref : vector<reference<Candidate>> {plain, compressed}) {
				auto &candidate = candidate_ref.get();
				for (idx_t repeat = 0; repeat < 2; repeat++) {
					expected_root = candidate.root;
					auto result = candidate.prepared->Execute();
					Verify(*result, rows, strings, inverse);
				}
			}
			for (idx_t cycle = 0; cycle < cycles; cycle++) {
				for (idx_t position = 0; position < 4; position++) {
					bool use_compressed = position == 1 || position == 2;
					auto &candidate = use_compressed ? compressed : plain;
					expected_root = candidate.root;
					rusage before {}, after {};
					Check(getrusage(RUSAGE_SELF, &before) == 0, "rusage before");
					auto start = Clock::now();
					auto result = candidate.prepared->Execute();
					Check(!result->HasError(), result->HasError() ? result->GetError() : "");
					Check(result->Collection().Count() == rows, "materialized row count");
					auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
					Check(getrusage(RUSAGE_SELF, &after) == 0, "rusage after");
					auto resident = ResidentKB();
					auto buffer = BufferManager::GetBufferManager(*con.context).GetUsedMemory();
					Verify(*result, rows, strings, inverse);
					std::cout << (first ? "" : ",") << "{\"cohort\":" << cohort << ",\"cycle\":" << cycle
					          << ",\"position\":" << position << ",\"variant\":\""
					          << (use_compressed ? "compressed" : "plain") << "\",\"execution_ms\":" << elapsed
					          << ",\"user_cpu_ms\":"
					          << (CPUSeconds(after.ru_utime) - CPUSeconds(before.ru_utime)) * 1000
					          << ",\"system_cpu_ms\":"
					          << (CPUSeconds(after.ru_stime) - CPUSeconds(before.ru_stime)) * 1000
					          << ",\"rss_at_result_kb\":" << resident << ",\"process_peak_rss_kb\":" << after.ru_maxrss
					          << ",\"buffer_at_result_bytes\":" << buffer
					          << ",\"os_inblock_delta\":" << after.ru_inblock - before.ru_inblock
					          << ",\"os_outblock_delta\":" << after.ru_oublock - before.ru_oublock
					          << ",\"verified\":true}";
					first = false;
				}
			}
		}
		config.get_result_collector = nullptr;
		Check(collections == cohorts * (4 + 4 * cycles), "unexpected collection count");
		std::cout << "],\"verified_executions\":" << collections << "}\n";
	} catch (const std::exception &error) {
		std::cerr << error.what() << '\n';
		return 1;
	}
}
