#include "duckdb/selfevol/program/projection_program.hpp"
#include "duckdb/selfevol/lowering/projection_lowering.hpp"
#include "catch.hpp"
#include "duckdb/execution/operator/scan/physical_column_data_scan.hpp"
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
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"
#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#ifdef SELFEVOL_TEST_LLVM
#include "duckdb/selfevol/compiler/compiled_filter.hpp"
#include "duckdb/selfevol/compiler/compiled_projection.hpp"
#endif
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

static bool ReadsTable(const PhysicalOperator &op) {
	if (op.type == PhysicalOperatorType::TABLE_SCAN) {
		return true;
	}
	for (auto &child : op.children) {
		if (ReadsTable(child.get())) {
			return true;
		}
	}
	return false;
}

// Plan-only audit. Never install a version or execute the business query.
static bool CanIndex(const BoundWindowExpression &expr) {
	if (!expr.ArgOrders().empty() || expr.OrderBy().empty()) {
		return false;
	}
	auto &args = expr.GetChildren();
	auto positive = [&](idx_t pos) {
		if (pos >= args.size() || args[pos]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			return false;
		}
		auto &value = args[pos]->Cast<BoundConstantExpression>().GetValue();
		return !value.IsNull() && value.type() == LogicalType::BIGINT && value.GetValue<int64_t>() > 0;
	};
	switch (expr.GetExpressionType()) {
	case ExpressionType::WINDOW_ROW_NUMBER:
		return true;
	case ExpressionType::WINDOW_NTILE:
		return positive(0);
	case ExpressionType::WINDOW_LAG:
		return !expr.IgnoreNulls() && (args.size() == 1 || positive(1)) && (args.size() < 3 || args[2]->IsFoldable());
	default:
		return false;
	}
}
void Coverage(ClientContext &context, const PhysicalOperator &op, const string &prefix) {
	using namespace selfevol;
	vector<BigIntReduction> reductions;
	std::optional<FilterBinding> filter;
	unique_ptr<ProjectionPlan> projection;
	vector<FilterBinding> scan;
	if (op.type == PhysicalOperatorType::HASH_JOIN && std::getenv("YIHUDB_AUDIT_BOUNDARY")) {
		auto &join = op.Cast<PhysicalHashJoin>();
		if (!join.residual_info && !join.predicate && join.conditions.size() == 1 &&
		    (join.join_type == JoinType::INNER || join.join_type == JoinType::LEFT ||
		     join.join_type == JoinType::RIGHT || join.join_type == JoinType::OUTER ||
		     join.join_type == JoinType::SEMI || join.join_type == JoinType::ANTI) &&
		    join.conditions[0].GetComparisonType() == ExpressionType::COMPARE_EQUAL &&
		    join.conditions[0].GetLHS().GetReturnType() == LogicalType::INTEGER &&
		    join.conditions[0].GetRHS().GetReturnType() == LogicalType::INTEGER) {
			filter = FilterBinding::LowerRow(*FilterBinding::DirectPredicate());
		} else if (join.join_type == JoinType::INNER && !join.residual_info) {
			auto expr = FilterExperiment::ChainPredicate(join.conditions);
			if (expr) {
				filter = FilterBinding::LowerRow(*expr);
			}
		}
	} else if (op.type == PhysicalOperatorType::ORDER_BY && std::getenv("YIHUDB_AUDIT_BOUNDARY")) {
		auto &order = op.Cast<PhysicalOrder>();
		if (!order.is_index_sort && !order.orders.empty() && ReadsTable(op)) {
			reductions.push_back(BigIntReduction::TOP_KEYS);
		}
	} else if (op.type == PhysicalOperatorType::WINDOW && std::getenv("YIHUDB_AUDIT_BOUNDARY")) {
		auto &windows = op.Cast<PhysicalWindow>().select_list;
		if (!windows.empty() && std::all_of(windows.begin(), windows.end(), [](const unique_ptr<Expression> &expr) {
			    return CanIndex(expr->Cast<BoundWindowExpression>());
		    })) {
			reductions.push_back(BigIntReduction::TOP_KEYS);
		}
	} else if (op.type == PhysicalOperatorType::TOP_N && std::getenv("YIHUDB_AUDIT_BOUNDARY")) {
		auto &top = op.Cast<PhysicalTopN>();
		// Use the physical binder even when pruning leaves the supported Top-N with no rows.
		if (AggregateExperiment::CanRank(top)) {
			reductions.push_back(BigIntReduction::TOP_KEYS);
		} else if (top.limit && (top.limit > 1 || top.offset > 0 || top.orders.size() > 1) && ReadsTable(op)) {
			auto expr = FilterExperiment::BoundaryPredicate(top.orders);
			if (expr) {
				filter = FilterBinding::LowerRow(*expr);
			}
		}
	} else if (op.type == PhysicalOperatorType::TABLE_SCAN && std::getenv("YIHUDB_AUDIT_SCAN")) {
		auto &filters = op.Cast<PhysicalTableScan>().table_filters;
		bool complete = true;
		if (filters) {
			filters->VisitFilters([&](const TableFilter &f, array_ptr<const ProjectionIndex>) {
				if (!complete || f.filter_type != ExpressionFilter::TYPE) {
					complete = false;
					return;
				}
				auto &expr = *f.Cast<ExpressionFilter>().expr;
				if (FilterBinding::PruningOnly(expr)) {
					return;
				}
				auto binding = FilterBinding::LowerScan(expr);
				if (!binding) {
					complete = false;
					return;
				}
				scan.push_back(std::move(*binding));
			});
		}
		if (!complete) {
			scan.clear();
		}
	} else if (op.type == PhysicalOperatorType::FILTER) {
		filter = std::getenv("YIHUDB_AUDIT_BOUNDARY") ? FilterBinding::LowerRow(*op.Cast<PhysicalFilter>().expression)
		                                              : FilterBinding::Lower(*op.Cast<PhysicalFilter>().expression);
	} else if (op.type == PhysicalOperatorType::PROJECTION) {
		projection = ProjectionLowering::Describe(context, op.Cast<PhysicalProjection>().select_list);
	} else if (op.type == PhysicalOperatorType::COLUMN_DATA_SCAN) {
		auto literals = ProjectionExperiment::Singleton(op.Cast<PhysicalColumnDataScan>());
		if (!literals.empty()) {
			projection = ProjectionLowering::Describe(context, literals);
		}
	} else if (op.type == PhysicalOperatorType::HASH_GROUP_BY && std::getenv("YIHUDB_AUDIT_BOUNDARY")) {
		auto &aggs = op.Cast<PhysicalHashAggregate>().grouped_aggregate_data.aggregates;
		auto &agg = op.Cast<PhysicalHashAggregate>();
		auto &groups = agg.grouped_aggregate_data.groups;
		if (!groups.empty() && groups.size() <= 3 && agg.grouping_sets.size() == 1 &&
		    agg.grouping_sets.front().size() == groups.size() && aggs.size() <= 1) {
			bool supported = true;
			if (!aggs.empty()) {
				auto &count = aggs.front()->Cast<BoundAggregateExpression>();
				supported = !count.GetFilter() && !count.IsDistinct() && !count.GetOrderBys() && !count.BindInfo() &&
				            count.GetChildren().empty() && count.Function().GetName() == "count_star" &&
				            count.Function().GetStateClusterUpdateCallback();
			}
			for (auto &key : groups) {
				supported &=
				    key->GetExpressionClass() == ExpressionClass::BOUND_REF && !key->GetReturnType().IsNested();
			}
			if (supported) {
				reductions.push_back(BigIntReduction::COUNT);
			}
		}
		if (aggs.size() == 2) {
			auto &count = aggs[0]->Cast<BoundAggregateExpression>();
			auto &sum = aggs[1]->Cast<BoundAggregateExpression>();
			auto ops = AggregateExperiment::DescribeMany(context, aggs);
			if (ops.size() == 2 && ops[0] == BigIntReduction::HOST_COUNT_STAR &&
			    (ops[1] == BigIntReduction::SUM || ops[1] == BigIntReduction::COUNT) && !count.GetFilter() &&
			    !sum.GetFilter() && sum.GetChildren()[0]->GetReturnType() == LogicalType::BIGINT &&
			    count.Function().GetStateClusterUpdateCallback() && sum.Function().GetStateClusterUpdateCallback()) {
				reductions = std::move(ops);
			}
		}
	} else if (op.type == PhysicalOperatorType::UNGROUPED_AGGREGATE) {
		reductions = AggregateExperiment::DescribeMany(context, op.Cast<PhysicalUngroupedAggregate>().aggregates);
	} else {
		return;
	}
	if (!filter && !projection && reductions.empty() && scan.empty()) {
		std::printf("COVER|%srejected\n", prefix.c_str());
		return;
	}
#ifdef SELFEVOL_TEST_LLVM
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	if (!scan.empty()) {
		vector<unique_ptr<CompiledFilter>> kernels;
		for (auto &binding : scan) {
			auto kernel = make_uniq<CompiledFilter>(binding, true, SetVariant::LINEAR, pages);
			REQUIRE(kernel->Graph().Matches(binding.Graph()));
			kernels.push_back(std::move(kernel));
		}
	} else if (filter) {
		CompiledFilter code(*filter, false, SetVariant::LINEAR, pages);
		REQUIRE(code.Graph().Matches(filter->Graph()));
	} else if (!reductions.empty()) {
		vector<shared_ptr<BigIntAggregateKernel>> codes;
		for (auto op : reductions) {
			auto code = CompileBigIntAggregate(op, pages);
			REQUIRE(code->operation == op);
			codes.push_back(std::move(code));
		}
		if (pages) {
			REQUIRE(pages->reserved.load() > 0);
		}
	} else {
		auto graph = projection->Graph();
		auto code = CompileProjection(graph, pages);
		REQUIRE(code->Graph().Matches(graph));
	}
	if (pages) {
		REQUIRE(pages->reserved.load() == 0);
	}
	if (op.type == PhysicalOperatorType::TOP_N && reductions.size() == 1 &&
	    reductions.front() == BigIntReduction::TOP_KEYS) {
		std::printf("RANK|%scompiled\n", prefix.c_str());
	}
	if (op.type == PhysicalOperatorType::HASH_GROUP_BY && reductions.size() == 1) {
		std::printf("KEYED|%scompiled\n", prefix.c_str());
	}
	if (filter && filter->Graph().IsDirectProbe() && op.type == PhysicalOperatorType::HASH_JOIN) {
		std::printf("HEADS|%scompiled\n", prefix.c_str());
	}
	if (op.type == PhysicalOperatorType::PROJECTION && projection && projection->slots.empty()) {
		std::printf("LITERALS|%scompiled\n", prefix.c_str());
	}
	if (op.type == PhysicalOperatorType::HASH_GROUP_BY && reductions.size() == 2) {
		auto &agg = op.Cast<PhysicalHashAggregate>();
		auto &keys = agg.grouped_aggregate_data.groups;
		bool supported = agg.grouping_sets.size() == 1 && (keys.size() == 1 || keys.size() == 2) &&
		                 agg.grouping_sets.front().size() == keys.size();
		for (auto &key : keys) {
			supported &=
			    key->GetExpressionClass() == ExpressionClass::BOUND_REF && key->GetReturnType() == LogicalType::VARCHAR;
		}
		if (supported) {
			std::printf("KEYED|%scompiled\n", prefix.c_str());
		}
	}
	if (op.type == PhysicalOperatorType::HASH_JOIN && filter) {
		auto &conds = op.Cast<PhysicalHashJoin>().conditions;
		if (conds.size() == 2 && conds[0].GetComparisonType() == ExpressionType::COMPARE_EQUAL) {
			auto &type = conds[0].GetLHS().GetReturnType();
			if (type == LogicalType::BIGINT || type == LogicalType::VARCHAR) {
				std::printf("HEADS|%scompiled\n", prefix.c_str());
			}
		}
	}
	if (projection && projection->masked_payload.IsValid() &&
	    ProjectionPrograms::Classify(projection->Graph()) == ProjectionKind::TEXT_EQUAL) {
		std::printf("STRING|%scompiled\n", prefix.c_str());
	}
	std::printf("COVER|%scompiled\n", prefix.c_str());
#else
	std::printf("COVER|%sbound\n", prefix.c_str());
#endif
}

void Inventory(const PhysicalOperator &op, const string &key, const string &path, optional_ptr<ClientContext> audit) {
	auto prefix = key + "|" + path + "|" + EnumUtil::ToString(op.type) + "|";
	auto emit = [&](const string &role, const string &shape) {
		std::printf("INV|%s%s|%s\n", prefix.c_str(), role.c_str(), shape.c_str());
	};
	emit("node", "");
	if (audit) {
		Coverage(*audit, op, prefix);
	}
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
		Inventory(child.get(), key, path + "." + to_string(i++), audit);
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
#ifdef SELFEVOL_JITLINK_BUDGET
void ScreenReductions(Connection &con, const string &key, const string &sql,
                      const vector<selfevol::BigIntReduction> &ops) {
	using namespace selfevol;
	REQUIRE_FALSE(ops.empty());
	auto expected = con.Query(sql);
	REQUIRE_FALSE(expected->HasError());
	auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
	YihuDBFixedWindow window(key);
	vector<shared_ptr<BigIntAggregateKernel>> codes;
	vector<shared_ptr<BigIntAggregateKernel>> unique;
	for (auto op : ops) {
		auto found = std::find_if(unique.begin(), unique.end(),
		                          [&](const shared_ptr<BigIntAggregateKernel> &code) { return code->operation == op; });
		if (found == unique.end()) {
			unique.push_back(CompileBigIntAggregate(op, pages));
			codes.push_back(unique.back());
		} else {
			codes.push_back(*found);
		}
	}
	window.Built(*pages);
	idx_t accepted = 0;
	auto enable = [&] {
		AggregateExperiment::EnableMany(*con.context, codes);
	};
	auto disable = [&] {
		AggregateExperiment::Disable(*con.context);
		accepted = 0;
		idx_t refused = 0;
		for (auto &kernel : unique) {
			if (kernel->operation != BigIntReduction::HOST_COUNT_STAR) {
				accepted += kernel->accepted.exchange(0);
				refused += kernel->fallback.exchange(0);
			}
		}
		std::printf("REDUCTION_WORK,%s,%llu,%llu,%llu,%llu\n", key.c_str(), (unsigned long long)unique.size(),
		            (unsigned long long)codes.size(), (unsigned long long)accepted, (unsigned long long)refused);
	};
	enable();
	auto actual = con.Query(sql);
	disable();
	REQUIRE_FALSE(actual->HasError());
	REQUIRE(expected->Equals(*actual));
	if (accepted) {
		window.Measure(con, sql, enable, disable);
	}
	codes.clear();
	unique.clear();
	REQUIRE(pages->reserved == 0);
	std::fflush(stdout);
}
#endif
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
	auto plan_ids = std::getenv("YIHUDB_INVENTORY_PLAN_IDS");
	REQUIRE_FALSE((ids && plan_ids));
	if (plan_ids) {
		std::printf("AUDIT|UNGROUPED_AGGREGATE\nAUDIT|COLUMN_DATA_SCAN\n");
		if (std::getenv("YIHUDB_AUDIT_BOUNDARY")) {
			std::printf("AUDIT|HASH_JOIN\nAUDIT|TOP_N\nAUDIT|HASH_GROUP_BY\nAUDIT|ORDER_BY\nAUDIT|WINDOW\n");
		}
		if (std::getenv("YIHUDB_AUDIT_SCAN")) {
			std::printf("AUDIT|TABLE_SCAN\n");
		}
	}
	if (ids) {
		REQUIRE_NO_FAIL(con.Query("SET profiling_coverage='ALL'"));
	}
	idx_t total = 0;
	vector<string> keys;
	if (ids || plan_ids) {
		keys = StringUtil::Split(ids ? ids : plan_ids, ',');
	} else {
		for (idx_t i = 1; i <= 810; i++) {
			keys.push_back("Q" + string(i < 10 ? "0" : "") + to_string(i));
		}
	}
	unordered_set<string> seen;
	for (auto &key : keys) {
		REQUIRE(key.size() > 1);
		REQUIRE(key.front() == 'Q');
		REQUIRE(key.find_first_not_of("0123456789", 1) == string::npos);
		REQUIRE(seen.insert(key).second);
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
		vector<selfevol::BigIntReduction> ops;
		con.context->RunFunctionInTransaction([&] {
			Planner planner(*con.context);
			planner.CreatePlan(std::move(statements.front()));
			planner.Optimize();
			PhysicalPlanGenerator generator(*con.context);
			auto plan = generator.Plan(std::move(planner.plan));
			Inventory(plan->Root(), key, "0", plan_ids ? con.context.get() : nullptr);
#ifdef SELFEVOL_JITLINK_BUDGET
			if (ids && std::getenv("YIHUDB_REDUCTION_SCREEN")) {
				auto &root_op = plan->Root();
				auto &op = root_op.type == PhysicalOperatorType::PROJECTION ? root_op.children[0].get() : root_op;
				REQUIRE(op.type == PhysicalOperatorType::UNGROUPED_AGGREGATE);
				ops = selfevol::AggregateExperiment::DescribeMany(*con.context,
				                                                  op.Cast<PhysicalUngroupedAggregate>().aggregates);
				REQUIRE_FALSE(ops.empty());
			}
#endif
		});
		total++;
		std::fflush(stdout);
		if (!ids) {
			continue;
		}
#ifdef SELFEVOL_JITLINK_BUDGET
		if (!ops.empty()) {
			ScreenReductions(con, key, sql, ops);
			continue;
		}
#endif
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
	REQUIRE(total > 0);
	REQUIRE(total == (ids || plan_ids ? keys.size() : 804));
}
