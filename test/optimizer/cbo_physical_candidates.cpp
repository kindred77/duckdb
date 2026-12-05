#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/physical_candidate.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"

using namespace duckdb;

namespace {
GroupId BindCandidateQuery(Connection &con, Memo &memo, const string &sql) {
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	return memo.InsertLogicalPlan(std::move(planner.plan));
}

GroupId FindCandidateJoin(const Memo &memo) {
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		auto expression = GroupExpressionId(i);
		if (memo.GetOperatorSnapshot(expression).GetOperator().type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			return memo.GetExpressionGroup(expression);
		}
	}
	throw InternalException("Missing test join");
}
} // namespace

TEST_CASE("CBO native candidate legality agrees with fixed construction", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_left(k INTEGER); CREATE TABLE cp_right(k INTEGER)"));
	con.BeginTransaction();
	for (auto comparison : {string("="), string("<")}) {
		Memo memo;
		BindCandidateQuery(con, memo, "SELECT * FROM cp_left a JOIN cp_right b ON a.k" + comparison + "b.k");
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
		auto group = FindCandidateJoin(memo);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		auto candidates = provider.GetCandidates(group, required, {}, budget);
		REQUIRE(candidates.complete);
		REQUIRE(candidates.candidates.size() == (comparison == "=" ? 2 : 1));
		bool hash = false;
		bool nested = false;
		for (auto &candidate : candidates.candidates) {
			REQUIRE(candidate.executable);
			const auto &recipe = provider.GetRecipe(candidate.implementation);
			hash = hash || recipe.implementation == NativePhysicalImplementation::HASH_JOIN;
			nested = nested || recipe.implementation == NativePhysicalImplementation::NESTED_LOOP_JOIN;
			REQUIRE(recipe.expression == candidate.expression);
			REQUIRE(candidate.children.size() == 2);
			REQUIRE(candidate.cost.build_child == 1);
			auto properties = candidate.derive(required, {});
			REQUIRE(properties.Satisfies(required, LocalTopology()));
			REQUIRE(properties.order.keys.empty());
			for (idx_t child = 0; child < 2; child++) {
				auto request = candidate.child_request(child, required, {});
				REQUIRE(request.required.columns.size() == 1);
				REQUIRE(request.required.order.keys.empty());
			}
		}
		REQUIRE(hash == (comparison == "="));
		REQUIRE(nested);
	}
	con.Rollback();
}

TEST_CASE("CBO native seed is registered before optional quota and survives zero budget",
          "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_seed(k INTEGER); INSERT INTO cp_seed VALUES(1),(2)"));
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo, "SELECT k FROM cp_seed WHERE k>0 ORDER BY k DESC NULLS FIRST LIMIT 1");
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto seed = engine.CreateIncumbent(group, required);
	REQUIRE(seed);
	REQUIRE(seed->cost.feasible);
	REQUIRE(budget.GetConsumedWork() == 0);
	REQUIRE(provider.GetRecipe(seed->implementation).implementation == NativePhysicalImplementation::STREAMING_LIMIT);
	auto result = engine.Optimize(group, required);
	REQUIRE(result.outcome == SearchOutcome::BUDGET_WITH_PLAN);
	REQUIRE(result.best);
	REQUIRE(result.best->cost.total == seed->cost.total);
	con.Rollback();
}

TEST_CASE("CBO native sort recipes enforce order without claiming rewind or remote execution",
          "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo, "SELECT 42 x");
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	required.order.keys = {{0, OrderType::DESCENDING, OrderByNullType::NULLS_FIRST, ""}};
	required.order.scope = PropertyScope::GLOBAL;
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(group, required);
	REQUIRE(result.best);
	REQUIRE(result.best->properties.Satisfies(required, LocalTopology()));
	REQUIRE(result.best->enforcer);
	const auto &recipe = provider.GetRecipe(result.best->implementation);
	REQUIRE(recipe.enforced_order == required.order);
	REQUIRE(recipe.implementation == NativePhysicalImplementation::ORDER);
	REQUIRE_FALSE(result.best->properties.rewindability.replay);
	REQUIRE(result.best->children.size() == 1);
	REQUIRE(result.best->children[0]->key.required.order.keys.empty());
	SearchEnvironment remote;
	remote.topology.hosts = 2;
	REQUIRE_FALSE(provider.GetSeedCandidate(group, required, remote, budget));
	required.rewindability.mark_restore = true;
	REQUIRE_FALSE(provider.GetSeedCandidate(group, required, {}, budget));
	con.Rollback();
}

TEST_CASE("CBO sort cost responds to packed key width", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE sort_width AS SELECT i FROM range(1000) t(i)"));
	con.BeginTransaction();
	for (bool explicit_order : {false, true}) {
		vector<double> cpu_costs;
		for (auto type : {string("SMALLINT"), string("BIGINT")}) {
			CAPTURE(explicit_order, type);
			Memo memo;
			auto group = BindCandidateQuery(con, memo,
			                                "SELECT i::" + type + " k, i::" + type + " id FROM sort_width" +
			                                    (explicit_order ? " ORDER BY k,id" : ""));
			SearchBudget budget(*con.context, 100000);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(group, budget);
			if (!explicit_order) {
				required.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""},
				                       {1, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
				required.order.scope = PropertyScope::GLOBAL;
			}
			SearchEngine engine(memo, statistics, budget, provider);
			auto result = engine.Optimize(group, required);
			REQUIRE(result.best);
			REQUIRE(result.best->enforcer == !explicit_order);
			REQUIRE(result.best->properties.Satisfies(required, LocalTopology()));
			REQUIRE(result.best->children.size() == 1);
			cpu_costs.push_back(result.best->cost.cpu_work - result.best->children[0]->cost.cpu_work);
		}
		REQUIRE(cpu_costs[0] < cpu_costs[1]);
	}
	con.Rollback();
}

TEST_CASE("CBO empty order preserves the native pass through plan", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT 42 x");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto order = make_uniq<LogicalOrder>(vector<BoundOrderByNode>());
	order->children.push_back(std::move(planner.plan));
	order->ResolveOperatorTypes();
	Memo memo;
	auto group = memo.InsertLogicalPlan(std::move(order));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto seed = engine.CreateIncumbent(group, required);
	REQUIRE(seed);
	REQUIRE(seed->children.size() == 1);
	REQUIRE(seed->cost.total == seed->children[0]->cost.total);
	REQUIRE(seed->cost.startup == seed->children[0]->cost.startup);
	REQUIRE(seed->cost.peak_memory_bytes == seed->children[0]->cost.peak_memory_bytes);
	con.Rollback();
}

TEST_CASE("CBO native join cost selection changes with source cardinality", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_one(k INTEGER); INSERT INTO cp_one VALUES(1); "
	                          "CREATE TABLE cp_many(k INTEGER); INSERT INTO cp_many SELECT i FROM range(32) t(i)"));
	con.BeginTransaction();
	for (auto table : {string("cp_one"), string("cp_many")}) {
		Memo memo;
		BindCandidateQuery(con, memo, "SELECT a.k FROM " + table + " a JOIN " + table + " b ON a.k=b.k");
		auto group = FindCandidateJoin(memo);
		SearchBudget budget(*con.context, 200000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(group, required);
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		REQUIRE(provider.GetRecipe(result.best->implementation).implementation ==
		        (table == "cp_one" ? NativePhysicalImplementation::NESTED_LOOP_JOIN
		                           : NativePhysicalImplementation::HASH_JOIN));
		REQUIRE(result.best->cost.build_rows == (table == "cp_one" ? 1 : 32));
		REQUIRE(result.best->cost.memory_is_estimate);
	}
	con.Rollback();
}

TEST_CASE("CBO native registration preserves a seed at optional budget boundaries", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo, "SELECT 42 x");
	for (idx_t limit = 0; limit <= 80; limit++) {
		CAPTURE(limit);
		SearchBudget budget(*con.context, limit);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(group, required);
		REQUIRE(result.best);
		REQUIRE(result.best->cost.feasible);
		REQUIRE(budget.GetConsumedWork() <= limit);
		REQUIRE((result.outcome == SearchOutcome::COMPLETED || result.outcome == SearchOutcome::BUDGET_WITH_PLAN));
	}
	con.Rollback();
}

TEST_CASE("CBO native recipe identity is immutable and rejects stale Memo versions", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo, "SELECT 42 x");
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	auto seed = provider.GetSeedCandidate(group, required, {}, budget);
	REQUIRE(seed);
	auto next = provider.GetSeedCandidate(group, required, {}, budget);
	REQUIRE(next);
	REQUIRE(seed->implementation == next->implementation);
	const auto &recipe = provider.GetRecipe(seed->implementation);
	auto version = provider.GetVersion();
	auto memo_version = memo.GetVersion();
	BindCandidateQuery(con, memo, "SELECT 'another' x");
	REQUIRE(provider.GetVersion() != version);
	REQUIRE_THROWS_WITH(provider.GetRecipe(seed->implementation), Catch::Contains("Stale"));
	auto current = provider.GetSeedCandidate(group, required, {}, budget);
	REQUIRE(current);
	REQUIRE(current->implementation != seed->implementation);
	REQUIRE(recipe.expression == current->expression);
	REQUIRE(recipe.memo_version == memo_version);
	con.Rollback();
}

TEST_CASE("CBO native canonical output columns survive typed slot permutations", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = BindCandidateQuery(con, memo, "SELECT 7::INTEGER a,'z'::VARCHAR b");
	auto swapped = BindCandidateQuery(con, memo, "SELECT 'z'::VARCHAR b,7::INTEGER a");
	memo.MergeGroups(root, swapped, {1, 0});
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	REQUIRE(required.columns == vector<PropertyColumn> {{0, LogicalType::INTEGER}, {1, LogicalType::VARCHAR}});
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	REQUIRE(result.best->properties.Satisfies(required, LocalTopology()));
	con.Rollback();
}

TEST_CASE("CBO native ordered child requests map projection output slots", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = BindCandidateQuery(con, memo, "SELECT b,a FROM (SELECT 7 a,11 b) t");
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	required.order.keys = {{0, OrderType::DESCENDING, OrderByNullType::NULLS_FIRST, ""}};
	required.order.scope = PropertyScope::GLOBAL;
	auto batch = provider.GetCandidates(root, required, {}, budget);
	bool tested = false;
	for (auto &candidate : batch.candidates) {
		if (provider.GetRecipe(candidate.implementation).implementation != NativePhysicalImplementation::PROJECTION) {
			continue;
		}
		auto child_request = candidate.child_request(0, required, {});
		REQUIRE(child_request.required.order.keys.size() == 1);
		REQUIRE(child_request.required.order.keys[0].slot == 1);
		DerivedProperties child;
		static_cast<PlanProperties &>(child) = child_request.required;
		child.distribution.type = DistributionType::SINGLE;
		child.distribution.placements = {0};
		auto derived = candidate.derive(required, {child});
		REQUIRE(derived.Satisfies(required, LocalTopology()));
		tested = true;
	}
	REQUIRE(tested);
	con.Rollback();
}

TEST_CASE("CBO native candidates accept unused available outer bindings", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo, "SELECT 42 x");
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	required.correlations = {{ColumnBinding(TableIndex(99), ProjectionIndex(0)), 1, LogicalType::INTEGER}};
	SearchEngine engine(memo, statistics, budget, provider);
	auto plan = engine.CreateIncumbent(group, required);
	REQUIRE(plan);
	REQUIRE(plan->properties.correlations.empty());
	REQUIRE(plan->properties.Satisfies(required, LocalTopology()));
	con.Rollback();
}

TEST_CASE("CBO native ordered seed uses an already registered logical order", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo, "SELECT 42 x ORDER BY x DESC NULLS FIRST");
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	required.order.keys = {{0, OrderType::DESCENDING, OrderByNullType::NULLS_FIRST, ""}};
	required.order.scope = PropertyScope::GLOBAL;
	SearchEngine engine(memo, statistics, budget, provider);
	auto plan = engine.CreateIncumbent(group, required);
	REQUIRE(plan);
	REQUIRE_FALSE(plan->enforcer);
	REQUIRE(provider.GetRecipe(plan->implementation).enforced_order.keys.empty());
	REQUIRE(plan->properties.order.Satisfies(required.order));
	con.Rollback();
}

TEST_CASE("CBO native unknown memory and interruption cannot turn into fallback success",
          "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_memory(k INTEGER); INSERT INTO cp_memory VALUES(1),(2)"));
	con.BeginTransaction();
	Memo memo;
	BindCandidateQuery(con, memo, "SELECT a.k FROM cp_memory a JOIN cp_memory b ON a.k=b.k");
	auto group = FindCandidateJoin(memo);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	SearchEnvironment environment;
	environment.resources.require_known_memory = true;
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(group, required, environment);
	REQUIRE(result.outcome == SearchOutcome::NO_FEASIBLE_PLAN);
	REQUIRE_FALSE(result.best);
	con.Interrupt();
	REQUIRE_THROWS_WITH(provider.GetSeedCandidate(group, required, {}, budget), Catch::Contains("Interrupted!"));
	con.Rollback();
}

TEST_CASE("CBO native recipes expire with their query statistics", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo, "SELECT 42 x");
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	auto seed = provider.GetSeedCandidate(group, required, {}, budget);
	REQUIRE(seed);
	con.Rollback();
	REQUIRE_THROWS_WITH(provider.GetRecipe(seed->implementation), Catch::Contains("stale CBO statistics"));
}

TEST_CASE("CBO native aggregate profiles size declared state without constructing operators",
          "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_aggregate(k INTEGER,v INTEGER); "
	                          "INSERT INTO cp_aggregate VALUES(1,10),(1,NULL),(2,20)"));
	con.BeginTransaction();
	for (auto grouped : {false, true}) {
		Memo memo;
		BindCandidateQuery(con, memo,
		                   grouped ? "SELECT k,sum(v),count(*) FROM cp_aggregate GROUP BY k"
		                           : "SELECT sum(v),count(*) FROM cp_aggregate");
		GroupId group;
		for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
			auto expression = GroupExpressionId(i);
			if (memo.GetOperatorSnapshot(expression).GetOperator().type ==
			    LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				group = memo.GetExpressionGroup(expression);
			}
		}
		REQUIRE(group.IsValid());
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		auto seed = provider.GetSeedCandidate(group, required, {}, budget);
		REQUIRE(seed);
		REQUIRE(provider.GetRecipe(seed->implementation).implementation ==
		        (grouped ? NativePhysicalImplementation::HASH_AGGREGATE
		                 : NativePhysicalImplementation::UNGROUPED_AGGREGATE));
		REQUIRE(seed->cost.operation == CostOperation::HASH_AGGREGATE);
		REQUIRE(seed->cost.groups >= 1);
		REQUIRE(seed->cost.group_state_bytes > 64);
		REQUIRE(seed->cost.variable_state);
		REQUIRE_FALSE(seed->cost.can_spill);
		REQUIRE(seed->cost.inputs.size() == 1);
		REQUIRE(seed->cost.inputs[0].local_rows == 3);
		REQUIRE(seed->derive(required, {}).order.keys.empty());
	}
	con.Rollback();
}

TEST_CASE("CBO native projection registration work grows linearly with column count",
          "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	vector<idx_t> work;
	for (idx_t columns : {32, 128}) {
		string sql = "SELECT ";
		for (idx_t i = 0; i < columns; i++) {
			sql += (i ? "," : "") + string("c") + std::to_string(columns - i - 1);
		}
		sql += " FROM (SELECT ";
		for (idx_t i = 0; i < columns; i++) {
			sql += (i ? "," : "") + std::to_string(i) + " c" + std::to_string(i);
		}
		sql += ") t";
		Memo memo;
		auto group = BindCandidateQuery(con, memo, sql);
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		auto candidates = provider.GetCandidates(group, required, {}, budget);
		REQUIRE(candidates.complete);
		REQUIRE(candidates.candidates.size() == 1);
		REQUIRE(candidates.candidates[0].child_request(0, required, {}).required.columns.size() == columns);
		work.push_back(budget.GetConsumedWork());
	}
	REQUIRE(work[0] > 0);
	REQUIRE(work[1] <= 6 * work[0]);
	con.Rollback();
}

TEST_CASE("CBO native comparison key work charges both input cardinalities", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE cp_key_small(k INTEGER); INSERT INTO cp_key_small VALUES(1); "
	              "CREATE TABLE cp_key_large(k INTEGER); INSERT INTO cp_key_large SELECT i FROM range(32) t(i)"));
	con.BeginTransaction();
	for (auto reversed : {false, true}) {
		Memo memo;
		auto left = reversed ? "cp_key_large" : "cp_key_small";
		auto right = reversed ? "cp_key_small" : "cp_key_large";
		BindCandidateQuery(con, memo, string("SELECT a.k FROM ") + left + " a JOIN " + right + " b ON a.k=b.k");
		auto group = FindCandidateJoin(memo);
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		auto batch = provider.GetCandidates(group, required, {}, budget);
		REQUIRE(batch.candidates.size() == 2);
		for (auto &candidate : batch.candidates) {
			REQUIRE(candidate.cost.extra_cpu_work == 33);
		}
	}
	con.Rollback();
}

TEST_CASE("CBO perfect hash recipe freezes native range statistics without changing Memo",
          "[cbo][cbo_physical_candidates][cbo_perfect_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_perfect(v BIGINT,k INTEGER); "
	                          "INSERT INTO cp_perfect SELECT i,(i%4)-2 FROM range(10000) t(i)"));
	con.BeginTransaction();
	Memo memo;
	BindCandidateQuery(con, memo, "SELECT sum(v),k FROM (SELECT v,k FROM cp_perfect) p GROUP BY k");
	GroupExpressionId aggregate_id;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		auto id = GroupExpressionId(i);
		if (memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			aggregate_id = id;
		}
	}
	REQUIRE(aggregate_id.IsValid());
	const auto &aggregate = memo.GetOperatorSnapshot(aggregate_id).GetOperator().Cast<LogicalAggregate>();
	REQUIRE(aggregate.group_stats.empty());
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	auto group = memo.GetExpressionGroup(aggregate_id);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	auto candidates = provider.GetCandidates(group, required, {}, budget);
	REQUIRE(candidates.complete);
	bool found = false;
	for (auto &candidate : candidates.candidates) {
		const auto &recipe = provider.GetRecipe(candidate.implementation);
		if (recipe.implementation != NativePhysicalImplementation::PERFECT_HASH_AGGREGATE) {
			continue;
		}
		found = true;
		REQUIRE(candidate.cost.allocated_groups == 8);
		REQUIRE(candidate.cost.group_state_bytes > 1);
		REQUIRE(recipe.group_statistics.size() == 1);
		REQUIRE(NumericStats::Min(*recipe.group_statistics[0]) == Value::INTEGER(-2));
		REQUIRE(NumericStats::Max(*recipe.group_statistics[0]) == Value::INTEGER(1));
	}
	REQUIRE(found);
	REQUIRE(aggregate.group_stats.empty());
	Settings::Set<PerfectHtThresholdSetting>(*con.context, SetScope::LOCAL, Value::INTEGER(1));
	REQUIRE_THROWS_WITH(provider.GetVersion(), Catch::Contains("perfect hash threshold changed"));
	con.Rollback();
}
