#include "catch.hpp"
#include "yihudb_fixture.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/operator/aggregate/physical_hash_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_perfecthash_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_ungrouped_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_window.hpp"
#include "duckdb/execution/operator/filter/physical_filter.hpp"
#include "duckdb/execution/operator/join/physical_hash_join.hpp"
#include "duckdb/execution/operator/order/physical_order.hpp"
#include "duckdb/execution/operator/order/physical_top_n.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

using namespace duckdb;

namespace {
// Discovery keys deliberately omit values and aliases. Never use them for kernel binding.
string Shape(const Expression &expr) {
	auto name = EnumUtil::ToString(expr.GetExpressionType());
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_REF:
		name = "ref" + to_string(expr.Cast<BoundReferenceExpression>().Index());
		break;
	case ExpressionClass::BOUND_FUNCTION: {
		auto &fn = expr.Cast<BoundFunctionExpression>();
		if (BoundCastExpression::IsCast(expr)) {
			name = BoundCastExpression::IsTryCast(fn) ? "try_cast" : "cast";
		} else if (expr.GetExpressionType() == ExpressionType::BOUND_FUNCTION) {
			name = fn.Function().GetName().GetIdentifierName();
		}
		break;
	}
	case ExpressionClass::BOUND_AGGREGATE: {
		auto &agg = expr.Cast<BoundAggregateExpression>();
		name = agg.Function().GetName().GetIdentifierName();
		if (agg.IsDistinct()) {
			name += "_distinct";
		}
		if (agg.GetFilter()) {
			name += "_filtered";
		}
		break;
	}
	default:
		break;
	}
	vector<string> args;
	ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) { args.push_back(Shape(child)); });
	if (!args.empty()) {
		name += "(" + StringUtil::Join(args, ";") + ")";
	}
	return name + ":" + expr.GetReturnType().ToString();
}

void Inventory(const PhysicalOperator &op, const string &key, const string &path) {
	auto prefix = key + "|" + path + "|" + EnumUtil::ToString(op.type) + "|";
	auto emit = [&](const string &role, const string &shape) {
		std::printf("INV|%s%s|%s\n", prefix.c_str(), role.c_str(), shape.c_str());
	};
	emit("node", "");
	auto list = [&](const string &role, const vector<unique_ptr<Expression>> &items) {
		for (auto &item : items) {
			emit(role, Shape(*item));
		}
	};
	switch (op.type) {
	case PhysicalOperatorType::TABLE_SCAN: {
		auto &filters = op.Cast<PhysicalTableScan>().table_filters;
		if (filters) {
			filters->VisitFilters([&](const TableFilter &f, array_ptr<const ProjectionIndex>) {
				if (f.filter_type == ExpressionFilter::TYPE) {
					emit("pushdown", Shape(*f.Cast<ExpressionFilter>().expr));
				} else {
					emit("pushdown", "other");
				}
			});
		}
		break;
	}
	case PhysicalOperatorType::FILTER: {
		auto &expr = *op.Cast<PhysicalFilter>().expression;
		emit(selfevol::FilterBinding::Lower(expr) ? "lowerable" : "predicate", Shape(expr));
		break;
	}
	case PhysicalOperatorType::PROJECTION:
		for (auto &expr : op.Cast<PhysicalProjection>().select_list) {
			emit(expr->GetExpressionClass() == ExpressionClass::BOUND_REF ? "pass" : "compute", Shape(*expr));
		}
		break;
	case PhysicalOperatorType::UNGROUPED_AGGREGATE:
		list("update", op.Cast<PhysicalUngroupedAggregate>().aggregates);
		break;
	case PhysicalOperatorType::HASH_GROUP_BY: {
		auto &data = op.Cast<PhysicalHashAggregate>().grouped_aggregate_data;
		list("group", data.groups);
		list("update", data.aggregates);
		break;
	}
	case PhysicalOperatorType::PERFECT_HASH_GROUP_BY: {
		auto &data = op.Cast<PhysicalPerfectHashAggregate>();
		list("group", data.groups);
		list("update", data.aggregates);
		break;
	}
	case PhysicalOperatorType::HASH_JOIN: {
		auto &join = op.Cast<PhysicalHashJoin>();
		for (auto &cond : join.conditions) {
			if (cond.IsComparison()) {
				emit("join", EnumUtil::ToString(cond.GetComparisonType()) + "(" + Shape(*cond.LeftReference()) + ";" +
				                 Shape(*cond.RightReference()) + ")");
			} else {
				emit("join", Shape(cond.GetJoinExpression()));
			}
		}
		if (join.predicate) {
			emit("residual", Shape(*join.predicate));
		}
		break;
	}
	case PhysicalOperatorType::WINDOW:
		list("window", op.Cast<PhysicalWindow>().select_list);
		break;
	case PhysicalOperatorType::TOP_N:
	case PhysicalOperatorType::ORDER_BY: {
		auto &orders =
		    op.type == PhysicalOperatorType::TOP_N ? op.Cast<PhysicalTopN>().orders : op.Cast<PhysicalOrder>().orders;
		for (auto &order : orders) {
			emit("sort", Shape(*order.expression));
		}
		break;
	}
	default:
		break;
	}
	idx_t i = 0;
	for (auto &child : op.children) {
		Inventory(child.get(), key, path + "." + to_string(i++));
	}
}

void Measure(ProfilingNode &node, const string &key, const string &path) {
	auto &m = node.GetOperatorMetrics();
	std::printf("MEASURE|%s|%s|%s|%llu|%llu|%.6f\n", key.c_str(), path.c_str(),
	            EnumUtil::ToString(m.operator_type).c_str(), (unsigned long long)m.elements_returned,
	            (unsigned long long)m.rows_scanned, m.time * 1000);
	for (idx_t i = 0; i < node.GetChildCount(); i++) {
		Measure(*node.GetChild(i), key, path + "." + to_string(i));
	}
}
} // namespace

TEST_CASE("Self evolution YihuDB inventory", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	auto ids = std::getenv("YIHUDB_INVENTORY_IDS");
	idx_t total = 0;
	for (int i = 1; i <= 810; i++) {
		auto key = "Q" + string(i < 10 ? "0" : "") + to_string(i);
		if (ids && ("," + string(ids) + ",").find("," + key + ",") == string::npos) {
			continue;
		}
		std::ifstream file(string(root) + "/test/queries_full/" + key + ".sql");
		if (!file.good()) {
			continue;
		}
		INFO(key);
		std::stringstream buffer;
		buffer << file.rdbuf();
		auto sql = buffer.str();
		auto statements = con.ExtractStatements(sql);
		REQUIRE(statements.size() == 1);
		REQUIRE(statements.front()->type == StatementType::SELECT_STATEMENT);
		con.context->RunFunctionInTransaction([&] {
			Planner planner(*con.context);
			planner.CreatePlan(std::move(statements.front()));
			planner.Optimize();
			PhysicalPlanGenerator generator(*con.context);
			auto plan = generator.Plan(std::move(planner.plan));
			Inventory(plan->Root(), key, "0");
		});
		total++;
		std::fflush(stdout);
		if (!ids) {
			continue;
		}
		REQUIRE_NO_FAIL(con.Query("SET enable_profiling='no_output'"));
		for (int round = 1; round <= 2; round++) {
			auto start = std::chrono::steady_clock::now();
			auto result = con.Query(sql);
			auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			REQUIRE_NO_FAIL(std::move(result));
			auto label = key + "|" + to_string(round);
			std::printf("WALL|%s|%.6f\n", label.c_str(), ms);
			QueryProfiler::Get(*con.context).GetRootUnderLock([&](optional_ptr<ProfilingNode> profile) {
				REQUIRE(profile);
				REQUIRE(profile->GetChildCount() == 1);
				Measure(*profile->GetChild(0), label, "0");
			});
			std::fflush(stdout);
		}
		con.DisableProfiling();
	}
	REQUIRE(total == (ids ? StringUtil::Split(ids, ',').size() : 804));
}
