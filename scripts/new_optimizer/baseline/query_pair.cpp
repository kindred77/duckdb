// Run a sequence of ordinary synchronous queries against independent, identically configured databases.
#include "duckdb.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/planning_observation.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include <cmath>
#include <numeric>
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

// Break SQL equality ties by the signs of zeroes, including those inside nested values.
int32_t CompareZeroSigns(const Value &a, const Value &b) {
	if (a.IsNull()) {
		return 0;
	}
	auto compare_children = [&](const vector<Value> &left, const vector<Value> &right) {
		D_ASSERT(left.size() == right.size());
		for (idx_t i = 0; i < left.size(); i++) {
			auto result = CompareZeroSigns(left[i], right[i]);
			if (result != 0) {
				return result;
			}
		}
		return int32_t(0);
	};
	switch (a.type().InternalType()) {
	case PhysicalType::DOUBLE:
	case PhysicalType::FLOAT: {
		auto x = a.GetValue<double>();
		if (x != 0) {
			return 0;
		}
		return int32_t(std::signbit(b.GetValue<double>())) - int32_t(std::signbit(x));
	}
	case PhysicalType::STRUCT:
		return compare_children(StructValue::GetChildren(a), StructValue::GetChildren(b));
	case PhysicalType::LIST:
		return compare_children(ListValue::GetChildren(a), ListValue::GetChildren(b));
	case PhysicalType::ARRAY:
		return compare_children(ArrayValue::GetChildren(a), ArrayValue::GetChildren(b));
	default:
		return 0;
	}
}

bool SameValue(const Value &a, const Value &b) {
	return Value::NotDistinctFrom(a, b) && CompareZeroSigns(a, b) == 0;
}

bool SameRow(const ColumnDataRowCollection &a, idx_t i, const ColumnDataRowCollection &b, idx_t j, idx_t width) {
	for (idx_t col = 0; col < width; col++) {
		if (!SameValue(a.GetValue(col, i), b.GetValue(col, j))) {
			return false;
		}
	}
	return true;
}

vector<idx_t> SortedRows(const ColumnDataRowCollection &rows, idx_t begin, idx_t end, idx_t width) {
	vector<idx_t> indices(end - begin);
	std::iota(indices.begin(), indices.end(), begin);
	std::sort(indices.begin(), indices.end(), [&](idx_t i, idx_t j) {
		for (idx_t col = 0; col < width; col++) {
			auto x = rows.GetValue(col, i), y = rows.GetValue(col, j);
			if (Value::NotDistinctFrom(x, y)) {
				auto order = CompareZeroSigns(x, y);
				if (order != 0) {
					return order < 0;
				}
				continue;
			}
			if (x.IsNull() || y.IsNull()) {
				return x.IsNull();
			}
			return x < y;
		}
		return false;
	});
	return indices;
}

struct SortKey {
	idx_t column;
	bool descending;
	bool nulls_first;
};

string CompareGroups(ClientContext &context, const string &sql, const vector<Identifier> &names,
                     const ColumnDataRowCollection &a, const ColumnDataRowCollection &b) {
	Parser parser(context);
	parser.ParseQuery(sql);
	if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::SELECT_STATEMENT) {
		return "check_statement";
	}
	vector<SortKey> keys;
	bool limited = false;
	for (auto &modifier : parser.statements[0]->Cast<SelectStatement>().node->modifiers) {
		if (modifier->type == LimitModifier::TYPE) {
			limited = true;
		}
		if (modifier->type != OrderModifier::TYPE) {
			continue;
		}
		for (auto &order : modifier->Cast<OrderModifier>().orders) {
			if (order.expression->GetExpressionClass() != ColumnRefExpression::TYPE) {
				return "check_key";
			}
			auto &ref = order.expression->Cast<ColumnRefExpression>();
			if (ref.IsQualified()) {
				return "check_key";
			}
			auto &name = ref.GetColumnName();
			if (std::count(names.begin(), names.end(), name) != 1) {
				return "check_key";
			}
			auto column = std::find(names.begin(), names.end(), name) - names.begin();
			keys.push_back({static_cast<idx_t>(column), order.type == OrderType::DESCENDING,
			                order.null_order == OrderByNullType::NULLS_FIRST});
		}
	}

	for (idx_t row = 0; row < a.size(); row++) {
		bool boundary = false;
		for (auto &key : keys) {
			auto current = a.GetValue(key.column, row);
			if (!Value::NotDistinctFrom(current, b.GetValue(key.column, row))) {
				return "check_order";
			}
			if (!row || boundary) {
				continue;
			}
			auto previous = a.GetValue(key.column, row - 1);
			if (Value::NotDistinctFrom(previous, current)) {
				continue;
			}
			boundary = true;
			bool valid = previous.IsNull() || current.IsNull()
			                 ? previous.IsNull() == key.nulls_first
			                 : (key.descending ? current < previous : previous < current);
			if (!valid) {
				return "check_order";
			}
		}

		if (SameRow(a, row, b, row, names.size())) {
			continue;
		}
		// Compare the entire remaining tie group, preserving duplicate counts.
		idx_t end = row + 1;
		while (end < a.size() && std::all_of(keys.begin(), keys.end(), [&](const SortKey &key) {
			       return Value::NotDistinctFrom(a.GetValue(key.column, row), a.GetValue(key.column, end));
		       })) {
			end++;
		}
		auto left = SortedRows(a, row, end, names.size()), right = SortedRows(b, row, end, names.size());
		for (idx_t i = 0; i < left.size(); i++) {
			if (!SameRow(a, left[i], b, right[i], names.size())) {
				return limited ? "check_boundary" : "check_values";
			}
		}
		row = end - 1;
	}
	return "equal";
}

string Compare(ClientContext &context, const string &sql, QueryResult &left, QueryResult &right) {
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
		if (!SameRow(a, row, b, row, left.GetTypes().size())) {
			return CompareGroups(context, sql, left.GetNames(), a, b);
		}
	}
	return "equal";
}
} // namespace

int main(int argc, char **argv) {
	try {
		const bool custom_budget = argc == 6 && string(argv[4]) == "observe";
		string mode = argc == 5 || custom_budget ? argv[4] : "";
		const string budget = custom_budget ? argv[5] : "0";
		if (budget.empty() || budget.find_first_not_of("0123456789") != string::npos) {
			throw std::runtime_error("Expected a non-negative CBO budget");
		}
		const bool release_cache = mode == "observe-release";
		const bool seed_only = mode == "observe-seed";
		if (release_cache || seed_only) {
			mode = "observe";
		}
		if (mode != "observe" && mode != "plain" && mode != "aa" && mode != "native-toggle" && mode != "cbo-toggle") {
			throw std::runtime_error("Expected YihuDB root, fresh temp root, local parquet extension, "
			                         "observe [budget]|observe-release|observe-seed|plain|aa|native-toggle|cbo-toggle");
		}
		string root = argv[1], temp = argv[2];
		if (!std::filesystem::create_directory(temp)) {
			throw std::runtime_error("Expected fresh temp root");
		}
		bool first_cbo = mode == "cbo-toggle";
		bool second_cbo = mode != "aa" && mode != "native-toggle";
		Arm a(root, temp + "/a", argv[3], first_cbo, mode == "observe" || mode == "aa");
		Arm b(root, temp + "/b", argv[3], second_cbo, mode != "plain");
		if (seed_only || custom_budget) {
			b.Setup("SET debug_cbo_budget=" + budget);
		}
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
			if (release_cache && sequence.size() != 2) {
				throw std::runtime_error("Cache release is only for direct diagnostic pairs");
			}
			std::ifstream input(root + "/test/queries_full/" + key + ".sql");
			string sql((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
			if (sql.empty()) {
				throw std::runtime_error("Missing or empty SQL " + key);
			}
			unique_ptr<QueryResult> reference;
			bool failed = false;
			for (auto side : sequence) {
				if (failed && mode == "observe" && sequence.size() > 2) {
					break;
				}
				std::cout << key << '\t' << side << std::flush;
				auto &arm = side == 'A' ? a : b;
				auto result = arm.Run(sql);
				bool cbo = side == 'A' ? first_cbo : second_cbo;
				if (arm.observation && arm.observation->path != (cbo ? PlanningPath::CBO : PlanningPath::NATIVE)) {
					failed = true;
				}
				if (release_cache) {
					// Reapply the same limit to release idle blocks before the other database runs.
					auto &manager = BufferManager::GetBufferManager(*arm.con->context);
					manager.SetMemoryLimit(manager.GetMaxMemory());
				}
				if (result->HasError()) {
					failed = true;
					std::cerr << key << " " << side << " " << result->GetError() << std::endl;
					std::cout << "\t-1\terror" << std::endl;
					continue;
				}
				auto verdict = reference ? Compare(*a.con->context, sql, *reference, *result) : "first";
				if (reference && verdict != "equal") {
					failed = true;
				}
				std::cout << '\t' << result->Collection().Count() << '\t' << verdict << std::endl;
				if (!reference) {
					reference = std::move(result);
				}
			}
			issues |= failed;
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
