#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/search_engine.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"

#include <limits>

using namespace duckdb;

namespace {
RequiredProperties FrameworkRequest(bool ordered = false) {
	RequiredProperties result;
	result.columns = {{0, LogicalType::INTEGER}};
	if (ordered) {
		result.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
		result.order.scope = PropertyScope::GLOBAL;
	}
	return result;
}

SearchCandidate FrameworkLeaf(GroupExpressionId expression, idx_t id, double work, bool ordered = false) {
	SearchCandidate result;
	result.implementation = ImplementationId(id);
	result.expression = expression;
	// Explicit framework feasibility only; native executable recipes are registered in S4.
	result.executable = true;
	result.cost.extra_cpu_work = work;
	result.derive = [ordered](const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
		DerivedProperties properties;
		static_cast<PlanProperties &>(properties) = FrameworkRequest(ordered);
		return properties;
	};
	return result;
}

class FrameworkProvider : public PhysicalCandidateProvider {
public:
	explicit FrameworkProvider(const Memo &memo) : memo(memo) {
	}
	const Memo &memo;
	vector<SearchCandidate> candidates;
	vector<idx_t> seeds;
	idx_t version = 0;
	idx_t enumerations = 0;
	std::function<void()> on_enumerate;

	idx_t GetVersion() const override {
		return version;
	}
	optional<SearchCandidate> GetSeedCandidate(GroupId group, const RequiredProperties &required,
	                                           const SearchEnvironment &, SearchBudget &) override {
		for (auto id : seeds) {
			for (auto &candidate : candidates) {
				if (candidate.implementation.index == id &&
				    memo.ResolveGroup(memo.GetExpressionGroup(candidate.expression)) == group &&
				    candidate.derive(required, {}).Satisfies(required, LocalTopology())) {
					return candidate;
				}
			}
		}
		return nullopt;
	}
	SearchCandidateBatch GetCandidates(GroupId group, const RequiredProperties &required, const SearchEnvironment &,
	                                   SearchBudget &budget) override {
		enumerations++;
		if (on_enumerate) {
			on_enumerate();
		}
		SearchCandidateBatch result;
		for (auto &candidate : candidates) {
			if (memo.ResolveGroup(memo.GetExpressionGroup(candidate.expression)) != group ||
			    (candidate.enforcer && required.order.keys.empty())) {
				continue;
			}
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				result.complete = false;
				break;
			}
			result.candidates.push_back(candidate);
		}
		return result;
	}
};

SearchCandidate FrameworkSort(GroupExpressionId expression, GroupId group) {
	auto result = FrameworkLeaf(expression, 3, 10, true);
	result.enforcer = true;
	result.children = {group};
	result.cost.operation = CostOperation::SORT;
	result.cost.inputs = {CostRelation()};
	result.child_request = [](idx_t, const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
		return FrameworkRequest();
	};
	return result;
}
} // namespace

TEST_CASE("CBO context search separates Any and ordered winners", "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(expression, 1, 2), FrameworkLeaf(expression, 2, 6, true),
	                       FrameworkSort(expression, root)};
	provider.seeds = {1, 2};
	SearchEngine engine(memo, statistics, budget, provider);
	auto any = engine.Optimize(root, FrameworkRequest());
	REQUIRE(any.outcome == SearchOutcome::COMPLETED);
	REQUIRE(any.best->implementation == ImplementationId(1));
	auto ordered = engine.Optimize(root, FrameworkRequest(true));
	REQUIRE(ordered.outcome == SearchOutcome::COMPLETED);
	REQUIRE(ordered.best->implementation == ImplementationId(2));
	REQUIRE(ordered.best->properties.Satisfies(FrameworkRequest(true), LocalTopology()));
	REQUIRE_FALSE(any.best->context == ordered.best->context);
	REQUIRE(ordered.best->cost.total == 6);
	con.Rollback();
}

TEST_CASE("CBO context search fixes complete child requests and selected implementations", "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
	auto plan = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
	plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto root_expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(root_expression)[0];
	auto child_expression = memo.GetRepresentativeExpressionId(child);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(child_expression, 1, 2), FrameworkLeaf(child_expression, 2, 6, true)};
	auto parent = FrameworkLeaf(root_expression, 4, 1);
	parent.children = {child};
	parent.cost.operation = CostOperation::PROJECTION;
	parent.cost.inputs = {CostRelation()};
	parent.child_request = [](idx_t, const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
		return FrameworkRequest(true);
	};
	provider.candidates.push_back(parent);
	provider.seeds = {1, 2, 4};
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best->cost.total == 7);
	REQUIRE(result.best->children.size() == 1);
	REQUIRE(result.best->children[0]->implementation == ImplementationId(2));
	REQUIRE(result.best->children[0]->key.required.order.keys.size() == 1);
	REQUIRE(budget.GetConsumedWork(SearchWork::DEPENDENCY) > 0);
	auto any_child = engine.Optimize(child, FrameworkRequest());
	REQUIRE(any_child.best->implementation == ImplementationId(1));
	REQUIRE(result.best->children[0]->implementation == ImplementationId(2));
	con.Rollback();
}

TEST_CASE("CBO context cache isolates environments and invalidates new candidates and merges",
          "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(expression, 1, 2)};
	provider.seeds = {1};
	SearchEngine engine(memo, statistics, budget, provider);
	auto initial = engine.Optimize(root, FrameworkRequest());
	auto calls = provider.enumerations;
	auto cached = engine.Optimize(root, FrameworkRequest());
	REQUIRE(cached.best == initial.best);
	REQUIRE(provider.enumerations == calls);
	SearchEnvironment environment;
	environment.correlation = 1;
	auto correlated = engine.Optimize(root, FrameworkRequest(), environment);
	REQUIRE_FALSE(correlated.best->context == initial.best->context);
	environment.capabilities = 1;
	auto capabilities = engine.Optimize(root, FrameworkRequest(), environment);
	REQUIRE_FALSE(capabilities.best->context == correlated.best->context);
	environment.resources.memory_limit_bytes = 123;
	auto resources = engine.Optimize(root, FrameworkRequest(), environment);
	REQUIRE_FALSE(resources.best->context == capabilities.best->context);
	provider.candidates.push_back(FrameworkLeaf(expression, 2, 1));
	provider.version++;
	auto updated = engine.Optimize(root, FrameworkRequest());
	REQUIRE(updated.best->implementation == ImplementationId(2));
	REQUIRE(initial.best->cost.total == 2);
	REQUIRE_FALSE(updated.best->key.implementations == initial.best->key.implementations);
	auto alias = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(2)));
	memo.MergeGroups(root, alias);
	auto merged = engine.Optimize(alias, FrameworkRequest());
	REQUIRE(merged.best->key.group == memo.ResolveGroup(root));
	REQUIRE_FALSE(merged.best->key.statistics == updated.best->key.statistics);
	con.Rollback();
}

TEST_CASE("CBO zero optional quota preserves only a verified framework incumbent", "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(expression, 1, 9), FrameworkLeaf(expression, 2, 2)};
	SECTION("registered feasible seed") {
		provider.seeds = {1};
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, FrameworkRequest());
		REQUIRE(result.outcome == SearchOutcome::BUDGET_WITH_PLAN);
		REQUIRE(result.best->implementation == ImplementationId(1));
		REQUIRE(provider.enumerations == 0);
	}
	SECTION("no feasible seed") {
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, FrameworkRequest());
		REQUIRE(result.outcome == SearchOutcome::BUDGET_WITHOUT_PLAN);
		REQUIRE_FALSE(result.best);
	}
	REQUIRE(budget.GetConsumedWork() == 0);
	REQUIRE(budget.GetMandatoryWorkCount() > 0);
	con.Rollback();
}

TEST_CASE("CBO pruning matches hand-enumerated framework costs and deterministic ties", "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	for (auto pruning : {false, true}) {
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		provider.candidates = {FrameworkLeaf(expression, 4, 9), FrameworkLeaf(expression, 2, 2),
		                       FrameworkLeaf(expression, 1, 2), FrameworkLeaf(expression, 3, 20)};
		provider.seeds = {4};
		SearchEngine engine(memo, statistics, budget, provider, pruning);
		auto result = engine.Optimize(root, FrameworkRequest());
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best->cost.total == 2);
		REQUIRE(result.best->implementation == ImplementationId(1));
		if (pruning) {
			REQUIRE(engine.GetPrunedCandidateCount() > 0);
		}
	}
	con.Rollback();
}

TEST_CASE("CBO context search propagates cancellation and native callback errors", "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(expression, 1, 2)};
	provider.seeds = {1};
	SearchEngine engine(memo, statistics, budget, provider);
	SECTION("native cancellation") {
		con.Interrupt();
		REQUIRE_THROWS_WITH(engine.Optimize(root, FrameworkRequest()), Catch::Contains("Interrupted!"));
	}
	SECTION("native error after incumbent") {
		provider.on_enumerate = []() {
			throw InternalException("framework metadata error");
		};
		REQUIRE_THROWS_WITH(engine.Optimize(root, FrameworkRequest()), Catch::Contains("framework metadata error"));
		REQUIRE_THROWS_WITH(engine.Optimize(root, FrameworkRequest()), Catch::Contains("failed CBO search"));
	}
	SECTION("candidate set changes while enumerating") {
		provider.on_enumerate = [&]() {
			provider.version++;
		};
		REQUIRE_THROWS_WITH(engine.Optimize(root, FrameworkRequest()), Catch::Contains("changed during CBO search"));
	}
	REQUIRE_FALSE(budget.IsExhausted());
	con.Rollback();
}

TEST_CASE("CBO parent resource feasibility retains a slower smaller child", "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(make_uniq<LogicalDummyScan>(TableIndex(0)),
	                                                                  make_uniq<LogicalDummyScan>(TableIndex(1))));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto groups = memo.GetChildGroups(expression);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto fast = FrameworkLeaf(memo.GetRepresentativeExpressionId(groups[0]), 1, 1);
	fast.cost.fixed_memory_bytes = 60;
	auto small = FrameworkLeaf(memo.GetRepresentativeExpressionId(groups[0]), 2, 4);
	small.cost.fixed_memory_bytes = 5;
	auto right = FrameworkLeaf(memo.GetRepresentativeExpressionId(groups[1]), 3, 1);
	right.cost.fixed_memory_bytes = 30;
	auto parent = FrameworkLeaf(expression, 4, 1);
	parent.children = groups;
	parent.cost.operation = CostOperation::NESTED_LOOP_JOIN;
	parent.cost.inputs = {CostRelation(), CostRelation()};
	parent.cost.fixed_memory_bytes = 20;
	parent.child_request = [](idx_t, const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
		return FrameworkRequest();
	};
	provider.candidates = {fast, small, right, parent};
	provider.seeds = {1, 3, 4};
	SearchEnvironment environment;
	environment.resources.memory_limit_bytes = 100;
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, FrameworkRequest(), environment);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best->cost.total == 6);
	REQUIRE(result.best->cost.peak_memory_bytes == 55);
	REQUIRE(result.best->children[0]->implementation == ImplementationId(2));
	con.Rollback();
}

TEST_CASE("CBO dependent child requests retain useful stronger properties", "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(make_uniq<LogicalDummyScan>(TableIndex(0)),
	                                                                  make_uniq<LogicalDummyScan>(TableIndex(1))));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto groups = memo.GetChildGroups(expression);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto left_expr = memo.GetRepresentativeExpressionId(groups[0]);
	auto right_expr = memo.GetRepresentativeExpressionId(groups[1]);
	auto parent = FrameworkLeaf(expression, 5, 1);
	parent.children = groups;
	parent.cost.operation = CostOperation::NESTED_LOOP_JOIN;
	parent.cost.inputs = {CostRelation(), CostRelation()};
	parent.child_request = [](idx_t child, const RequiredProperties &,
	                          const vector<reference<const DerivedProperties>> &children) {
		return FrameworkRequest(child == 1 && children[0].get().order.keys.empty());
	};
	provider.candidates = {FrameworkLeaf(left_expr, 1, 1), FrameworkLeaf(left_expr, 2, 4, true),
	                       FrameworkLeaf(right_expr, 3, 1), FrameworkLeaf(right_expr, 4, 20, true), parent};
	provider.seeds = {1, 3, 4, 5};
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best->cost.total == 6);
	REQUIRE(result.best->children[0]->implementation == ImplementationId(2));
	REQUIRE(result.best->children[1]->implementation == ImplementationId(3));
	con.Rollback();
}

TEST_CASE("CBO resource frontiers match a complete Cartesian enumeration", "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(make_uniq<LogicalDummyScan>(TableIndex(0)),
	                                                                  make_uniq<LogicalDummyScan>(TableIndex(1))));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto groups = memo.GetChildGroups(expression);
	const vector<double> left_work {1, 4, 2};
	const vector<double> left_memory {60, 5, 15};
	const vector<double> right_work {1, 5};
	const vector<double> right_memory {30, 1};
	for (auto pruning : {false, true}) {
		for (auto memory : {40.0, 65.0, 100.0, 110.0}) {
			SearchBudget budget(*con.context, 100000);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			FrameworkProvider provider(memo);
			for (idx_t i = 0; i < left_work.size(); i++) {
				auto candidate = FrameworkLeaf(memo.GetRepresentativeExpressionId(groups[0]), i + 1, left_work[i]);
				candidate.cost.fixed_memory_bytes = left_memory[i];
				candidate.cost.output.has_unknown_rows = i == 2;
				provider.candidates.push_back(std::move(candidate));
			}
			for (idx_t i = 0; i < right_work.size(); i++) {
				auto candidate = FrameworkLeaf(memo.GetRepresentativeExpressionId(groups[1]), i + 4, right_work[i]);
				candidate.cost.fixed_memory_bytes = right_memory[i];
				provider.candidates.push_back(std::move(candidate));
			}
			auto parent = FrameworkLeaf(expression, 6, 1);
			parent.children = groups;
			parent.cost.operation = CostOperation::NESTED_LOOP_JOIN;
			parent.cost.inputs = {CostRelation(), CostRelation()};
			parent.cost.fixed_memory_bytes = 20;
			parent.child_request = [](idx_t, const RequiredProperties &,
			                          const vector<reference<const DerivedProperties>> &) {
				return FrameworkRequest();
			};
			provider.candidates.push_back(parent);
			provider.seeds = {2, 5, 6};
			SearchEnvironment environment;
			environment.resources.memory_limit_bytes = memory;
			SearchEngine engine(memo, statistics, budget, provider, pruning);
			auto result = engine.Optimize(root, FrameworkRequest(), environment);
			double expected = 1000;
			idx_t expected_left = 0;
			idx_t expected_right = 0;
			for (idx_t left = 0; left < left_work.size(); left++) {
				for (idx_t right = 0; right < right_work.size(); right++) {
					const auto work = 1 + left_work[left] + right_work[right];
					if (20 + left_memory[left] + right_memory[right] <= memory && work < expected) {
						expected = work;
						expected_left = left + 1;
						expected_right = right + 4;
					}
				}
			}
			REQUIRE(result.outcome == SearchOutcome::COMPLETED);
			REQUIRE(result.best->cost.total == expected);
			REQUIRE(result.best->children[0]->implementation == ImplementationId(expected_left));
			REQUIRE(result.best->children[1]->implementation == ImplementationId(expected_right));
			REQUIRE(result.best->cost.peak_memory_bytes <= memory);
			REQUIRE(result.best->cost.statistics_unknown == (expected_left == 3));
		}
	}
	con.Rollback();
}

TEST_CASE("CBO memory frontiers preserve deterministic ties when both children fit", "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(make_uniq<LogicalDummyScan>(TableIndex(0)),
	                                                                  make_uniq<LogicalDummyScan>(TableIndex(1))));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto groups = memo.GetChildGroups(expression);
	for (auto memory : {100.0, 110.0}) {
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		auto large = FrameworkLeaf(memo.GetRepresentativeExpressionId(groups[0]), 1, 2);
		large.cost.fixed_memory_bytes = 60;
		auto small = FrameworkLeaf(memo.GetRepresentativeExpressionId(groups[0]), 2, 2);
		small.cost.fixed_memory_bytes = 5;
		auto right = FrameworkLeaf(memo.GetRepresentativeExpressionId(groups[1]), 3, 1);
		right.cost.fixed_memory_bytes = 30;
		auto parent = FrameworkLeaf(expression, 4, 1);
		parent.children = groups;
		parent.cost.operation = CostOperation::NESTED_LOOP_JOIN;
		parent.cost.inputs = {CostRelation(), CostRelation()};
		parent.cost.fixed_memory_bytes = 20;
		parent.child_request = [](idx_t, const RequiredProperties &,
		                          const vector<reference<const DerivedProperties>> &) {
			return FrameworkRequest();
		};
		provider.candidates = {large, small, right, parent};
		provider.seeds = {2, 3, 4};
		SearchEnvironment environment;
		environment.resources.memory_limit_bytes = memory;
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, FrameworkRequest(), environment);
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best->cost.total == 4);
		REQUIRE(result.best->children[0]->implementation == ImplementationId(memory == 110 ? 1 : 2));
	}
	con.Rollback();
}

TEST_CASE("CBO callback cannot conceal a rejected search reentry", "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 2)};
	provider.seeds = {1};
	SearchEngine engine(memo, statistics, budget, provider);
	provider.on_enumerate = [&]() {
		try {
			engine.Optimize(root, FrameworkRequest());
		} catch (const InternalException &) {
		}
	};
	REQUIRE_THROWS_WITH(engine.Optimize(root, FrameworkRequest()), Catch::Contains("failed CBO search"));
	con.Rollback();
}

TEST_CASE("CBO fixed child environments isolate correlation and repeated execution", "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
	auto plan = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
	plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto parent = FrameworkLeaf(expression, 2, 1);
	parent.children = {child};
	parent.cost.operation = CostOperation::PROJECTION;
	parent.cost.inputs = {CostRelation()};
	parent.child_request = [](idx_t, const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
		ChildOptimizationRequest request(FrameworkRequest());
		SearchEnvironment environment;
		environment.correlation = 17;
		environment.executions = 3;
		request.environment = environment;
		return request;
	};
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(child), 1, 2), parent};
	provider.seeds = {1, 2};
	SearchEnvironment environment;
	environment.executions = 2;
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, FrameworkRequest(), environment);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best->cost.total == 8);
	REQUIRE(result.best->cost.executions == 2);
	REQUIRE(result.best->children[0]->key.environment.correlation == 17);
	REQUIRE(result.best->children[0]->key.environment.executions == 3);
	REQUIRE(result.best->children[0]->cost.total == 6);
	auto independent = engine.Optimize(child, FrameworkRequest(), environment);
	REQUIRE(independent.best->cost.total == 4);
	REQUIRE_FALSE(independent.best->context == result.best->children[0]->context);
	con.Rollback();
}

TEST_CASE("CBO budget boundaries preserve valid incumbents without masking infeasibility", "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	for (idx_t quota = 0; quota <= 32; quota++) {
		SearchBudget budget(*con.context, quota);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		provider.candidates = {FrameworkLeaf(expression, 1, 9), FrameworkLeaf(expression, 2, 2)};
		provider.seeds = {1};
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, FrameworkRequest());
		REQUIRE(result.best);
		REQUIRE(result.best->cost.feasible);
		REQUIRE(result.best->cost.total <= 9);
		REQUIRE(budget.GetConsumedWork() <= quota);
		if (result.outcome == SearchOutcome::COMPLETED) {
			REQUIRE(result.best->implementation == ImplementationId(2));
		} else {
			REQUIRE(result.outcome == SearchOutcome::BUDGET_WITH_PLAN);
			REQUIRE(budget.IsExhausted());
		}
	}
	SECTION("infeasible registered seed still permits an optional feasible candidate") {
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		auto infeasible = FrameworkLeaf(expression, 1, 1);
		infeasible.executable = false;
		provider.candidates = {infeasible, FrameworkLeaf(expression, 2, 4)};
		provider.seeds = {1};
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, FrameworkRequest());
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best->implementation == ImplementationId(2));
	}
	SECTION("complete search has no feasible implementation") {
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, FrameworkRequest());
		REQUIRE(result.outcome == SearchOutcome::NO_FEASIBLE_PLAN);
		REQUIRE_FALSE(result.best);
		REQUIRE_FALSE(budget.IsExhausted());
	}
	con.Rollback();
}

TEST_CASE("CBO context search normalizes aliased output slots before matching order", "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto constants = [](idx_t table, bool reversed) {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(reversed ? 9 : 7)));
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(reversed ? 7 : 9)));
		auto result = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
		result->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		return result;
	};
	auto root = memo.InsertLogicalPlan(constants(1, false));
	auto alias = memo.InsertLogicalPlan(constants(2, true));
	memo.MergeGroups(root, alias, {1, 0});
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	for (idx_t slot = 0; slot < 2; slot++) {
		auto candidate = FrameworkLeaf(expression, slot + 1, 2, true);
		candidate.derive = [slot](const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
			DerivedProperties properties;
			properties.columns = {{0, LogicalType::INTEGER}, {1, LogicalType::INTEGER}};
			properties.order.keys = {{slot, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
			properties.order.scope = PropertyScope::GLOBAL;
			return properties;
		};
		provider.candidates.push_back(std::move(candidate));
	}
	provider.seeds = {1, 2};
	SearchEngine engine(memo, statistics, budget, provider);
	auto request = FrameworkRequest(true);
	request.columns.push_back({1, LogicalType::INTEGER});
	auto result = engine.Optimize(alias, request);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best->implementation == ImplementationId(2));
	REQUIRE(result.best->key.required.order.keys[0].slot == 1);
	con.Rollback();
}

TEST_CASE("CBO context task dependencies reject cyclic implementations", "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto candidate = FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 1);
	candidate.children = {root};
	candidate.cost.operation = CostOperation::PROJECTION;
	candidate.cost.inputs = {CostRelation()};
	candidate.child_request = [](idx_t, const RequiredProperties &,
	                             const vector<reference<const DerivedProperties>> &) {
		return FrameworkRequest();
	};
	provider.candidates = {candidate};
	SearchEngine engine(memo, statistics, budget, provider);
	REQUIRE_THROWS_WITH(engine.Optimize(root, FrameworkRequest()), Catch::Contains("cycle"));
	con.Rollback();
}

TEST_CASE("CBO search does not turn invalid execution profiles into finite work", "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto candidate = FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 2);
	candidate.cost.executions = std::numeric_limits<double>::infinity();
	provider.candidates = {candidate};
	provider.seeds = {1};
	SearchEngine engine(memo, statistics, budget, provider);
	REQUIRE_THROWS_WITH(engine.Optimize(root, FrameworkRequest()), Catch::Contains("positive finite executions"));
	con.Rollback();
}

TEST_CASE("CBO incumbent construction keeps its registered child seed after optional optimization",
          "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
	auto plan = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
	plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto fast = FrameworkLeaf(memo.GetRepresentativeExpressionId(child), 1, 1);
	fast.cost.fixed_memory_bytes = 90;
	auto seed = FrameworkLeaf(memo.GetRepresentativeExpressionId(child), 2, 4);
	seed.cost.fixed_memory_bytes = 5;
	auto parent = FrameworkLeaf(expression, 3, 1);
	parent.children = {child};
	parent.cost.operation = CostOperation::PROJECTION;
	parent.cost.inputs = {CostRelation()};
	parent.cost.fixed_memory_bytes = 20;
	parent.child_request = [](idx_t, const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
		return FrameworkRequest();
	};
	provider.candidates = {fast, seed, parent};
	provider.seeds = {2, 3};
	SearchEnvironment environment;
	environment.resources.memory_limit_bytes = 100;
	SearchEngine engine(memo, statistics, budget, provider);
	auto optimized_child = engine.Optimize(child, FrameworkRequest(), environment);
	REQUIRE(optimized_child.best->implementation == ImplementationId(1));
	auto consumed = budget.GetConsumedWork();
	auto incumbent = engine.CreateIncumbent(root, FrameworkRequest(), environment);
	REQUIRE(incumbent);
	REQUIRE(incumbent->children[0]->implementation == ImplementationId(2));
	REQUIRE(incumbent->cost.total == 5);
	REQUIRE(budget.GetConsumedWork() == consumed);
	con.Rollback();
}

TEST_CASE("CBO registered order enforcement is selected with a fixed Any child", "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(expression, 1, 2), FrameworkSort(expression, root)};
	provider.seeds = {1};
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, FrameworkRequest(true));
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best->enforcer);
	REQUIRE(result.best->implementation == ImplementationId(3));
	REQUIRE(result.best->cost.total == 12);
	REQUIRE(result.best->children[0]->implementation == ImplementationId(1));
	REQUIRE(result.best->children[0]->key.required.order.keys.empty());
	con.Rollback();
}

TEST_CASE("CBO context identity includes complete request and planning environment values",
          "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 2, true)};
	provider.seeds = {1};
	SearchEngine engine(memo, statistics, budget, provider);
	auto request = FrameworkRequest(true);
	auto initial = engine.Optimize(root, request);
	const auto count = engine.GetContextCount();
	request.order.keys[0].direction = OrderType::DESCENDING;
	REQUIRE(engine.Optimize(root, request).outcome == SearchOutcome::NO_FEASIBLE_PLAN);
	REQUIRE(engine.GetContextCount() == count + 1);
	request = FrameworkRequest(true);
	request.order.keys[0].null_order = OrderByNullType::NULLS_FIRST;
	REQUIRE(engine.Optimize(root, request).outcome == SearchOutcome::NO_FEASIBLE_PLAN);
	request = FrameworkRequest(true);
	request.columns[0].type = LogicalType::BIGINT;
	REQUIRE(engine.Optimize(root, request).outcome == SearchOutcome::NO_FEASIBLE_PLAN);
	request = FrameworkRequest(true);
	request.rewindability.replay = true;
	REQUIRE(engine.Optimize(root, request).outcome == SearchOutcome::NO_FEASIBLE_PLAN);
	SearchEnvironment environment;
	environment.configuration = 1;
	auto configuration = engine.Optimize(root, FrameworkRequest(true), environment);
	REQUIRE_FALSE(configuration.best->context == initial.best->context);
	environment.resource_version = 1;
	auto resource_version = engine.Optimize(root, FrameworkRequest(true), environment);
	REQUIRE_FALSE(resource_version.best->context == configuration.best->context);
	environment.resources.require_known_memory = true;
	auto memory_policy = engine.Optimize(root, FrameworkRequest(true), environment);
	REQUIRE_FALSE(memory_policy.best->context == resource_version.best->context);
	environment.topology.workers_per_host = 2;
	auto topology = engine.Optimize(root, FrameworkRequest(true), environment);
	REQUIRE_FALSE(topology.best->context == memory_policy.best->context);
	con.Rollback();
}

TEST_CASE("CBO optional frontier comparisons consume query work", "[cbo][cbo_search_engine]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	for (idx_t i = 0; i < 20; i++) {
		auto candidate = FrameworkLeaf(memo.GetRepresentativeExpressionId(root), i + 1, double(i + 1));
		candidate.cost.fixed_memory_bytes = double(100 - i);
		provider.candidates.push_back(std::move(candidate));
	}
	provider.seeds = {1};
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(engine.GetFrontierComparisonCount() > 0);
	REQUIRE(budget.GetConsumedWork(SearchWork::GENERATE) >= engine.GetFrontierComparisonCount());
	con.Rollback();
}
