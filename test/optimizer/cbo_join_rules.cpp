#include "cbo_plan_fixture.hpp"
#include "cbo_cost_graph.hpp"
#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/optimizer/cost_based_optimizer.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"

#include "duckdb/optimizer/cbo/search/memo_search.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/optimizer/cbo/engine/physical_search_session.hpp"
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
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"

#include <algorithm>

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

set<string> MemoJoinShapes(const Memo &memo, GroupId group, const map<TableIndex, idx_t> &positions) {
	set<string> result;
	for (auto expression : memo.GetLogicalGroupExpressions(memo.ResolveGroup(group))) {
		auto &op = memo.GetOperatorSnapshot(expression).GetOperator();
		if (op.type == LogicalOperatorType::LOGICAL_GET) {
			auto table = op.Cast<LogicalGet>().table_index;
			REQUIRE(positions.count(table) == 1);
			result.insert("t" + to_string(positions.at(table)));
			continue;
		}
		REQUIRE(op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
		auto children = memo.GetChildGroups(expression);
		REQUIRE(children.size() == 2);
		for (auto &l : MemoJoinShapes(memo, children[0], positions)) {
			for (auto &r : MemoJoinShapes(memo, children[1], positions)) {
				result.insert("(" + l + "," + r + ")");
			}
		}
	}
	return result;
}

void CollectJoinPositions(const LogicalOperator &op, map<TableIndex, idx_t> &positions) {
	if (op.type == LogicalOperatorType::LOGICAL_GET) {
		positions.emplace(op.Cast<LogicalGet>().table_index, positions.size());
		return;
	}
	for (auto &child : op.children) {
		CollectJoinPositions(*child, positions);
	}
}

set<string> ExhaustiveJoinShapes(idx_t mask, idx_t count, const vector<pair<idx_t, idx_t>> &edges,
                                 set<pair<idx_t, idx_t>> &splits) {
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
		for (auto &edge : edges) {
			auto a = idx_t(1) << edge.first;
			auto b = idx_t(1) << edge.second;
			connected |= ((left & a) && (right & b)) || ((left & b) && (right & a));
		}
		if (!connected) {
			continue;
		}
		auto lhs = ExhaustiveJoinShapes(left, count, edges, splits);
		auto rhs = ExhaustiveJoinShapes(right, count, edges, splits);
		if (lhs.empty() || rhs.empty()) {
			continue;
		}
		splits.emplace(left, right);
		for (auto &l : lhs) {
			for (auto &r : rhs) {
				result.insert("(" + l + "," + r + ")");
			}
		}
	}
	return result;
}

set<string> ExhaustiveChainShapes(idx_t mask, idx_t count) {
	vector<pair<idx_t, idx_t>> edges;
	for (idx_t i = 1; i < count; i++) {
		edges.emplace_back(i - 1, i);
	}
	set<pair<idx_t, idx_t>> splits;
	return ExhaustiveJoinShapes(mask, count, edges, splits);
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
	auto orientation = CreateJoinOrientationRule();
	REQUIRE(orientation.original_input_predicate);
	CHECK_FALSE(orientation.original_input_predicate(memo, memo.GetRepresentativeExpressionId(root)));
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(memo.GetRepresentativeExpressionId(root), RuleId(0)) == NativeRuleResult::COMPLETED);
	CHECK(search.GetCandidateRecords().size() == 8);
	con.Rollback();
}

TEST_CASE("CBO simplifies projected anti joins only with non-null evidence", "[cbo][cbo_anti_statistics]") {
	const bool nullable = GENERATE(false, true);
	const bool disabled = GENERATE(false, true);
	CAPTURE(nullable, disabled);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE x AS SELECT nullif(i,0) k FROM range(10) t(i);"
	                          "CREATE TABLE y AS SELECT i k FROM range(1,5) t(i)"));
	if (nullable) {
		REQUIRE_NO_FAIL(con.Query("INSERT INTO y VALUES (NULL)"));
	}
	REQUIRE_NO_FAIL(con.Query("ANALYZE"));
	if (disabled) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='statistics_propagation'"));
	}
	con.BeginTransaction();
	Planner planner(*con.context);
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k FROM x EXCEPT SELECT k FROM y");
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 300000);
	planner.plan->ResolveOperatorTypes();
	auto plan = NativeRuleAdapter::NormalizeInput(optimizer, std::move(planner.plan), budget);
	reference<LogicalOperator> node = *plan;
	while (node.get().children.size() == 1) {
		node = *node.get().children.front();
	}
	REQUIRE(node.get().type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
	auto &join = node.get().Cast<LogicalComparisonJoin>();
	REQUIRE(join.join_type == JoinType::ANTI);
	REQUIRE(join.conditions.size() == 1);
	CHECK(join.conditions[0].GetComparisonType() ==
	      (nullable || disabled ? ExpressionType::COMPARE_NOT_DISTINCT_FROM : ExpressionType::COMPARE_EQUAL));
	con.Rollback();
}

TEST_CASE("CBO keeps computed projection placements as executable alternatives", "[cbo][cbo_placement]") {
	DuckDB db(nullptr);
	Connection con(db);
	const string policy = GENERATE("", ",projection_placement", ",statistics_propagation");
	const bool disabled = !policy.empty();
	const auto depth = GENERATE(-1, 0, 61);
	const bool lift = depth >= 0;
	const bool right = lift && GENERATE(false, true);
	CAPTURE(policy, depth, right);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE d AS SELECT i, repeat('x',100) AS v FROM range(100) t(i);"
	                          "CREATE TABLE f AS SELECT i%100 AS i FROM range(10000) t(i);"
	                          "CREATE TABLE s AS SELECT i FROM range(10) t(i)"));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='join_order,projection_pullup" + policy + "'"));
	con.BeginTransaction();
	Planner planner(*con.context);
	Parser parser(*con.context);
	string sql = "SELECT length(v) AS x FROM d JOIN f USING(i)";
	if (lift) {
		string input = "d";
		for (idx_t i = 0; i < static_cast<idx_t>(depth); i++) {
			input = "(SELECT v,i FROM " + input + ")";
		}
		auto projected = "(SELECT i,repeat(v,10) AS x FROM " + input + ") t";
		sql = "SELECT * FROM " + (right ? "s JOIN " + projected : projected + " JOIN s") + " USING(i)";
	}
	parser.ParseQuery(sql);
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 300000);
	planner.plan->ResolveOperatorTypes();
	auto plan = NativeRuleAdapter::NormalizeInput(optimizer, std::move(planner.plan), budget);
	if (lift) {
		auto join = std::move(plan->children.front());
		plan = std::move(join);
	}
	plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto status = SchedulerResult::BUDGET_EXHAUSTED;
	for (idx_t i = 0; i < 2048 && status != SchedulerResult::COMPLETED; i++) {
		SearchBudget::WorkScope slice(budget, 7, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		status = search.Explore(root);
	}
	REQUIRE(status == SchedulerResult::COMPLETED);
	bool placed = false;
	for (auto &trigger : search.GetRuleTriggers()) {
		auto &rule = registry.GetExplorationRule(trigger.rule);
		if (!rule.option || *rule.option != OptimizerType::PROJECTION_PLACEMENT) {
			continue;
		}
		CHECK_FALSE(memo.GetExpressionOrigin(trigger.expression));
		placed |= trigger.candidates > 0;
	}
	CHECK(placed == !disabled);
	auto alternatives = memo.GetLogicalGroupExpressions(root);
	REQUIRE(alternatives.size() == (disabled ? 1 : 2));
	REQUIRE_NO_FAIL(con.Query("PRAGMA disable_optimizer"));
	for (auto id : alternatives) {
		auto selected = memo.ExtractLogicalPlan(id, *planner.binder, budget);
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(selected)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == (lift ? 10 : 10000));
		for (idx_t row = 0; row < result->Collection().Count(); row++) {
			if (lift) {
				REQUIRE(result->Collection().GetValue(right ? 2 : 1, row).ToString() == string(1000, 'x'));
			} else {
				REQUIRE(result->Collection().GetValue(0, row) == Value::BIGINT(100));
			}
		}
	}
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
	bool orientation = false;
	SECTION("outer and filtering joins retain both physical orientations") {
		const string kind = GENERATE("LEFT", "FULL", "SEMI", "ANTI");
		CAPTURE(kind);
		orientation = true;
		expected_rows = kind == "LEFT" ? 6 : kind == "FULL" ? 7 : 2;
		sql = "SELECT * FROM cbo_ja a " + kind + " JOIN cbo_jb b ON a.k=b.k";
		REQUIRE_NO_FAIL(con.Query("SET threads=1; SET disabled_optimizers='join_order'"));
	}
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
	if (orientation) {
		REQUIRE(alternatives.size() == 2);
		auto &before = memo.GetOperatorSnapshot(original).GetOperator().Cast<LogicalComparisonJoin>();
		auto &after = memo.GetOperatorSnapshot(alternatives[1]).GetOperator().Cast<LogicalComparisonJoin>();
		CHECK(after.join_type == InverseJoinType(before.join_type));
		CHECK(memo.GetChildGroups(original)[0] == memo.GetChildGroups(alternatives[1])[1]);
	} else {
		REQUIRE(alternatives.size() >= 4);
	}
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
	REQUIRE(scans == (orientation ? 2 : 3));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='join_order,build_side_probe_side'"));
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

TEST_CASE("CBO resumes empty join proofs without losing preserved rows", "[cbo][cbo_join_rules][cbo_empty_join]") {
	const string join = GENERATE("JOIN", "SEMI JOIN", "ANTI JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN");
	const idx_t side = GENERATE(0, 1);
	const bool blocked = GENERATE(false, true);
	CAPTURE(join, side, blocked);
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	// Keep the syntactic side indices when binding RIGHT JOIN.
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET disabled_optimizers='join_order,build_side_probe_side'"));
	con.BeginTransaction();
	Planner planner(*con.context);
	auto input = JoinRuleInput(planner, con, "SELECT a.k FROM cbo_ja a " + join + " cbo_jb b ON a.k=b.k");
	REQUIRE(input->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
	if (join == "RIGHT JOIN") {
		REQUIRE(input->Cast<LogicalComparisonJoin>().join_type == JoinType::RIGHT);
	}
	input->children[side] = make_uniq<LogicalEmptyResult>(std::move(input->children[side]));
	input->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto status = SchedulerResult::BUDGET_EXHAUSTED;
	for (idx_t i = 0; i < 512 && status != SchedulerResult::COMPLETED; i++) {
		SearchBudget::WorkScope scope(budget, blocked ? 1 : 10000, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		status = search.Explore(root);
	}
	REQUIRE(status == SchedulerResult::COMPLETED);
	const bool empty = join == "JOIN" || join == "SEMI JOIN" || (join == "RIGHT JOIN" && side == 1) ||
	                   ((join == "LEFT JOIN" || join == "ANTI JOIN") && side == 0);
	REQUIRE(search.GetCandidateRecords().size() == idx_t(empty));
	if (empty) {
		auto id = search.GetCandidateRecords().front().insertion.expression;
		CHECK(memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_EMPTY_RESULT);
		CHECK(memo.GetChildGroups(id).empty());
		CHECK(memo.ResolveGroup(memo.GetExpressionGroup(id)) == memo.ResolveGroup(root));
	}
	con.Rollback();
}

TEST_CASE("CBO reuses completed join exchanges across search stages", "[cbo][cbo_join_rules][cbo_exchange_history]") {
	const auto join = GENERATE(string("LEFT"), string("SEMI"), string("ANTI"), string("INNER"));
	const auto sliced = GENERATE(false, true);
	CAPTURE(join, sliced);
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	con.BeginTransaction();
	Planner planner(*con.context);
	const string left = join == "INNER" ? "(SELECT k FROM cbo_ja GROUP BY k)" : "cbo_ja";
	auto input = JoinRuleInput(planner, con, "SELECT a.k FROM " + left + " a " + join + " JOIN cbo_jb b ON a.k=b.k");
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	auto source = memo.GetRepresentativeExpressionId(root);
	NativeRuleRegistry registry;
	auto exchange = registry.RegisterRule(CreateJoinOrientationRule());
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto status = SchedulerResult::BUDGET_EXHAUSTED;
	for (idx_t i = 0; i < 512 && status != SchedulerResult::COMPLETED; i++) {
		SearchBudget::WorkScope scope(budget, sliced ? 1 : 10000, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		status = search.Explore(root);
	}
	REQUIRE(status == SchedulerResult::COMPLETED);
	REQUIRE(search.GetCandidateRecords().size() == 1);
	auto triggers = search.GetRuleTriggers().size();
	search.GetMemoSearch().Prepare(1);
	REQUIRE(search.ApplyRule(source, exchange) == NativeRuleResult::COMPLETED);
	CHECK(search.GetRuleTriggers().size() == triggers);
	REQUIRE(search.GetCandidateRecords().size() == 1);
	CHECK(memo.GetLogicalGroupExpressions(root).size() == 2);
	auto other = search.GetCandidateRecords().front().insertion.expression;
	auto &children = memo.GetChildGroups(source);
	auto &flipped = memo.GetChildGroups(other);
	REQUIRE(flipped.size() == 2);
	CHECK(flipped[0] == children[1]);
	CHECK(flipped[1] == children[0]);
	con.Rollback();
}

TEST_CASE("CBO orients an inner join without crossing a derived input", "[cbo][cbo_join_rules][cbo_derived_build]") {
	const bool disabled = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	if (disabled) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='build_side_probe_side'"));
	}
	con.BeginTransaction();
	Planner planner(*con.context);
	string sql;
	bool eligible = true;
	SECTION("grouped input") {
		const bool limited = GENERATE(false, true);
		const bool chained = GENERATE(false, true);
		const string limit = limited ? "ORDER BY n DESC,k LIMIT 1" : "";
		sql = "SELECT * FROM (SELECT k,count(*) n FROM cbo_ja GROUP BY k " + limit + ") a JOIN cbo_jb b ON a.k=b.k" +
		      (chained ? " JOIN cbo_jc c ON b.k=c.k" : "");
	}
	SECTION("constant join input") {
		const auto condition = GENERATE(string("TRUE"), string("FALSE"), string("NULL::BOOLEAN"));
		eligible = condition == "TRUE";
		sql = "SELECT * FROM cbo_ja a JOIN cbo_jc c ON " + condition + " JOIN cbo_jb b ON a.k=b.k";
	}
	auto input = JoinRuleInput(planner, con, sql);
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	auto source = memo.GetRepresentativeExpressionId(root);
	auto children = memo.GetChildGroups(source);
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	bool exchanged = false;
	for (auto id : memo.GetLogicalGroupExpressions(memo.ResolveGroup(root))) {
		auto &inputs = memo.GetChildGroups(id);
		if (inputs.size() == 2 && inputs[0] == children[1] && inputs[1] == children[0]) {
			exchanged = true;
		}
	}
	CHECK(exchanged == (eligible && !disabled));
	con.Rollback();
}

TEST_CASE("CBO join generation preserves outer joins and respects disabled options", "[cbo][cbo_join_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	bool all_disabled = false;
	string sql = "SELECT * FROM cbo_ja a LEFT JOIN cbo_jb b ON a.k=b.k";
	SECTION("outer join boundary with fixed build side") {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='build_side_probe_side'"));
	}
	SECTION("join ordering disabled") {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='join_order'"));
		sql = JOIN_SQL;
	}
	SECTION("all join exploration disabled") {
		REQUIRE_NO_FAIL(con.Query(
		    "SET "
		    "disabled_optimizers='build_side_probe_side,join_order,disjunctive_join_rewriter,deliminator,empty_result_"
		    "pullup,join_to_semi_join,mark_join_simplifier,in_clause,window_join_pushdown,"
		    "duplicate_eliminated_domain,projection_placement'"));
		all_disabled = true;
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
	SearchBudget budget(*con.context, all_disabled ? 0 : 1000);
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

TEST_CASE("CBO Memo distinguishes join output permutations before copying operators",
          "[cbo][cbo_join_rules][cbo_join_projection_hash]") {
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto plan = JoinRuleInput(planner, con);
	MemoProfile profile;
	Memo memo(1000, 100000, &profile);
	auto root = memo.InsertLogicalPlan(plan->Copy(*con.context));
	auto source = memo.GetRepresentativeExpressionId(root);
	auto children = memo.GetChildGroups(source);
	vector<idx_t> order {0, 1, 2, 3};
	idx_t count = 0;
	do {
		auto copy = plan->Copy(*con.context);
		auto &join = copy->Cast<LogicalComparisonJoin>();
		for (auto slot : order) {
			join.left_projection_map.emplace_back(slot);
		}
		join.ResolveOperatorTypes();
		auto mapping = order;
		mapping.push_back(4);
		mapping.push_back(5);
		auto snapshot = NativeOperatorSnapshot::CaptureOperator(std::move(copy)).snapshot;
		auto entry = memo.InsertEquivalentExpression(root, std::move(snapshot), children, std::move(mapping));
		if (!count) {
			CHECK(entry.expression == source);
		}
		count++;
	} while (std::next_permutation(order.begin(), order.end()));
	CHECK(memo.GetLogicalGroupExpressions(root).size() == count);
	CHECK(profile.counters[static_cast<idx_t>(MemoProfileKind::EQUAL)].calls <= 2 * count);
	con.Rollback();
}

TEST_CASE("CBO join enumeration reaches affordable roots with multi-relation predicates",
          "[cbo][cbo_join_rules][cbo_join_split_work]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_growth(k BIGINT, v BIGINT)"));
	auto sql = GrowingJoinSQL(2);
	for (idx_t i = 2; i < 9; i++) {
		sql += " JOIN cbo_growth t" + to_string(i) + " ON t" + to_string(i) + ".k=coalesce(t" + to_string(i - 1) +
		       ".k,t" + to_string(i - 2) + ".k)";
	}
	con.BeginTransaction();
	Planner planner(*con.context);
	auto input = JoinRuleInput(planner, con, sql);
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	NativeRuleRegistry registry;
	registry.RegisterRule(CreateNativeJoinRule());
	SearchBudget budget(*con.context, 300000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(memo.GetRepresentativeExpressionId(root), RuleId(0)) == NativeRuleResult::COMPLETED);
	CHECK(memo.GetLogicalGroupExpressions(root).size() > 1);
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
	map<TableIndex, idx_t> positions;
	CollectJoinPositions(*input, positions);
	REQUIRE(positions.size() == count);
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
	auto actual = MemoJoinShapes(memo, root, positions);
	auto expected = ExhaustiveChainShapes((idx_t(1) << count) - 1, count);
	CHECK(expected.size() == (count == 2 ? 2 : count == 3 ? 8 : count == 4 ? 40 : 224));
	CHECK(actual == expected);
	CHECK(search.GetCandidateRecords().size() == expected.size());
	CHECK(budget.GetConsumedWork(SearchWork::GENERATE) < *policy.work_limit);
	CHECK_FALSE(budget.IsExhausted());
	con.Rollback();
}

static void CheckFixedJoinRoot(Connection &con, PreparedStatement &prepared, QueryResult &expected,
                               PhysicalOperator &physical_root, bool ordered = false) {
	auto tuples = [ordered](QueryResult &result) {
		map<vector<string>, idx_t> values;
		for (idx_t row = 0; row < result.Collection().Count(); row++) {
			vector<string> tuple;
			if (ordered) {
				tuple.push_back(to_string(row));
			}
			for (idx_t col = 0; col < result.GetTypes().size(); col++) {
				auto value = result.Collection().GetValue(col, row);
				tuple.push_back(value.IsNull() ? "null" : "value:" + value.ToString());
			}
			values[std::move(tuple)]++;
		}
		return values;
	};
	auto expected_tuples = tuples(expected);
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == &physical_root);
		collections++;
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto result = prepared.Execute();
		REQUIRE_NO_FAIL(*result);
		CHECK(result->GetTypes() == expected.GetTypes());
		CHECK(tuples(*result) == expected_tuples);
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 2);
}

TEST_CASE("CBO exploration prices each connected Join split across stage stops",
          "[cbo][cbo_join_rules][cbo_exploration_closure][cbo_join_graph_pricing]") {
	struct Graph {
		idx_t tables;
		vector<pair<idx_t, idx_t>> edges;
		string joins;
		idx_t trees;
		idx_t splits;
		idx_t rows;
	};
	const vector<Graph> graphs {
	    {3, {{0, 1}, {1, 2}}, "JOIN g1 ON g0.k=g1.k JOIN g2 ON g1.k=g2.k", 8, 8, 34},
	    {4, {{0, 1}, {1, 2}, {2, 3}}, "JOIN g1 ON g0.k=g1.k JOIN g2 ON g1.k=g2.k JOIN g3 ON g2.k=g3.k", 40, 20, 164},
	    {4, {{0, 1}, {0, 2}, {0, 3}}, "JOIN g1 ON g0.k=g1.k JOIN g2 ON g0.k=g2.k JOIN g3 ON g0.k=g3.k", 48, 24, 164},
	    {4,
	     {{0, 1}, {1, 2}, {2, 3}, {0, 3}},
	     "JOIN g1 ON g0.k=g1.k JOIN g2 ON g1.k=g2.k JOIN g3 ON g2.k=g3.k AND g0.v=g3.v",
	     80,
	     36,
	     34}};
	const auto graph_index = GENERATE(0, 1, 2, 3);
	const auto &graph = graphs.at(graph_index);
	const auto variant = graph_index == 0 ? GENERATE(0, 1, 2, 3, 4, 5) : 0;
	const bool grouped = variant != 0;
	const bool bag = variant >= 4;
	const bool windowed = variant == 2 || bag;
	const bool shared = variant >= 3;
	const auto count = graph.tables;
	string sql = "SELECT * FROM g0 " + graph.joins;
	if (grouped) {
		sql = "SELECT g0.k,count(*) AS n";
		if (windowed) {
			sql += ",sum(count(*)) OVER (ORDER BY g0.k),row_number() OVER (ORDER BY g0.k DESC)";
		}
		sql += " FROM g0 " + graph.joins + " GROUP BY g0.k HAVING g0.k <> 1 ORDER BY n DESC,g0.k LIMIT 2 OFFSET 1";
	}
	if (bag) {
		sql = "WITH q AS MATERIALIZED (" + sql + ") SELECT n FROM q " +
		      (variant == 4 ? "INTERSECT ALL SELECT n FROM q" : "EXCEPT ALL SELECT n FROM q WHERE k=2");
	} else if (shared) {
		sql = "WITH q AS MATERIALIZED (" + sql +
		      ") SELECT k,n,0 AS src FROM q UNION ALL "
		      "SELECT k,n,1 AS src FROM q ORDER BY src,k";
	}
	CAPTURE(sql);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	for (idx_t i = 0; i < count; i++) {
		const auto name = "g" + to_string(i);
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE " + name + " AS SELECT (i%7)::INTEGER k, i v FROM range(" +
		                          to_string(5 + i * 9) + ") t(i)"));
	}
	const auto all = (idx_t(1) << count) - 1;
	set<pair<idx_t, idx_t>> splits;
	const auto expected = ExhaustiveJoinShapes(all, count, graph.edges, splits);
	REQUIRE(expected.size() == graph.trees);
	REQUIRE(splits.size() == graph.splits);
	auto rows = con.Query(sql);
	REQUIRE_NO_FAIL(*rows);
	if (bag) {
		// Both retained keys have six matches. The filtered right branch removes one occurrence.
		REQUIRE(rows->Collection().Count() == (variant == 4 ? 2 : 1));
		for (idx_t i = 0; i < rows->Collection().Count(); i++) {
			CHECK(rows->Collection().GetValue(0, i) == Value::BIGINT(6));
		}
	} else if (shared) {
		// Offset skips key 0 (eight matches). Keys 2 and 3 each have two times three matches.
		REQUIRE(rows->Collection().Count() == 4);
		for (idx_t i = 0; i < 4; i++) {
			CHECK(rows->Collection().GetValue(0, i) == Value::INTEGER(2 + i % 2));
			CHECK(rows->Collection().GetValue(1, i) == Value::BIGINT(6));
			CHECK(rows->Collection().GetValue(2, i) == Value::INTEGER(i / 2));
		}
	} else {
		REQUIRE(rows->Collection().Count() == (grouped ? 2 : graph.rows));
	}
	class LocalPruning final : public PhysicalSearchSession {
	public:
		using PhysicalSearchSession::PhysicalSearchSession;
		bool CanBoundRootCost(const OptimizationContextKey &) const override {
			return false;
		}
	};
	using Quote = pair<vector<idx_t>, pair<double, double>>;
	vector<pair<RequiredProperties, DerivedProperties>> properties;
	struct Prices {
		vector<Quote> quotes;
		idx_t comparisons = 0;
		vector<pair<vector<idx_t>, double>> complete;
		vector<pair<string, vector<double>>> records;
		pair<string, vector<double>> best;
	};
	const idx_t total = 8000000;
	auto run = [&](bool prune, idx_t slice, bool warmup = false, bool local_only = false) {
		CAPTURE(prune, slice, warmup, local_only);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		Planner planner(*con.context);
		auto input = JoinRuleInput(planner, con, sql);
		map<TableIndex, idx_t> positions;
		CollectJoinPositions(*input, positions);
		REQUIRE(positions.size() == count);
		Optimizer optimizer(*planner.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input));
		auto join_root = root;
		if (shared) {
			auto id = memo.GetRepresentativeExpressionId(root);
			REQUIRE(memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
			join_root = memo.GetChildGroups(id)[0];
		}
		NativeRuleRegistry registry;
		if (grouped) {
			RegisterNativeTopNRules(registry);
			while (true) {
				auto id = memo.GetRepresentativeExpressionId(join_root);
				if (memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
					break;
				}
				auto &children = memo.GetChildGroups(id);
				REQUIRE(children.size() == 1);
				join_root = children[0];
			}
		}
		auto join = CreateNativeJoinRule();
		if (slice < total) {
			// Isolate scheduler stops from the production fraction of the remaining stage budget.
			join.remaining_work_divisor = nullopt;
		}
		registry.RegisterRule(std::move(join));
		SearchBudget budget(*con.context, total);
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		NativeStatisticsProvider stats(*con.context, memo, budget);
		unique_ptr<PhysicalSearchSession> session;
		if (local_only) {
			session = make_uniq<LocalPruning>(*con.context, memo, stats);
		} else {
			session = make_uniq<PhysicalSearchSession>(*con.context, memo, stats);
		}
		auto &provider = *session;
		SearchEngine engine(memo, stats, budget, provider, prune, 100000, &rules);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchResult result;
		if (warmup) {
			result = engine.OptimizeStages(root, required, {{SearchStageId(6), nullopt, 127}});
			REQUIRE(result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
			REQUIRE(result.best);
			REQUIRE(result.best->IsExecutable());
		}
		for (idx_t attempt = 0; attempt < 20000; attempt++) {
			const auto before = budget.GetConsumedWork();
			result = engine.OptimizeStages(root, required, {{SearchStageId(7), nullopt, slice}});
			REQUIRE(budget.GetConsumedWork() - before <= slice);
			REQUIRE(result.best);
			REQUIRE(result.best->IsExecutable());
			REQUIRE(result.best->key->statistics == stats.GetVersion());
			if (result.outcome == SearchOutcome::COMPLETED) {
				break;
			}
			REQUIRE(result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
		}
		CAPTURE(budget.GetConsumedWork());
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(engine.GetOptimizationContext(result.best->context).state == OptimizationContextState::OPTIMIZED);
		if (slice < total) {
			REQUIRE(budget.GetConsumedWork() > slice);
		}
		auto actual = MemoJoinShapes(memo, join_root, positions);
		CAPTURE(expected.size(), actual.size());
		REQUIRE(actual == expected);
		Prices prices;
		const auto version = stats.GetVersion();
		set<pair<idx_t, idx_t>> hash, nested;
		using Impl = NativePhysicalImplementation;
		map<Impl, shared_ptr<const CostContext>> roots;
		map<CTEExecutionPolicy, shared_ptr<const CostContext>> shared_roots;
		using Tree = pair<idx_t, string>;
		std::function<Tree(const CostContext &)> tree = [&](const CostContext &plan) -> Tree {
			REQUIRE(plan.IsExecutable());
			REQUIRE(plan.key->stage == SearchStageId(7));
			REQUIRE(plan.key->statistics == version);
			auto implementation = provider.GetParameters(plan).implementation;
			if (implementation == NativePhysicalImplementation::TABLE_SCAN) {
				const auto &get = memo.GetOperatorSnapshot(plan.expression).GetOperator().Cast<LogicalGet>();
				const auto position = positions.at(get.table_index);
				return {idx_t(1) << position, "t" + to_string(position)};
			}
			const auto &inputs = plan.key->inputs;
			if (!inputs.cte_plans.empty()) {
				REQUIRE(shared);
				REQUIRE(inputs.cte_plans.size() == 1);
				REQUIRE(inputs.cte_statistics.size() == 1);
				const auto &binding = inputs.cte_plans.front();
				const auto &stats_input = inputs.cte_statistics.front();
				REQUIRE(binding.producer);
				CHECK(stats_input.cte == binding.cte);
				CHECK(stats_input.selected == binding.producer->statistics);
				CHECK(stats_input.baseline == binding.producer->baseline_statistics);
				for (auto &child : plan.children) {
					CHECK(child->key->inputs.cte_plans == inputs.cte_plans);
					CHECK(child->key->inputs.cte_statistics == inputs.cte_statistics);
				}
			}
			if (implementation == Impl::COLUMN_DATA_SCAN) {
				REQUIRE(shared);
				REQUIRE(inputs.cte_plans.size() == 1);
				return {0, "ref"};
			}
			if (plan.children.size() == 1) {
				REQUIRE(grouped);
				auto child = tree(*plan.children[0]);
				REQUIRE(child.first == (plan.key->inputs.cte_plans.empty() ? all : 0));
				return {child.first, to_string(static_cast<idx_t>(implementation)) + "(" + child.second + ")"};
			}
			REQUIRE(plan.children.size() == 2);
			auto left = tree(*plan.children[0]);
			auto right = tree(*plan.children[1]);
			REQUIRE((left.first & right.first) == 0);
			if (implementation == Impl::MATERIALIZED_CTE) {
				REQUIRE(shared);
				REQUIRE(left.first == all);
				REQUIRE(right.first == 0);
				const auto &bindings = plan.children[1]->key->inputs.cte_plans;
				REQUIRE(bindings.size() == 1);
				CHECK(bindings[0].producer == plan.children[0]);
				CHECK(bindings[0].execution_policy == plan.input.cte_policy);
				return {all, "cte" + to_string(static_cast<idx_t>(plan.input.cte_policy)) + "(" + left.second + "," +
				                 right.second + ")"};
			}
			if (implementation == Impl::EXCEPT_ALL || implementation == Impl::INTERSECT_ALL) {
				REQUIRE(bag);
				REQUIRE(implementation == (variant == 4 ? Impl::INTERSECT_ALL : Impl::EXCEPT_ALL));
				REQUIRE(left.first == 0);
				REQUIRE(right.first == 0);
				return {0, string(variant == 4 ? "intersect_all(" : "except_all(") + left.second + "," + right.second +
				               ")"};
			}
			if (implementation == Impl::UNION_ALL) {
				REQUIRE(shared);
				REQUIRE_FALSE(bag);
				REQUIRE(left.first == 0);
				REQUIRE(right.first == 0);
				return {0, "union(" + left.second + "," + right.second + ")"};
			}
			const bool is_hash = implementation == NativePhysicalImplementation::HASH_JOIN;
			REQUIRE((is_hash || implementation == NativePhysicalImplementation::NESTED_LOOP_JOIN));
			(is_hash ? hash : nested).emplace(left.first, right.first);
			return {left.first | right.first, string(is_hash ? "H(" : "N(") + left.second + "," + right.second + ")"};
		};
		idx_t windows = 0, bags = 0;
		auto price = [&](const CostContext &plan) {
			vector<CostEstimate> children;
			for (auto &child : plan.children) {
				children.push_back(child->cost);
			}
			const auto recalculated = NativeCostModel().Estimate(plan.input, plan.key->environment.resources, children);
			const auto &cost = plan.cost;
			REQUIRE(recalculated.feasible);
			if (plan.input.operation == CostOperation::INTERSECT_ALL ||
			    plan.input.operation == CostOperation::EXCEPT_ALL) {
				bags++;
				REQUIRE(children.size() == 2);
				REQUIRE(plan.input.window_inputs.size() == 2);
				for (idx_t i = 0; i < 2; i++) {
					const auto &window = plan.input.window_inputs[i];
					CHECK(window.partitioned);
					CHECK(window.grouping.width_bytes > 0);
					CHECK(window.grouping.global_rows ==
					      plan.children[i]->statistics->GetCardinalityForCost().GetDouble());
				}
				auto lower = NativeCostModel().GetLowerBound(plan.input, plan.key->environment.resources, children);
				CHECK(lower.total <= cost.total);
				CHECK(lower.peak_memory_bytes <= cost.peak_memory_bytes);
			}
			if (plan.input.operation == CostOperation::WINDOW) {
				windows++;
				REQUIRE(children.size() == 1);
				REQUIRE(plan.input.window_stages.size() >= 2);
				auto running = children.front();
				for (auto stage : plan.input.window_stages) {
					stage.executions = plan.input.executions;
					stage.topology = plan.input.topology;
					stage.threads = plan.input.threads;
					stage.parallel = plan.input.parallel;
					running = NativeCostModel().Estimate(stage, plan.key->environment.resources, {running});
					REQUIRE(running.feasible);
				}
				CHECK(running.total == cost.total);
				CHECK(running.peak_memory_bytes == cost.peak_memory_bytes);
				CHECK(cost.child_cost == children.front().total);
				auto lower = NativeCostModel().GetLowerBound(plan.input, plan.key->environment.resources, children);
				CHECK(lower.total <= cost.total);
				CHECK(lower.peak_memory_bytes <= cost.peak_memory_bytes);
			}
			CHECK(recalculated.total == cost.total);
			CHECK(recalculated.startup == cost.startup);
			CHECK(recalculated.peak_memory_bytes == cost.peak_memory_bytes);
			return make_pair(tree(plan).second, vector<double> {cost.total, cost.startup, cost.peak_memory_bytes,
			                                                    cost.global_rows, cost.cpu_work, cost.child_cost});
		};
		idx_t skipped = 0, tightened = 0;
		for (idx_t i = 0; i < engine.GetContextCount(); i++) {
			const auto &context = engine.GetOptimizationContext(OptimizationContextId(i));
			if (context.key->stage != SearchStageId(7) || !(context.key->statistics == version) ||
			    context.key->implementations != provider.GetVersion()) {
				continue;
			}
			for (auto &record : context.cost_contexts) {
				vector<idx_t> identity {i, record->expression.index, record->physical_expression.index,
				                        record->implementation.index, record->optimization_request};
				for (auto &child : record->children) {
					identity.push_back(child->id.index);
				}
				auto total = record->cost.total;
				auto child_cost = record->cost.child_cost;
				if (record->pruned) {
					skipped++;
					vector<CostEstimate> children;
					for (auto &child : record->children) {
						children.push_back(child->cost);
					}
					const auto &resources = context.key->environment.resources;
					const auto full = NativeCostModel().Estimate(record->input, resources, children);
					REQUIRE(full.feasible);
					total = full.total;
					child_cost = full.child_cost;
					auto local = NativeCostModel().GetLowerBound(record->input, resources);
					auto &bound = record->cost;
					CHECK(bound.total <= full.total);
					CHECK(bound.peak_memory_bytes <= full.peak_memory_bytes);
					if (record->input.operation == CostOperation::WINDOW) {
						CHECK(bound.child_cost == 0);
						CHECK(bound.total == local.total);
					} else {
						CHECK(bound.child_cost == full.child_cost);
						CHECK(bound.total == local.total + full.child_cost);
					}
					tightened += CheckPruningWitness(context, *record, full) >= local.total;
				} else {
					REQUIRE(record->IsExecutable());
					if (shared && record->input.operation == CostOperation::CTE) {
						shared_roots.emplace(record->input.cte_policy, record);
					} else if (grouped && memo.GetExpressionGroup(record->expression) == root) {
						roots.emplace(provider.GetParameters(*record).implementation, record);
					}
					prices.records.push_back(price(*record));
				}
				prices.complete.emplace_back(std::move(identity), total);
				if (!shared) {
					// Match sources, physical families and properties across session-local recipe IDs.
					vector<idx_t> shape;
					vector<reference<const CostContext>> stack {*record};
					while (!stack.empty()) {
						auto &node = stack.back().get();
						stack.pop_back();
						const auto &op = memo.GetOperatorSnapshot(node.expression).GetOperator();
						auto family = memo.GetPhysicalExpression(node.physical_expression).implementation;
						auto entry = make_pair(node.key->required, node.properties);
						auto found = std::find(properties.begin(), properties.end(), entry);
						auto index = NumericCast<idx_t>(found - properties.begin());
						if (found == properties.end()) {
							properties.push_back(std::move(entry));
						}
						shape.insert(shape.end(), {idx_t(op.type), family.index, index, node.optimization_request,
						                           node.children.size()});
						if (op.type == LogicalOperatorType::LOGICAL_GET) {
							shape.push_back(positions.at(op.Cast<LogicalGet>().table_index));
						}
						for (auto &input : node.children) {
							stack.emplace_back(*input);
						}
					}
					prices.quotes.emplace_back(std::move(shape), make_pair(total, child_cost));
				}
			}
		}
		prices.comparisons = engine.GetFrontierComparisonCount();
		CAPTURE(skipped, tightened, engine.GetPrunedCandidateCount());
		if (prune) {
			CHECK(tightened > 0);
		}
		CHECK(skipped == engine.GetPrunedCandidateCount());
		REQUIRE(tree(*result.best).first == all);
		prices.best = price(*result.best);
		CHECK((windows > 0) == windowed);
		CHECK((bags > 0) == bag);
		if (shared) {
			REQUIRE(shared_roots.count(CTEExecutionPolicy::ADAPTIVE));
			REQUIRE(shared_roots.count(CTEExecutionPolicy::MATERIALIZE));
		}
		if (!prune) {
			CHECK(hash == splits);
			CHECK(nested == splits);
			if (grouped && !shared) {
				REQUIRE(roots.size() == 2);
				REQUIRE(roots.count(Impl::STREAMING_LIMIT));
				REQUIRE(roots.count(Impl::TOP_N));
			}
		}
		std::sort(prices.quotes.begin(), prices.quotes.end());
		std::sort(prices.records.begin(), prices.records.end());
		auto build = [&](const CostContext &record) {
			auto selection =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, record, provider, budget, *planner.binder);
			return SealAndTranslate(*con.context, std::move(selection));
		};
		vector<unique_ptr<PhysicalPlan>> plans;
		plans.push_back(build(*result.best));
		for (auto &entry : shared_roots) {
			if (entry.first != result.best->input.cte_policy) {
				plans.push_back(build(*entry.second));
			}
		}
		for (auto &entry : roots) {
			if (entry.first != provider.GetParameters(*result.best).implementation) {
				plans.push_back(build(*entry.second));
			}
		}
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.properties.always_require_rebind = false;
		con.Commit();
		for (auto &plan : plans) {
			owner.physical_plan = std::move(plan);
			CheckFixedJoinRoot(con, *prepared, *rows, owner.physical_plan->Root(), grouped);
		}
		return prices;
	};
	const auto serial = run(false, total);
	const idx_t slice = count == 3 ? 127 : 1021;
	const auto sliced = run(false, slice);
	CHECK(sliced.best == serial.best);
	CHECK(sliced.records == serial.records);
	const auto pruned = run(true, total, false, !shared);
	const auto pruned_sliced = run(true, slice, false, !shared);
	CHECK(pruned.best == serial.best);
	CHECK(pruned_sliced.best == serial.best);
	CHECK(pruned_sliced.records == pruned.records);
	CHECK(pruned.comparisons <= serial.comparisons);
	CHECK(pruned_sliced.comparisons <= sliced.comparisons);
	CHECK(pruned.complete == serial.complete);
	CHECK(pruned_sliced.complete == sliced.complete);
	if (!shared) {
		const auto bounded = run(true, total);
		const auto resumed = run(true, slice);
		CHECK(bounded.best == serial.best);
		CHECK(resumed.best == serial.best);
		CHECK(resumed.quotes == bounded.quotes);
		CHECK(resumed.records == bounded.records);
		CHECK(bounded.comparisons <= serial.comparisons);
		CHECK(resumed.comparisons <= sliced.comparisons);
		CHECK(std::includes(serial.quotes.begin(), serial.quotes.end(), bounded.quotes.begin(), bounded.quotes.end()));
		vector<Quote> missing;
		std::set_difference(serial.quotes.begin(), serial.quotes.end(), bounded.quotes.begin(), bounded.quotes.end(),
		                    std::back_inserter(missing));
		for (auto &quote : missing) {
			CHECK(quote.second.second > serial.best.second.front());
		}
	}
	const auto warm = run(false, total, true);
	CHECK(warm.best == serial.best);
	CHECK(warm.records == serial.records);
}

TEST_CASE("CBO join enumeration checks full output maps before copying a binding",
          "[cbo][cbo_join_rules][cbo_join_generation_resume]") {
	const bool nested = GENERATE(false, true);
	const bool full = GENERATE(false, true);
	CAPTURE(nested, full);
	DuckDB db(nullptr);
	Connection con(db);
	JoinRuleTables(con);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto plan = JoinRuleInput(planner, con);
	auto &join = (nested ? *plan->children[0] : *plan).Cast<LogicalComparisonJoin>();
	if (full) {
		join.right_projection_map = {ProjectionIndex(1), ProjectionIndex(0)};
	} else {
		join.right_projection_map = {ProjectionIndex(0)};
	}
	plan->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto source = memo.GetRepresentativeExpressionId(root);
	NativeRuleRegistry registry;
	registry.RegisterRule(CreateNativeJoinRule());
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(source, RuleId(0)) == NativeRuleResult::COMPLETED);
	REQUIRE(search.GetRuleTriggers().size() == 1);
	CHECK(search.GetRuleTriggers().front().legal == full);
	CHECK(search.GetCandidateRecords().empty() == !full);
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
	CheckFixedJoinRoot(con, *prepared, *expected, *physical_root);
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
	map<TableIndex, idx_t> positions;
	CollectJoinPositions(*input, positions);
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
		CHECK(MemoJoinShapes(memo, root, positions) == ExhaustiveChainShapes(7, 3));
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
	PhysicalSearchSession provider(*con.context, memo, statistics);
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
			priced.insert(NativeImplementation(physical.implementation));
			if (!cost->IsExecutable()) {
				CHECK_FALSE(cost->parameters);
			}
		}
	}
	CHECK(priced.count(NativePhysicalImplementation::HASH_JOIN) == 1);
	CHECK(priced.count(NativePhysicalImplementation::NESTED_LOOP_JOIN) == 1);
	con.Rollback();
}
