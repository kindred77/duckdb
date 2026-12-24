#include "duckdb.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_extractor.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"

#include <cmath>
#include <iostream>

using namespace duckdb;

static void DumpRelations(std::ostream &out, const vector<pair<string, RelationStats>> &relations) {
	out << '[';
	for (idx_t i = 0; i < relations.size(); i++) {
		if (i) {
			out << ',';
		}
		auto &entry = relations[i];
		out << "{\"operator\":\"" << entry.first << "\",\"rows\":" << entry.second.GetCardinality().GetDouble()
		    << ",\"domains\":[";
		for (idx_t c = 0; c < entry.second.columns.size(); c++) {
			if (c) {
				out << ',';
			}
			auto &domain = entry.second.columns[c].current_domain;
			out << "{\"count\":" << domain.distinct_count.GetDouble() << ",\"source\":" << int(domain.source) << '}';
		}
		out << "]}";
	}
	out << ']';
}

static void Query(Connection &con, const string &sql) {
	auto result = con.Query(sql);
	if (result->HasError()) {
		throw std::runtime_error(result->GetError());
	}
}

static unique_ptr<LogicalOperator> Bind(Connection &con, const string &sql) {
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	return std::move(planner.plan);
}

int main() {
	try {
		DuckDB db(nullptr);
		Connection con(db);
		Query(con, "SET threads=1; SET autoload_known_extensions=false; SET autoinstall_known_extensions=false; "
		           "SET max_execution_time=30000; CREATE TABLE a AS SELECT (i%2)::INTEGER k FROM range(1000) t(i);"
		           "CREATE TABLE b AS SELECT (2+i%2)::INTEGER k FROM range(1000) t(i); ANALYZE a; ANALYZE b");
		const string sql = "SELECT k,s,count(*) FROM (SELECT k,11 s FROM a UNION ALL SELECT k,22 s FROM b) t "
		                   "GROUP BY k,s";
		con.BeginTransaction();
		auto native_plan = Bind(con, sql);
		optional_ptr<LogicalOperator> aggregate;
		vector<reference<LogicalOperator>> pending {*native_plan};
		while (!pending.empty()) {
			auto &node = pending.back().get();
			pending.pop_back();
			if (node.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				if (aggregate) {
					throw std::runtime_error("expected a single aggregate");
				}
				aggregate = node;
			}
			for (auto &child : node.children) {
				pending.push_back(*child);
			}
		}
		if (!aggregate) {
			throw std::runtime_error("aggregate missing");
		}
		RelationStatsExtractor extractor(*con.context);
		auto native = extractor.Extract(*aggregate);
		if (!native) {
			throw std::runtime_error("native estimate unavailable");
		}
		vector<pair<string, RelationStats>> native_relations;
		pending.push_back(*native_plan);
		while (!pending.empty()) {
			auto &node = pending.back().get();
			pending.pop_back();
			auto relation = extractor.Extract(node);
			if (relation) {
				native_relations.emplace_back(LogicalOperatorToString(node.type), *relation);
			}
			for (auto &child : node.children) {
				pending.push_back(*child);
			}
		}
		Memo memo;
		memo.InsertLogicalPlan(Bind(con, sql));
		GroupExpressionId group_expression;
		for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
			auto id = GroupExpressionId(i);
			if (memo.GetOperatorSnapshot(id).GetOperator().type ==
			    LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				if (group_expression.IsValid()) {
					throw std::runtime_error("expected one Memo aggregate");
				}
				group_expression = id;
			}
		}
		SearchBudget budget(*con.context, 0);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		auto cbo = statistics.GetExpressionStatistics(group_expression);
		vector<pair<string, RelationStats>> cbo_relations;
		for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
			auto id = GroupExpressionId(i);
			auto relation = statistics.GetExpressionStatistics(id);
			cbo_relations.emplace_back(LogicalOperatorToString(memo.GetOperatorSnapshot(id).GetOperator().type),
			                           std::move(relation.relation));
		}
		auto actual = con.Query(sql);
		if (actual->HasError() || actual->Collection().Count() != 4) {
			throw std::runtime_error("actual group count changed");
		}
		vector<bool> seen(4, false);
		auto rows = actual->Collection().GetRows();
		for (idx_t i = 0; i < 4; i++) {
			auto key = rows.GetValue(0, i).GetValue<int32_t>();
			if (key < 0 || key > 3 || seen[key] || rows.GetValue(1, i) != Value::INTEGER(key < 2 ? 11 : 22) ||
			    rows.GetValue(2, i) != Value::BIGINT(500)) {
				throw std::runtime_error("complete grouping tuples changed");
			}
			seen[key] = true;
		}
		std::cout << "{\"native_groups\":" << native->GetCardinality().GetDouble()
		          << ",\"cbo_groups\":" << cbo.relation.GetCardinality().GetDouble()
		          << ",\"actual_groups\":4,\"optional_work\":" << budget.GetConsumedWork() << ",\"native_relations\":";
		DumpRelations(std::cout, native_relations);
		std::cout << ",\"cbo_relations\":";
		DumpRelations(std::cout, cbo_relations);
		std::cout << "}\n";
		if (std::abs(native->GetCardinality().GetDouble() - cbo.relation.GetCardinality().GetDouble()) > 1e-8) {
			throw std::runtime_error("CBO lost native per-arm UNION grouping evidence");
		}
		con.Rollback();
		return 0;
	} catch (std::exception &error) {
		std::cerr << error.what() << '\n';
		return 1;
	}
}
