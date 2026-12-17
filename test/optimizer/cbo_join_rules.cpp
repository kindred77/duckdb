#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/cost_based_optimizer.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"

#include "duckdb/optimizer/cbo/memo_search.hpp"
#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/cbo/physical_candidate.hpp"
#include "duckdb/common/map.hpp"
#include "duckdb/common/set.hpp"
#include "duckdb/optimizer/join_order/filter_info.hpp"
#include "duckdb/optimizer/join_order/query_graph_manager.hpp"
#include "duckdb/optimizer/join_order/query_graph.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_extractor.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"

using namespace duckdb;

namespace {
const string JOIN_SQL =
    "SELECT a.k,a.v,b.k,b.v,c.k,c.v FROM cbo_ja a JOIN cbo_jb b ON a.k=b.k JOIN cbo_jc c ON b.k=c.k";

void JoinRuleTables(Connection &con) {
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE cbo_ja(k INTEGER,v VARCHAR); INSERT INTO cbo_ja VALUES (1,'a'),(1,'x'),(2,'b'),(NULL,'n')"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE cbo_jb(k INTEGER,v VARCHAR); INSERT INTO cbo_jb VALUES (1,'B'),(1,'D'),(3,'Z')"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE cbo_jc(k INTEGER,v VARCHAR); INSERT INTO cbo_jc VALUES (1,'C'),(NULL,'N')"));
}

unique_ptr<LogicalOperator> JoinRuleInput(Planner &planner, Connection &con, const string &sql = JOIN_SQL) {
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	plan->ResolveOperatorTypes();
	return plan;
}
string GrowingJoinSQL(idx_t count, bool distinct_sources = false) {
	string sql = distinct_sources ? "SELECT * FROM cbo_growth_0 t0" : "SELECT * FROM cbo_growth t0";
	for (idx_t i = 1; i < count; i++) {
		auto table = distinct_sources ? "cbo_growth_" + to_string(i) : "cbo_growth";
		sql += " JOIN " + table + " t" + to_string(i) + " ON t" + to_string(i - 1) + ".k=t" + to_string(i) + ".k";
	}
	return sql;
}

set<string> MemoJoinShapes(const Memo &memo, GroupId group, const map<TableIndex, string> &names) {
	set<string> result;
	for (auto expression : memo.GetLogicalGroupExpressions(memo.ResolveGroup(group))) {
		auto &op = memo.GetOperatorSnapshot(expression).GetOperator();
		if (op.type == LogicalOperatorType::LOGICAL_GET) {
			auto table = op.Cast<LogicalGet>().table_index;
			REQUIRE(names.count(table) == 1);
			result.insert(names.at(table));
			continue;
		}
		REQUIRE(op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
		auto children = memo.GetChildGroups(expression);
		REQUIRE(children.size() == 2);
		for (auto &l : MemoJoinShapes(memo, children[0], names)) {
			for (auto &r : MemoJoinShapes(memo, children[1], names)) {
				result.insert("(" + l + "," + r + ")");
			}
		}
	}
	return result;
}

void CollectJoinNames(const LogicalOperator &op, map<TableIndex, string> &names) {
	if (op.type == LogicalOperatorType::LOGICAL_GET) {
		names.emplace(op.Cast<LogicalGet>().table_index, "t" + to_string(names.size()));
		return;
	}
	for (auto &child : op.children) {
		CollectJoinNames(*child, names);
	}
}

set<string> ExhaustiveChainShapes(idx_t mask, idx_t count) {
	if (!(mask & (mask - 1))) {
		for (idx_t i = 0; i < count; i++) {
			if (mask == (idx_t(1) << i)) {
				return {"t" + to_string(i)};
			}
		}
	}
	set<string> result;
	for (idx_t left = (mask - 1) & mask; left; left = (left - 1) & mask) {
		auto right = mask ^ left;
		bool connected = false;
		for (idx_t i = 1; i < count; i++) {
			auto a = idx_t(1) << (i - 1);
			auto b = idx_t(1) << i;
			connected |= ((left & a) && (right & b)) || ((left & b) && (right & a));
		}
		if (!connected) {
			continue;
		}
		for (auto &l : ExhaustiveChainShapes(left, count)) {
			for (auto &r : ExhaustiveChainShapes(right, count)) {
				result.insert("(" + l + "," + r + ")");
			}
		}
	}
	return result;
}

void PauseFirstJoinCopy(NativeRuleDefinition &rule) {
	// Pause exactly at the first fragment copy, independently of scheduler setup costs.
	rule.generate = [generate = rule.generate](const MemoBinding &binding, NativeRuleContext &context,
	                                           NativeCandidateEmitter &emit) {
		while (context.budget.GetRemainingWork() > 1) {
			REQUIRE(context.budget.TryConsumeWork(SearchWork::CONTEXT));
		}
		generate(binding, context, emit);
	};
}

} // namespace

static idx_t BuildSlicedGraph(QueryGraphManager &graph, LogicalOperator &plan, idx_t slice) {
	struct Pause {};
	idx_t remaining = slice;
	idx_t work = 0;
	QueryGraphManager::BuildProgress progress([&] {
		if (!remaining) {
			throw Pause();
		}
		remaining--;
		work++;
	});
	for (;;) {
		try {
			auto success = graph.BuildForEnumeration(plan, progress);
			REQUIRE(success);
			break;
		} catch (const Pause &) {
			REQUIRE(work < 1000);
			remaining = slice;
		}
	}
	for (idx_t i = 0; i < graph.relation_manager.NumRelations(); i++) {
		auto bindings = progress.TakeBindings(RelationIndex(i));
		REQUIRE(bindings == graph.relation_manager.GetRelation(RelationIndex(i)).op.GetColumnBindings());
	}
	return work;
}

TEST_CASE("CBO native query-graph preparation retains the input and builds enumeration edges",
          "[cbo][cbo_join_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto plan = JoinRuleInput(planner, con);
	auto bindings = plan->GetColumnBindings();
	QueryGraphManager graph(*con.context);
	const auto slice = GENERATE(idx_t(1), idx_t(100));
	auto work = BuildSlicedGraph(graph, *plan, slice);
	CHECK(work == 29);
	CHECK(graph.GetPredicateModel().GetEqualityClosure().GetClasses().empty());
	QueryGraphManager estimation(*con.context);
	RelationStatsExtractor extractor(*con.context);
	REQUIRE(estimation.BuildForEstimation(extractor, *plan));
	const auto &classes = estimation.GetPredicateModel().GetEqualityClosure().GetClasses();
	REQUIRE(classes.size() == 1);
	CHECK(classes[0].edges.size() == 2);
	CHECK(graph.GetPredicateModel().GetPredicates().size() == 2);
	CHECK(graph.GetPredicateModel().GetGraphPredicates().size() == 2);
	CHECK_FALSE(graph.relation_manager.HasCompleteStats());
	CHECK(graph.relation_manager.GetColumnSources().empty());
	for (idx_t i = 0; i < graph.relation_manager.NumRelations(); i++) {
		const auto &relation = graph.relation_manager.GetRelation(RelationIndex(i));
		CHECK_FALSE(relation.stats.stats_initialized);
		auto outputs = relation.op.GetColumnBindings();
		for (idx_t j = 0; j < outputs.size(); j++) {
			ColumnBinding normalized;
			REQUIRE(graph.relation_manager.TryNormalizeBinding(outputs[j], normalized));
			CHECK(normalized == ColumnBinding(TableIndex(i), ProjectionIndex(j)));
		}
	}
	REQUIRE(graph.relation_manager.NumRelations() == 3);
	REQUIRE(plan->GetColumnBindings() == bindings);
	auto &left = graph.set_manager.GetJoinRelation(RelationIndex(0));
	auto &right = graph.set_manager.GetJoinRelation(RelationIndex(1));
	REQUIRE_FALSE(graph.GetQueryGraphEdges().GetConnections(left, right).empty());
	con.Rollback();
}

TEST_CASE("CBO Join graph resumes between repeated conditions and operator conflicts",
          "[cbo][cbo_join_rules][cbo_join_generation_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto plan = JoinRuleInput(planner, con);
	auto &join = plan->Cast<LogicalComparisonJoin>();
	auto duplicate = join.conditions.at(0).Copy();
	join.conditions.push_back(std::move(duplicate));
	const auto slice = GENERATE(idx_t(1), idx_t(100));
	QueryGraphManager graph(*con.context);
	auto work = BuildSlicedGraph(graph, *plan, slice);
	CHECK(work == 31);
	const auto &operators = graph.GetJoinOperators();
	REQUIRE(operators.size() == 2);
	CHECK(operators[0]->conditions.size() == 1);
	CHECK(operators[1]->conditions.size() == 2);
	for (auto &op : operators) {
		CHECK(op->costing_predicate_indices.size() == 1);
		CHECK_FALSE(JoinOrderConflictDetector::MustApplyAsOperator(*op));
		CHECK(JoinOrderConflictDetector::IsApplicable(*op, op->left_relations, op->right_relations));
	}
	CHECK(graph.GetPredicateModel().GetPredicates().size() == 2);
	CHECK(graph.GetPredicateModel().GetGraphPredicates().size() == 2);
	con.Rollback();
}

TEST_CASE("CBO Join graph resumes postorder extraction with two completed subtrees",
          "[cbo][cbo_join_rules][cbo_join_generation_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	con.BeginTransaction();
	Planner planner(*con.context);
	const bool nullable = GENERATE(false, true);
	auto sql = nullable ? "SELECT * FROM (cbo_ja a JOIN cbo_jb b ON a.k=b.k) "
	                      "JOIN (cbo_jc c LEFT JOIN cbo_ja d ON c.k=d.k) ON b.k=d.k"
	                    : "SELECT * FROM (cbo_ja a JOIN cbo_jb b ON a.k=b.k) "
	                      "JOIN (cbo_jc c JOIN cbo_ja d ON c.k=d.k) ON b.k=c.k";
	auto plan = JoinRuleInput(planner, con, sql);
	QueryGraphManager graph(*con.context);
	const auto slice = GENERATE(idx_t(1), idx_t(3), idx_t(100));
	auto work = BuildSlicedGraph(graph, *plan, slice);
	if (!nullable) {
		CHECK(work == 42);
	}
	const auto &operators = graph.GetJoinOperators();
	REQUIRE(operators.size() == 3);
	const auto &root = *operators[2];
	CHECK(root.left_operators.begin == 0);
	CHECK(root.left_operators.end == 1);
	CHECK(root.right_operators.begin == 1);
	CHECK(root.right_operators.end == 2);
	CHECK(root.total_set.get().count == (nullable ? 3 : 2));
	CHECK(JoinOrderConflictDetector::MustApplyAsOperator(root) == nullable);
	const auto &predicates = graph.GetPredicateModel().GetPredicates();
	REQUIRE(predicates.size() == 3);
	const vector<idx_t> owners {2, 0, 1};
	for (idx_t i = 0; i < owners.size(); i++) {
		auto owner = predicates[i].get().GetFilter().source_operator_index;
		REQUIRE(owner.IsValid());
		CHECK(owner.GetIndex() == owners[i]);
		auto &indices = operators[owners[i]]->costing_predicate_indices;
		REQUIRE(indices.size() == 1);
		CHECK(indices[0] == i);
	}
	con.Rollback();
}

TEST_CASE("CBO graph keeps a nullable descendant in the parent eligibility set across pauses",
          "[cbo][cbo_join_rules][cbo_join_generation_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto plan =
	    JoinRuleInput(planner, con, "SELECT * FROM cbo_ja a LEFT JOIN cbo_jb b ON a.k=b.k JOIN cbo_jc c ON b.k=c.k");
	QueryGraphManager graph(*con.context);
	const auto slice = GENERATE(idx_t(1), idx_t(100));
	BuildSlicedGraph(graph, *plan, slice);
	const auto &operators = graph.GetJoinOperators();
	REQUIRE(operators.size() == 2);
	REQUIRE(operators[0]->type == JoinOrderOperatorType::LEFT);
	auto &parent = *operators[1];
	REQUIRE(parent.type == JoinOrderOperatorType::INNER);
	CHECK(parent.syntactic_set.get().count == 2);
	CHECK(parent.total_set.get().count == 3);
	CHECK(JoinOrderConflictDetector::MustApplyAsOperator(parent));
	auto &b = graph.set_manager.GetJoinRelation(RelationIndex(1));
	auto &c = graph.set_manager.GetJoinRelation(RelationIndex(2));
	CHECK_FALSE(JoinOrderConflictDetector::IsApplicable(parent, b, c));
	CHECK(JoinOrderConflictDetector::IsApplicable(parent, parent.left_relations, c));
	con.Rollback();
}

TEST_CASE("CBO Join batches predicate ownership and binds semantic endpoints once per key",
          "[cbo][cbo_join_rules][cbo_join_generation_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	const auto width = GENERATE(idx_t(64), idx_t(65), idx_t(130));
	string ddl = "CREATE TABLE many_keys (";
	string sql = "SELECT * FROM many_keys a JOIN many_keys b ON ";
	for (idx_t i = 0; i < width; i++) {
		auto key = "k" + to_string(i);
		ddl += (i ? ", " : "") + key + " INTEGER";
		sql += (i ? " AND a." : "a.") + key + "=b." + key;
	}
	REQUIRE_NO_FAIL(con.Query(ddl + ")"));
	con.BeginTransaction();
	Planner planner(*con.context);
	auto plan = JoinRuleInput(planner, con, sql);
	QueryGraphManager graph(*con.context);
	const auto slice = GENERATE(idx_t(1), idx_t(1000));
	auto work = BuildSlicedGraph(graph, *plan, slice);
	CHECK(work == 16 + 5 * (width - 1) + 3 * ((width - 1) / 64));
	const auto &predicates = graph.GetPredicateModel().GetPredicates();
	REQUIRE(predicates.size() == width);
	REQUIRE(graph.GetJoinOperators().size() == 1);
	auto &owner = *graph.GetJoinOperators()[0];
	REQUIRE(owner.costing_predicate_indices.size() == width);
	for (idx_t i = 0; i < width; i++) {
		auto &predicate = predicates[i].get();
		CHECK(owner.costing_predicate_indices[i] == i);
		REQUIRE(predicate.GetFilter().source_operator_index.IsValid());
		CHECK(predicate.GetFilter().source_operator_index.GetIndex() == 0);
		CHECK(predicate.GetSemanticLeftSetOptional().get() == &owner.left_total_set.get());
		CHECK(predicate.GetSemanticRightSetOptional().get() == &owner.right_total_set.get());
	}
	con.Rollback();
}

TEST_CASE("CBO Join binding batches retain the final projected key across pauses",
          "[cbo][cbo_join_rules][cbo_join_layout_only]") {
	DuckDB db(nullptr);
	Connection con(db);
	const auto width = GENERATE(idx_t(64), idx_t(65), idx_t(130));
	string ddl = "CREATE TABLE wide_join (c0 INTEGER";
	for (idx_t i = 1; i < width; i++) {
		ddl += ", c" + to_string(i) + " INTEGER";
	}
	REQUIRE_NO_FAIL(con.Query(ddl + ")"));
	con.BeginTransaction();
	Planner planner(*con.context);
	auto key = "c" + to_string(width - 1);
	auto plan = JoinRuleInput(planner, con, "SELECT * FROM wide_join a JOIN wide_join b ON a." + key + "=b." + key);
	// The binder may request the join key before expanding SELECT *.
	auto &condition = plan->Cast<LogicalComparisonJoin>().conditions.at(0);
	for (idx_t i = 0; i < 2; i++) {
		auto &scan = plan->children[i]->Cast<LogicalGet>();
		auto &side = i ? condition.GetRHS() : condition.GetLHS();
		auto binding = side.Cast<BoundColumnRefExpression>().Binding();
		auto outputs = scan.GetColumnBindings();
		REQUIRE(outputs.size() == width);
		scan.projection_ids.clear();
		for (auto &output : outputs) {
			if (output != binding) {
				scan.projection_ids.push_back(output.column_index);
			}
		}
		scan.projection_ids.push_back(binding.column_index);
		REQUIRE(scan.projection_ids.size() == width);
	}
	plan->ResolveOperatorTypes();
	QueryGraphManager graph(*con.context);
	auto work = BuildSlicedGraph(graph, *plan, 1);
	CHECK(work == 16 + 2 * ((width - 1) / 64));
	for (idx_t i = 0; i < 2; i++) {
		auto bindings = plan->children[i]->GetColumnBindings();
		REQUIRE(bindings.size() == width);
		for (idx_t j = 0; j < width; j++) {
			ColumnBinding normalized;
			REQUIRE(graph.relation_manager.TryNormalizeBinding(bindings[j], normalized));
			CHECK(normalized == ColumnBinding(TableIndex(i), ProjectionIndex(j)));
		}
	}
	auto &left = graph.set_manager.GetJoinRelation(RelationIndex(0));
	auto &right = graph.set_manager.GetJoinRelation(RelationIndex(1));
	REQUIRE_FALSE(graph.GetQueryGraphEdges().GetConnections(left, right).empty());
	con.Rollback();
}

TEST_CASE("CBO Join enumeration reads only scan layouts while estimation requests metadata",
          "[cbo][cbo_join_rules][cbo_join_layout_only]") {
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto plan = JoinRuleInput(planner, con);
	auto &scan = plan->children[1]->Cast<LogicalGet>();
	REQUIRE(scan.bind_data);
	scan.function.cardinality = [](ClientContext &, const FunctionData *) -> unique_ptr<NodeStatistics> {
		throw InvalidInputException("unexpected enumeration statistics request");
	};
	QueryGraphManager estimation(*con.context);
	RelationStatsExtractor extractor(*con.context);
	REQUIRE_THROWS_WITH(estimation.BuildForEstimation(extractor, *plan),
	                    Catch::Contains("enumeration statistics request"));
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(memo.GetRepresentativeExpressionId(root), RuleId(0)) == NativeRuleResult::COMPLETED);
	CHECK(search.GetCandidateRecords().size() == 8);
	con.Rollback();
}

TEST_CASE("CBO native query graph submits multiple executable join orders", "[cbo][cbo_join_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	string sql = JOIN_SQL;
	idx_t expected_rows = 4;
	bool compound = false;
	bool permuted = false;
	SECTION("chain predicates") {
	}
	SECTION("both join inputs have a full output permutation") {
		permuted = true;
		sql = "SELECT b.v,b.k,a.v,a.k,c.v,c.k FROM cbo_ja a JOIN cbo_jb b ON a.k=b.k JOIN cbo_jc c ON b.k=c.k";
	}
	SECTION("a compound predicate becomes a residual filter") {
		sql = "SELECT a.k,a.v,b.k,b.v,c.k,c.v FROM cbo_ja a JOIN cbo_jb b ON a.k<>b.k "
		      "JOIN cbo_jc c ON b.k=c.k AND coalesce(a.k,b.k)=c.k";
		expected_rows = 0;
		compound = true;
	}
	auto expected = con.Query(sql + " ORDER BY ALL");
	REQUIRE_NO_FAIL(*expected);
	REQUIRE(expected->Collection().Count() == expected_rows);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto plan = JoinRuleInput(planner, con, permuted ? JOIN_SQL : sql);
	if (permuted) {
		auto &join = plan->Cast<LogicalComparisonJoin>();
		join.left_projection_map = {ProjectionIndex(3), ProjectionIndex(2), ProjectionIndex(1), ProjectionIndex(0)};
		join.right_projection_map = {ProjectionIndex(1), ProjectionIndex(0)};
		join.ResolveOperatorTypes();
	}
	auto outputs = plan->GetColumnBindings();
	auto types = plan->types;
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto original = memo.GetLogicalGroupExpressions(root)[0];
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	SearchBudget budget(*con.context, 300000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	auto alternatives = memo.GetLogicalGroupExpressions(root);
	REQUIRE(alternatives.size() >= 4);
	REQUIRE(alternatives[0] == original);
	if (compound) {
		bool residual = false;
		for (auto expression : alternatives) {
			residual |= memo.GetOperatorSnapshot(expression).GetOperator().type == LogicalOperatorType::LOGICAL_FILTER;
		}
		REQUIRE(residual);
	}
	idx_t scans = 0;
	for (idx_t e = 0; e < memo.GetExpressionCount(); e++) {
		if (!memo.IsLogicalExpression(GroupExpressionId(e))) {
			continue;
		}
		scans += memo.GetOperatorSnapshot(GroupExpressionId(e)).GetOperator().type == LogicalOperatorType::LOGICAL_GET;
	}
	REQUIRE(scans == 3);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='join_order'"));
	for (auto expression : alternatives) {
		auto mapping = memo.GetGroupSlotMapping(root, memo.GetExpressionGroup(expression));
		auto selected = memo.ExtractLogicalPlan(expression, *planner.binder, budget);
		auto actual_bindings = selected->GetColumnBindings();
		vector<unique_ptr<Expression>> columns;
		for (idx_t i = 0; i < outputs.size(); i++) {
			REQUIRE(mapping[i] < actual_bindings.size());
			columns.push_back(make_uniq<BoundColumnRefExpression>(types[i], actual_bindings[mapping[i]]));
		}
		auto projection = make_uniq<LogicalProjection>(planner.binder->GenerateTableIndex(), std::move(columns));
		projection->children.push_back(std::move(selected));
		projection->ResolveOperatorTypes();
		vector<BoundOrderByNode> orders;
		auto projected = projection->GetColumnBindings();
		for (idx_t i = 0; i < projected.size(); i++) {
			orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
			                    make_uniq<BoundColumnRefExpression>(types[i], projected[i]));
		}
		auto sorted = make_uniq<LogicalOrder>(std::move(orders));
		sorted->children.push_back(std::move(projection));
		sorted->ResolveOperatorTypes();
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(sorted)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->GetTypes() == expected->GetTypes());
		REQUIRE(result->Collection().Count() == expected->Collection().Count());
		for (idx_t row = 0; row < result->Collection().Count(); row++) {
			for (idx_t col = 0; col < types.size(); col++) {
				REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                               expected->Collection().GetValue(col, row)));
			}
		}
	}
	con.Rollback();
}

TEST_CASE("CBO join generation preserves outer joins and respects disabled options", "[cbo][cbo_join_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	bool disabled = false;
	string sql = "SELECT * FROM cbo_ja a LEFT JOIN cbo_jb b ON a.k=b.k";
	SECTION("outer join boundary") {
	}
	SECTION("join ordering disabled") {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='join_order'"));
		disabled = true;
		sql = JOIN_SQL;
	}
	con.BeginTransaction();
	Planner planner(*con.context);
	auto input = JoinRuleInput(planner, con, sql);
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	SearchBudget budget(*con.context, disabled ? 0 : 1000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
	REQUIRE(search.GetCandidateRecords().empty());
	con.Rollback();
}

TEST_CASE("CBO join enumeration keeps budget exhaustion distinct from query cancellation", "[cbo][cbo_join_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto input = JoinRuleInput(planner, con);
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	auto version = memo.GetVersion();
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	SearchBudget budget(*con.context, 1);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::BUDGET_EXHAUSTED);
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
	con.Interrupt();
	REQUIRE_THROWS_WITH(search.Explore(), Catch::Contains("Interrupted!"));
	con.Rollback();
}

TEST_CASE("CBO native Join rules reserve remaining work as relation count grows",
          "[cbo][cbo_join_rules][cbo_a52_join_growth]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_growth(k INTEGER,v VARCHAR); "
	                          "INSERT INTO cbo_growth VALUES (1,'a'),(1,'b'),(2,'x'),(NULL,'n')"));
	const auto count = GENERATE(idx_t(2), idx_t(3), idx_t(4), idx_t(5), idx_t(6), idx_t(7), idx_t(8));
	const auto total = GENERATE(idx_t(4096), idx_t(300000));
	CAPTURE(count, total);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto input = JoinRuleInput(planner, con, GrowingJoinSQL(count));
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	NativeRulePolicy policy;
	policy.work_limit = 8192;
	SearchBudget budget(*con.context, total);
	NativeRuleSearch search(optimizer, memo, budget, registry, policy);
	auto result = search.ApplyRule(memo.GetLogicalGroupExpressions(root)[0], RuleId(0));
	auto candidates = search.GetCandidateRecords().size();
	CAPTURE(result, candidates, budget.GetConsumedWork());
	CHECK(result != NativeRuleResult::BUDGET_EXHAUSTED);
	CHECK_FALSE(budget.IsExhausted());
	const auto local = MinValue<idx_t>(8192, total / 4);
	CHECK(budget.GetConsumedWork() <= local + candidates * (2 * count - 1));
	CHECK(budget.GetConsumedWork() < total);
	if (total == 300000 && count <= 7) {
		CHECK(candidates > 0);
	}
	auto consumed = budget.GetConsumedWork();
	CHECK(budget.TryConsumeWork(SearchWork::CONTEXT));
	CHECK(budget.GetConsumedWork() == consumed + 1);
	con.Rollback();
}

TEST_CASE("CBO native Join candidate coverage matches independent small-space enumeration",
          "[cbo][cbo_join_rules][cbo_a52_join_exhaustive]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_growth(k INTEGER,v VARCHAR); "
	                          "INSERT INTO cbo_growth VALUES (1,'a'),(1,'b'),(2,'x'),(NULL,'n')"));
	const auto count = GENERATE(idx_t(2), idx_t(3), idx_t(4), idx_t(5));
	CAPTURE(count);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto input = JoinRuleInput(planner, con, GrowingJoinSQL(count));
	map<TableIndex, string> names;
	CollectJoinNames(*input, names);
	REQUIRE(names.size() == count);
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	NativeRulePolicy policy;
	policy.work_limit = 20000;
	SearchBudget budget(*con.context, 1000000);
	NativeRuleSearch search(optimizer, memo, budget, registry, policy);
	CHECK(search.ApplyRule(memo.GetLogicalGroupExpressions(root)[0], RuleId(0)) == NativeRuleResult::COMPLETED);
	auto actual = MemoJoinShapes(memo, root, names);
	auto expected = ExhaustiveChainShapes((idx_t(1) << count) - 1, count);
	CHECK(expected.size() == (count == 2 ? 2 : count == 3 ? 8 : count == 4 ? 40 : 224));
	CHECK(actual == expected);
	CHECK(search.GetCandidateRecords().size() == expected.size());
	CHECK(budget.GetConsumedWork(SearchWork::GENERATE) < *policy.work_limit);
	CHECK_FALSE(budget.IsExhausted());
	con.Rollback();
}

TEST_CASE("CBO Join generation resumes inside a split without refreshing the rule allowance",
          "[cbo][cbo_join_rules][cbo_join_generation_resume]") {
	const bool limited = GENERATE(false, true);
	const bool residual = GENERATE(false, true);
	CAPTURE(limited, residual);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_growth(k INTEGER,v VARCHAR); "
	                          "INSERT INTO cbo_growth VALUES (1,'a'),(1,'b'),(2,'x'),(NULL,'n')"));
	auto sql = GrowingJoinSQL(4);
	if (residual) {
		sql += " AND coalesce(t0.k,t1.k)=t3.k";
		if (!limited) {
			sql += " AND t2.v=t3.v AND t1.k=t3.k AND t0.k=t3.k AND t2.k<>t3.k";
		}
	}
	struct Result {
		vector<pair<idx_t, vector<idx_t>>> records;
		idx_t generate;
		idx_t insert;
	};
	auto run = [&](idx_t slice_size, bool invalidate = false) {
		con.BeginTransaction();
		Planner planner(*con.context);
		auto input = JoinRuleInput(planner, con, sql);
		Optimizer optimizer(*planner.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input));
		auto source = memo.GetRepresentativeExpressionId(root);
		auto revision = memo.GetRevision();
		NativeRuleRegistry registry;
		auto rule = CreateNativeJoinRule();
		// Separate deterministic scheduler slices from the production share of remaining work.
		rule.remaining_work_divisor = nullopt;
		rule.binding_limit = 1;
		rule.work_limit = limited ? 1000 : 30000;
		if (slice_size > 1 && !limited && !invalidate) {
			PauseFirstJoinCopy(rule);
		}
		rule.promise = [&](GroupExpressionId expression, NativeRuleContext &) {
			return source == expression && memo.GetRevision() == revision;
		};
		registry.RegisterRule(std::move(rule));
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		auto &jobs = search.GetMemoSearch();
		jobs.Prepare();
		vector<SearchEvent> events;
		SearchScheduler scheduler(budget, 100000, events);
		jobs.ScheduleExploration(scheduler, root);
		if (slice_size) {
			idx_t pauses = 0;
			const bool single = slice_size == 1;
			for (; pauses < 20000 && (single || search.GetCandidateRecords().empty()); pauses++) {
				const auto allowance = pauses || single ? slice_size : idx_t(512);
				const auto before = budget.GetConsumedWork();
				SearchBudget::WorkScope slice(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				auto status = scheduler.ExecuteTasks();
				REQUIRE(budget.GetConsumedWork() - before <= allowance);
				if (status == SchedulerResult::COMPLETED) {
					break;
				}
				REQUIRE(slice.IsSearchStopped());
				if (search.GetCandidateRecords().empty() && search.GetRuleTriggers().empty()) {
					CHECK(memo.GetRevision() == revision);
				}
				if (invalidate && (single ? budget.GetConsumedWork(SearchWork::GENERATE) == 2 : pauses == 2)) {
					if (!single) {
						REQUIRE(budget.GetConsumedWork(SearchWork::GENERATE) > 256);
					}
					REQUIRE(search.GetCandidateRecords().empty());
					REQUIRE(search.GetRuleTriggers().empty());
					memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(10000)));
					REQUIRE(memo.GetRevision() != revision);
					break;
				}
			}
			REQUIRE(pauses >= 2);
			CAPTURE(budget.GetConsumedWork(SearchWork::MATCH), budget.GetConsumedWork(SearchWork::GENERATE),
			        budget.GetConsumedWork(SearchWork::INSERT));
			REQUIRE(pauses < 20000);
		}
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
		if (invalidate) {
			CHECK(search.GetCandidateRecords().empty());
			CHECK(search.GetRuleTriggers().empty());
			CHECK(budget.GetConsumedWork(SearchWork::INSERT) == 0);
			con.Rollback();
			return Result {};
		}
		const auto expected = limited ? NativeRuleResult::WORK_LIMIT : NativeRuleResult::BINDING_LIMIT;
		bool stopped = false;
		for (auto &event : events) {
			stopped |= event.type == SearchEventType::STATE && event.key.type == SearchTaskType::TRANSFORM &&
			           event.key.object == source.index && event.state == static_cast<idx_t>(expected);
		}
		CHECK(stopped);
		Result result;
		for (auto &record : search.GetCandidateRecords()) {
			result.records.emplace_back(record.insertion.expression.index, record.output_mapping);
		}
		REQUIRE_FALSE(result.records.empty());
		REQUIRE(search.GetRuleTriggers().size() == 1);
		CHECK(search.GetRuleTriggers()[0].candidates == result.records.size());
		CHECK(search.GetRuleTriggers()[0].completed == !limited);
		result.generate = budget.GetConsumedWork(SearchWork::GENERATE);
		result.insert = budget.GetConsumedWork(SearchWork::INSERT);
		con.Rollback();
		return result;
	};
	auto serial = run(0);
	for (idx_t slice_size : {1, 2, 19}) {
		CAPTURE(slice_size);
		auto resumed = run(slice_size);
		CHECK(resumed.records == serial.records);
		CHECK(resumed.generate == serial.generate);
		CHECK(resumed.insert == serial.insert);
	}
	run(1, true);
	run(19, true);
	if (!limited && !residual) {
		CHECK(serial.records.size() == 40);
	}
}

TEST_CASE("CBO suspended Join predicate merges preserve equal-key occurrence order",
          "[cbo][cbo_join_rules][cbo_join_generation_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto input = JoinRuleInput(planner, con,
	                           "SELECT * FROM cbo_ja a JOIN cbo_jb b ON a.k=b.k AND a.v=b.v "
	                           "AND a.k<>b.k AND a.v<>b.v AND a.k<b.k AND a.v<b.v AND a.k>b.k");
	auto &conditions = input->Cast<LogicalComparisonJoin>().conditions;
	REQUIRE(conditions.size() == 7);
	auto key = [](const JoinCondition &condition) {
		return std::make_pair(condition.GetLHS().Hash(), condition.GetRHS().Hash());
	};
	std::stable_sort(conditions.begin(), conditions.end(),
	                 [&](const JoinCondition &a, const JoinCondition &b) { return key(a) > key(b); });
	REQUIRE(key(conditions.front()) != key(conditions.back()));
	vector<JoinCondition> expected;
	for (auto &condition : conditions) {
		expected.push_back(condition.Copy());
	}
	std::stable_sort(expected.begin(), expected.end(),
	                 [&](const JoinCondition &a, const JoinCondition &b) { return key(a) < key(b); });
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	const auto revision = memo.GetRevision();
	NativeRuleRegistry registry;
	auto rule = CreateNativeJoinRule();
	rule.remaining_work_divisor = nullopt;
	rule.promise = [&](GroupExpressionId, NativeRuleContext &) {
		return memo.GetRevision() == revision;
	};
	PauseFirstJoinCopy(rule);
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	for (idx_t i = 0; i < 1000 && search.GetCandidateRecords().empty(); i++) {
		SearchBudget::WorkScope scope(budget, i ? 2 : 256, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		search.Explore(root);
	}
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	REQUIRE(search.GetCandidateRecords().size() == 2);
	for (auto &record : search.GetCandidateRecords()) {
		const auto &snapshot = memo.GetOperatorSnapshot(record.insertion.expression);
		const auto &actual = snapshot.GetOperator().Cast<LogicalComparisonJoin>().conditions;
		REQUIRE(actual.size() == expected.size());
		REQUIRE_FALSE(record.output_mapping.empty());
		for (idx_t i = 0; i < actual.size(); i++) {
			auto comparison = actual[i].Copy();
			if (record.output_mapping[0] != 0) {
				comparison.Swap();
			}
			CHECK(comparison.GetLHS().Equals(expected[i].GetLHS()));
			CHECK(comparison.GetRHS().Equals(expected[i].GetRHS()));
			CHECK(comparison.GetComparisonType() == expected[i].GetComparisonType());
		}
	}
	con.Rollback();
}

TEST_CASE("CBO bounded growing Joins execute the fixed priced native root repeatedly",
          "[cbo][cbo_join_rules][cbo_a52_join_fixed]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2"));
	const auto count = GENERATE(idx_t(2), idx_t(3), idx_t(4), idx_t(5), idx_t(6), idx_t(7), idx_t(8));
	const auto total = GENERATE(idx_t(0), idx_t(4096), idx_t(300000));
	CAPTURE(count, total);
	for (idx_t i = 0; i < count; i++) {
		auto suffix = to_string(i);
		auto table = "cbo_growth_" + suffix;
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE " + table + "(k INTEGER,v VARCHAR); INSERT INTO " + table +
		                          " VALUES (1,'a" + suffix + "'),(1,'b" + suffix + "'),(2,'x" + suffix + "'),(NULL,'n" +
		                          suffix + "')"));
	}
	auto sql = GrowingJoinSQL(count, true);
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	CHECK(expected->Collection().Count() == (idx_t(1) << count) + 1);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	Planner planner(*con.context);
	auto input = JoinRuleInput(planner, con, sql);
	CostBasedOptimizerOptions options;
	options.optional_work_limit = total;
	CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
	auto plan = optimizer.Optimize(std::move(input));
	auto &info = optimizer.GetInfo();
	CHECK(info.had_incumbent);
	CHECK(info.physical_built);
	CHECK(info.optional_work <= total);
	CHECK((info.outcome == SearchOutcome::COMPLETED || info.outcome == SearchOutcome::BUDGET_WITH_PLAN));
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = std::move(plan);
	owner.properties.always_require_rebind = false;
	optional_ptr<PhysicalOperator> physical_root = owner.physical_plan->Root();
	if (total == 0) {
		vector<reference<const PhysicalOperator>> pending {*physical_root};
		idx_t hash_joins = 0;
		while (!pending.empty()) {
			auto &node = pending.back().get();
			pending.pop_back();
			hash_joins += node.type == PhysicalOperatorType::HASH_JOIN;
			for (auto &child : node.children) {
				pending.push_back(child);
			}
		}
		CHECK(hash_joins == count - 1);
	}
	con.Commit();
	auto tuples = [](QueryResult &result) {
		map<vector<string>, idx_t> values;
		for (idx_t row = 0; row < result.Collection().Count(); row++) {
			vector<string> tuple;
			for (idx_t col = 0; col < result.GetTypes().size(); col++) {
				auto value = result.Collection().GetValue(col, row);
				tuple.push_back(value.IsNull() ? "null" : "value:" + value.ToString());
			}
			values[std::move(tuple)]++;
		}
		return values;
	};
	auto expected_tuples = tuples(*expected);
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == physical_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		CHECK(result->GetTypes() == expected->GetTypes());
		CHECK(tuples(*result) == expected_tuples);
	}
	config.get_result_collector = nullptr;
}

TEST_CASE("CBO frozen binding policy bounds actual Join alternative products",
          "[cbo][cbo_join_rules][cbo_a52_binding_policy]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_growth(k INTEGER,v VARCHAR); "
	                          "INSERT INTO cbo_growth VALUES (1,'a'),(1,'b'),(2,'x'),(NULL,'n')"));
	const auto limit = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3));
	CAPTURE(limit);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto input = JoinRuleInput(planner, con, GrowingJoinSQL(3));
	map<TableIndex, string> names;
	CollectJoinNames(*input, names);
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	auto expression = memo.GetLogicalGroupExpressions(root)[0];
	auto child = memo.GetChildGroups(expression)[0];
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	SearchBudget budget(*con.context, 300000);
	{
		NativeRuleSearch seed(optimizer, memo, budget, registry);
		REQUIRE(seed.ApplyRule(memo.GetLogicalGroupExpressions(child)[0], RuleId(0)) == NativeRuleResult::COMPLETED);
	}
	REQUIRE(memo.GetLogicalGroupExpressions(child).size() == 2);
	NativeRulePolicy policy;
	policy.binding_limit = limit;
	policy.work_limit = 65536;
	NativeRuleSearch search(optimizer, memo, budget, registry, policy);
	policy.binding_limit = 1000;
	policy.work_limit = 0;
	auto consumed = budget.GetConsumedWork();
	auto result = search.ApplyRule(expression, RuleId(0));
	CHECK(result == (limit <= 2 ? NativeRuleResult::BINDING_LIMIT : NativeRuleResult::COMPLETED));
	const auto bindings = MinValue<idx_t>(limit, 2);
	CHECK(search.GetRuleTriggers().size() == bindings);
	CHECK(search.GetCandidateRecords().size() == 8 * bindings);
	for (auto &trigger : search.GetRuleTriggers()) {
		CHECK(trigger.completed);
		CHECK(trigger.candidates == 8);
	}
	for (auto &record : search.GetCandidateRecords()) {
		CHECK(record.rule == RuleId(0));
		CHECK(record.source == expression);
		CHECK(record.target == memo.ResolveGroup(root));
		CHECK(record.output_mapping.size() == 6);
	}
	if (!limit) {
		CHECK(budget.GetConsumedWork() == consumed);
	} else {
		CHECK(MemoJoinShapes(memo, root, names) == ExhaustiveChainShapes(7, 3));
	}
	CHECK_FALSE(budget.IsExhausted());
	CHECK(budget.TryConsumeWork(SearchWork::CONTEXT));
	con.Rollback();
}

TEST_CASE("CBO native implementation jobs remain available with exploration locally stopped",
          "[cbo][cbo_join_rules][cbo_a52_implementation_policy]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_growth(k INTEGER,v VARCHAR); "
	                          "INSERT INTO cbo_growth VALUES (1,'a'),(1,'b'),(2,'x'),(NULL,'n')"));
	const auto enabled = GENERATE(false, true);
	CAPTURE(enabled);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto input = JoinRuleInput(planner, con, GrowingJoinSQL(2));
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	NativeRulePolicy policy;
	policy.enabled = enabled;
	policy.binding_limit = 0;
	policy.work_limit = 0;
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch rules(optimizer, memo, budget, registry, policy);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider, true, 100000, &rules, true);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	CHECK(result.best->IsExecutable());
	CHECK(rules.GetCandidateRecords().empty());
	CHECK_FALSE(budget.IsExhausted());
	bool implemented = false;
	for (auto &event : engine.GetJobEvents()) {
		implemented |=
		    event.key.type == SearchTaskType::IMPLEMENT_TRANSFORM && event.type == SearchEventType::COMPLETED;
	}
	CHECK(implemented);
	set<NativePhysicalImplementation> priced;
	for (auto &cost : engine.GetOptimizationContext(result.best->context).cost_contexts) {
		if (!cost->enforcer) {
			const auto &physical = memo.GetPhysicalExpression(cost->physical_expression);
			priced.insert(DecodeNativePhysicalOperator(physical.implementation));
			if (!cost->IsExecutable()) {
				CHECK_FALSE(cost->native_parameters);
			}
		}
	}
	CHECK(priced.count(NativePhysicalImplementation::HASH_JOIN) == 1);
	CHECK(priced.count(NativePhysicalImplementation::NESTED_LOOP_JOIN) == 1);
	con.Rollback();
}
