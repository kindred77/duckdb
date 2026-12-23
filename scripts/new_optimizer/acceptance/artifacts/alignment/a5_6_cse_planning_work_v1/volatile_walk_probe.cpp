#include "duckdb.hpp"
#include "duckdb/optimizer/cse_optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include <iostream>

using namespace duckdb;

int main() {
	DuckDB database(nullptr);
	Connection connection(database);
	auto created = connection.Query("SET threads=1; CREATE TABLE native_cse(s VARCHAR, t VARCHAR)");
	if (created->HasError()) {
		created->ThrowError();
	}
	connection.BeginTransaction();
	const vector<pair<string, string>> queries {
	    {"repeated", "SELECT lower(s), lower(s) FROM native_cse"},
	    {"nested", "SELECT length(lower(upper(lower(s)))), length(lower(upper(lower(s)))) FROM native_cse"},
	    {"distinct", "SELECT lower(s), lower(t), upper(s), upper(t) FROM native_cse"},
	    {"conditional", "SELECT coalesce(t, lower(s)), lower(s), coalesce(t, lower(s)) FROM native_cse"},
	    {"guarded", "SELECT t::INTEGER, t::INTEGER, random(), random() FROM native_cse"},
	    {"mixed", "SELECT random() + length(lower(s)), length(lower(s)) FROM native_cse"},
	    {"aggregate", "SELECT count(lower(s)) FILTER (WHERE lower(s) <> 'x'), "
	                  "max(lower(s)) FILTER (WHERE lower(s) <> 'x') FROM native_cse"},

	};
	for (const auto &entry : queries) {
		Parser parser(*connection.context);
		parser.ParseQuery(entry.second);
		Planner planner(*connection.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto &op = entry.first == "aggregate" ? *planner.plan->children.at(0) : *planner.plan;
		auto bindings = op.children[0]->GetColumnBindings();
		idx_t work = 0;
		auto analysis = CommonSubExpressionOptimizer::Analyze(op, bindings, 1000, [&]() { work++; });
		if (!analysis) {
			throw InternalException("Unexpected opaque expression");
		}
		std::cout << entry.first << '\t' << work << '\t' << analysis->expressions.size();
		for (const auto &candidate : analysis->expressions) {
			std::cout << '\t' << candidate.node_count << ':';
			for (auto node : candidate.occurrences) {
				for (idx_t index : analysis->paths.GetPath(node)) {
					std::cout << index << '.';
				}
				std::cout << '/';
			}
		}
		std::cout << '\n';
	}
	connection.Rollback();
}
