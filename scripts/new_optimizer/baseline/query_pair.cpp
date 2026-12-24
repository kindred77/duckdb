// Run a sequence of ordinary synchronous queries against independent, identically configured databases.
#include "duckdb.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/planning_observation.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>

using namespace duckdb;

namespace {
using Clock = PlanningObservation::Clock;

int64_t Nanoseconds(Clock::time_point begin, Clock::time_point end) {
	return std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count();
}

struct Arm {
	unique_ptr<DuckDB> db;
	unique_ptr<Connection> con;
	shared_ptr<PlanningObservation> observation;

	Arm(const string &root, const string &temp, const string &extension, bool cbo, bool observe) {
		DBConfig config;
		config.SetOptionByName("allow_unsigned_extensions", true);
		config.SetOptionByName("autoload_known_extensions", false);
		config.SetOptionByName("autoinstall_known_extensions", false);
		config.SetOptionByName("threads", Value::BIGINT(1));
		db = make_uniq<DuckDB>(nullptr, &config);
		con = make_uniq<Connection>(*db);
		Setup("SET temp_directory=" + SQLString::ToString(temp));
		Setup("SET memory_limit='16GB'");
		Setup("SET max_temp_directory_size='64GB'");
		Setup("SET max_execution_time=600000");
		Setup("LOAD " + SQLString::ToString(extension));
		Setup("CREATE SCHEMA test");
		for (string table : {"city", "prod", "cust", "inv", "orders", "returns", "clicks"}) {
			auto file = SQLString::ToString(root + "/data/" + table + ".parquet");
			Setup("CREATE VIEW test." + table + " AS SELECT * FROM read_parquet(" + file + ")");
		}
		Setup(cbo ? "SET debug_enable_cbo=true" : "SET debug_enable_cbo=false");
		if (observe) {
			observation = PlanningObservation::Register(*con->context);
		}
	}

	void Setup(const string &sql) {
		auto result = con->Query(sql);
		result->Complete();
		if (result->HasError()) {
			throw std::runtime_error(result->GetError());
		}
	}

	unique_ptr<QueryResult> Run(const string &sql) {
		if (observation) {
			observation->Reset();
		}
		auto begin = Clock::now();
		auto result = con->Query(sql);
		result->Complete();
		auto end = Clock::now();
		std::cout << '\t' << Nanoseconds(begin, end);
		if (observation && observation->start >= begin && observation->ready >= observation->start &&
		    observation->ready <= end) {
			std::cout << '\t' << Nanoseconds(observation->start, observation->ready) << '\t'
			          << Nanoseconds(observation->ready, end) << '\t' << static_cast<int32_t>(observation->path) << '\t'
			          << (observation->outcome ? static_cast<int32_t>(*observation->outcome) : -1);
		} else {
			std::cout << "\t-1\t-1\t0\t-1";
		}
		return result;
	}
};

string Compare(QueryResult &left, QueryResult &right) {
	if (left.GetTypes() != right.GetTypes() || left.GetNames().size() != right.GetNames().size()) {
		return "schema";
	}
	for (idx_t col = 0; col < left.GetNames().size(); col++) {
		if (left.GetNames()[col].GetIdentifierName() != right.GetNames()[col].GetIdentifierName()) {
			return "name";
		}
	}
	if (left.Collection().Count() != right.Collection().Count()) {
		return "count";
	}
	auto a = left.Collection().GetRows();
	auto b = right.Collection().GetRows();
	for (idx_t row = 0; row < a.size(); row++) {
		for (idx_t col = 0; col < left.GetTypes().size(); col++) {
			if (!Value::NotDistinctFrom(a.GetValue(col, row), b.GetValue(col, row))) {
				return "check_" + std::to_string(row) + "_" + std::to_string(col);
			}
		}
	}
	return "equal";
}
} // namespace

int main(int argc, char **argv) {
	try {
		if (argc != 5 || (string(argv[4]) != "observe" && string(argv[4]) != "plain")) {
			throw std::runtime_error("Expected YihuDB root, fresh temp root, local parquet extension, observe|plain");
		}
		string root = argv[1], temp = argv[2];
		if (!std::filesystem::create_directory(temp)) {
			throw std::runtime_error("Expected fresh temp root");
		}
		bool observe = string(argv[4]) == "observe";
		Arm a(root, temp + "/a", argv[3], false, observe);
		Arm b(root, temp + "/b", argv[3], true, observe);
		string key, sequence;
		bool issues = false;
		bool started = false;
		while (std::cin >> key) {
			started = true;
			if (!(std::cin >> sequence) || sequence.find('A') == string::npos || sequence.find('B') == string::npos) {
				throw std::runtime_error("Expected a paired sequence");
			}
			if (key.size() < 2 || key.front() != 'Q' || key.find_first_not_of("0123456789", 1) != string::npos ||
			    sequence.find_first_not_of("AB") != string::npos) {
				throw std::runtime_error("Invalid query ID or sequence");
			}
			std::ifstream input(root + "/test/queries_full/" + key + ".sql");
			string sql((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
			if (sql.empty()) {
				throw std::runtime_error("Missing or empty SQL " + key);
			}
			unique_ptr<QueryResult> reference;
			for (auto side : sequence) {
				std::cout << key << '\t' << side << std::flush;
				auto &arm = side == 'A' ? a : b;
				auto result = arm.Run(sql);
				if (observe && arm.observation->path != (side == 'A' ? PlanningPath::NATIVE : PlanningPath::CBO)) {
					issues = true;
				}
				if (result->HasError()) {
					issues = true;
					std::cerr << key << " " << side << " " << result->GetError() << std::endl;
					std::cout << "\t-1\terror" << std::endl;
					continue;
				}
				auto verdict = reference ? Compare(*reference, *result) : "first";
				if (reference && verdict != "equal") {
					issues = true;
				}
				std::cout << '\t' << result->Collection().Count() << '\t' << verdict << std::endl;
				if (!reference) {
					reference = std::move(result);
				}
			}
		}
		if (!started || !std::cin.eof()) {
			throw std::runtime_error("Missing or incomplete input");
		}
		return issues ? 2 : 0;
	} catch (const std::exception &ex) {
		std::cerr << ex.what() << std::endl;
		return 1;
	}
}
