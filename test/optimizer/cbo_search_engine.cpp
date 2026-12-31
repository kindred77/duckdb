#include "cbo_test_helpers.hpp"
#include "cbo_request_fixture.hpp"
#include "duckdb/optimizer/cbo/operators/physical_blocking.hpp"
#include "cbo_test_operator.hpp"
#include "cbo_plan_fixture.hpp"
#include "cbo_cost_graph.hpp"
#include "duckdb/optimizer/cbo/search/memo_search.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "duckdb/optimizer/cbo/engine/physical_search_session.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/binder.hpp"
#include "catch.hpp"
#include "test_helpers.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/optimizer/cbo/engine/search_engine.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_helper.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"

#include <algorithm>
#include <chrono>
#include <thread>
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
	result.physical_operator = PhysicalOperatorId(id);
	result.op = make_shared_ptr<TestPhysicalOperator>(result.physical_operator);
	result.expression = expression;
	// Explicit framework feasibility only; native executable recipes are registered in S4.
	result.executable = true;
	result.cost.extra_cpu_work = work;
	result.properties = cbo::MakeFixtureProperties(
	    [ordered](const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
		    DerivedProperties properties;
		    static_cast<PlanProperties &>(properties) = FrameworkRequest(ordered);
		    return properties;
	    });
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
	bool multiple_seed_alternatives = false;
	std::function<void()> on_enumerate;
	std::function<void()> on_templates;

	idx_t GetVersion() const override {
		return version;
	}
	void SetLevel(idx_t id, OptimizationLevel priority) {
		for (auto &candidate : candidates) {
			if (candidate.physical_operator.index == id) {
				candidate.op = make_shared_ptr<TestPhysicalOperator>(candidate.physical_operator, priority);
			}
		}
	}

	vector<SearchCandidate> GetSeedCandidates(GroupId group, const RequiredProperties &required,
	                                          const SearchEnvironment &environment, SearchBudget &budget,
	                                          optional_ptr<const cbo::PhysicalBinding> previous = nullptr) override {
		const auto &topology = multiple_seed_alternatives ? environment.topology : LocalTopology();
		vector<SearchCandidate> result;
		for (auto id : seeds) {
			for (auto &candidate : candidates) {
				if (candidate.implementation.index == id &&
				    memo.ResolveGroup(memo.GetExpressionGroup(candidate.expression)) == group &&
				    (candidate.pricing || (candidate.properties &&
				                           candidate.properties->Derive(required, {}).Satisfies(required, topology)))) {
					result.push_back(candidate);
					if (!multiple_seed_alternatives) {
						return result;
					}
				}
			}
		}
		return result;
	}
	bool AppendImplementationTemplates(GroupExpressionId expression, SearchBudget &budget,
	                                   ImplementationTemplateCursor &cursor) override {
		if (on_templates) {
			on_templates();
		}
		auto emitted = cursor.expressions.size();
		for (auto &candidate : candidates) {
			if (candidate.expression != expression || candidate.enforcer) {
				continue;
			}
			if (emitted) {
				--emitted;
				continue;
			}
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			PhysicalExpressionDescriptor physical;
			physical.origin = expression;
			physical.implementation = candidate.physical_operator;
			physical.op = candidate.op;
			physical.implementation_version = version;
			cursor.expressions.push_back({std::move(physical), candidate.children});
		}
		return true;
	}
	SearchCandidateBatch PrepareCandidate(GroupExpressionId physical, const RequiredProperties &required,
	                                      const SearchEnvironment &, SearchBudget &budget,
	                                      optional_ptr<RequestCursor> cursor = nullptr) override {
		enumerations++;
		if (on_enumerate) {
			on_enumerate();
		}
		SearchCandidateBatch result;
		auto &descriptor = memo.GetPhysicalExpression(physical);
		for (auto candidate : candidates) {
			if (candidate.enforcer != descriptor.enforcer || candidate.expression != descriptor.origin ||
			    candidate.physical_operator != descriptor.implementation) {
				continue;
			}
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				result.complete = false;
				break;
			}
			candidate.physical_expression = physical;
			result.candidates.push_back(std::move(candidate));
		}
		return result;
	}
	SearchCandidateBatch GetEnforcers(const CostContext &selected, SearchBudget &budget,
	                                  optional_ptr<RequestCursor> cursor = nullptr) override {
		auto group = selected.key->group;
		auto &required = selected.key->required;
		SearchCandidateBatch result;
		for (auto &candidate : candidates) {
			if (!candidate.enforcer || required.order.keys.empty() ||
			    memo.ResolveGroup(memo.GetExpressionGroup(candidate.expression)) != group) {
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
	result.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
	return result;
}
} // namespace

TEST_CASE("CBO provider quotes change the winner with and without pruning", "[cbo][cbo_local_cost]") {
	class Quote final : public cbo::LocalCostModel {
	public:
		explicit Quote(double price_p) : price(price_p) {
		}
		cbo::LocalCost Estimate(const cbo::LocalCostInput &) const override {
			return {price};
		}
		const double price;
	};
	class Source final : public cbo::TypedPhysicalOperator<Source> {
	public:
		explicit Source(double price) : TypedPhysicalOperator(PhysicalOperatorId(2)), quote(price) {
		}
		optional_ptr<const cbo::LocalCostModel> CostModel() const override {
			return quote;
		}
		hash_t HashParameters() const override {
			return Hash(quote.price);
		}
		bool Equals(const Source &other) const {
			return quote.price == other.quote.price;
		}
		const Quote quote;
	};
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	for (auto pruning : {false, true}) {
		for (auto price : {1.0, 7.0}) {
			Memo memo;
			auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
			auto expression = memo.GetRepresentativeExpressionId(root);
			SearchBudget budget(*con.context, 10000);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			FrameworkProvider provider(memo);
			auto custom = FrameworkLeaf(expression, 2, 0);
			custom.op = make_shared_ptr<Source>(price);
			custom.cost.operation = CostOperation::PROVIDER;
			provider.candidates = {FrameworkLeaf(expression, 1, 4), custom};
			provider.seeds = {2};
			SearchEngine engine(memo, statistics, budget, provider, pruning);
			auto seed = engine.CreateIncumbent(root, FrameworkRequest());
			REQUIRE(seed);
			REQUIRE(seed->cost.total == price);
			auto result = engine.Optimize(root, FrameworkRequest());
			REQUIRE(result.outcome == SearchOutcome::COMPLETED);
			REQUIRE(result.best);
			REQUIRE(result.best->implementation == ImplementationId(price < 4 ? 2 : 1));
			REQUIRE(result.best->cost.total == MinValue(price, 4.0));
		}
	}
	con.Rollback();
}

TEST_CASE("CBO prepared operators must match the interned definition structurally", "[cbo][cbo_physical_memo]") {
	class Parameter final : public cbo::TypedPhysicalOperator<Parameter> {
	public:
		explicit Parameter(idx_t value) : TypedPhysicalOperator(PhysicalOperatorId(2)), value(value) {
		}
		hash_t HashParameters() const override {
			return 1;
		}
		bool Equals(const Parameter &other) const {
			return value == other.value;
		}
		const idx_t value;
	};
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	for (auto change : {false, true}) {
		Memo memo;
		auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
		auto expression = memo.GetRepresentativeExpressionId(root);
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		provider.candidates = {FrameworkLeaf(expression, 1, 4), FrameworkLeaf(expression, 2, 1)};
		provider.candidates[1].op = make_shared_ptr<Parameter>(7);
		provider.seeds = {1};
		provider.on_enumerate = [&]() {
			provider.candidates[1].op = make_shared_ptr<Parameter>(change ? 8 : 7);
		};
		SearchEngine engine(memo, statistics, budget, provider);
		if (change) {
			REQUIRE_THROWS_WITH(engine.Optimize(root, FrameworkRequest()),
			                    Catch::Contains("differs from its implementation template"));
		} else {
			auto result = engine.Optimize(root, FrameworkRequest());
			REQUIRE(result.best);
			CHECK(result.best->implementation == ImplementationId(2));
		}
	}
	con.Rollback();
}

TEST_CASE("CBO validates fixed contexts before accepting either seed or optional plans",
          "[cbo][cbo_physical_context]") {
	class Guarded final : public cbo::TypedPhysicalOperator<Guarded> {
	public:
		Guarded() : TypedPhysicalOperator(PhysicalOperatorId(1)) {
		}
		hash_t HashParameters() const override {
			return 0;
		}
		bool Equals(const Guarded &) const {
			return true;
		}
		bool ValidContext(const CostContext &ctx) const override {
			return ctx.statistics && ctx.baseline_statistics && ctx.properties.columns.size() == 1 &&
			       ctx.key->environment.correlation == 17;
		}
		bool AllowsEnforcement(const RequiredProperties &, const DerivedProperties &) const override {
			return false;
		}
	};
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	for (auto valid : {false, true}) {
		Memo memo;
		auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
		auto expression = memo.GetRepresentativeExpressionId(root);
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		auto guarded = FrameworkLeaf(expression, 1, 1);
		guarded.op = make_shared_ptr<Guarded>();
		provider.candidates = {guarded, FrameworkLeaf(expression, 2, 3)};
		provider.seeds = {1};
		SearchEnvironment environment;
		environment.correlation = valid ? 17 : 18;
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, FrameworkRequest(), environment);
		REQUIRE(result.best);
		CHECK(result.best->implementation == ImplementationId(valid ? 1 : 2));
		CHECK(guarded.op->Enforce(FrameworkRequest(true), result.best->properties, environment.topology) ==
		      cbo::Enforcement::PROHIBITED);
	}
	con.Rollback();
}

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
	parent.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(true); });
	provider.candidates.push_back(parent);
	provider.seeds = {1, 2, 4};
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best->cost.total == 7);
	REQUIRE(result.best->children.size() == 1);
	REQUIRE(result.best->children[0]->implementation == ImplementationId(2));
	REQUIRE(result.best->children[0]->key->required.order.keys.size() == 1);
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
	REQUIRE(initial.best->key == engine.GetOptimizationContext(initial.best->context).key);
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
	REQUIRE(initial.best->key != updated.best->key);
	REQUIRE(initial.best->key->required == FrameworkRequest());
	REQUIRE_FALSE(updated.best->key->implementations == initial.best->key->implementations);
	auto alias = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(2)));
	memo.MergeGroups(root, alias);
	auto merged = engine.Optimize(alias, FrameworkRequest());
	REQUIRE(merged.best->key->group == memo.ResolveGroup(root));
	REQUIRE_FALSE(merged.best->key->statistics == updated.best->key->statistics);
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

TEST_CASE("CBO pruning matches hand-enumerated framework costs and deterministic ties",
          "[cbo][cbo_search_engine][cbo_pruning_prices]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	idx_t unpruned_comparisons = 0;
	const vector<double> expected {0, 2, 2, 20, 9};
	vector<pair<idx_t, double>> unpruned;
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
		const auto &context = engine.GetOptimizationContext(result.best->context);
		vector<pair<idx_t, double>> prices;
		idx_t skipped = 0;
		for (const auto &record : context.cost_contexts) {
			const auto id = record->implementation.index;
			REQUIRE(record->children.empty());
			const auto full = NativeCostModel().Estimate(record->input, context.key->environment.resources, {});
			REQUIRE(full.feasible);
			REQUIRE(full.total == expected.at(id));
			prices.emplace_back(id, full.total);
			if (!record->pruned) {
				CHECK(record->cost.total == full.total);
				continue;
			}
			skipped++;
			const auto lower = NativeCostModel().GetLowerBound(record->input, context.key->environment.resources);
			CHECK(record->cost.total == lower.total);
			CHECK(lower.total <= full.total);
			CHECK(lower.peak_memory_bytes <= full.peak_memory_bytes);
			CheckPruningWitness(context, *record, full);
		}
		CHECK(skipped == engine.GetPrunedCandidateCount());
		if (pruning) {
			REQUIRE(skipped > 0);
			CHECK(prices == unpruned);
			REQUIRE(engine.GetFrontierComparisonCount() <= unpruned_comparisons);
		} else {
			REQUIRE(skipped == 0);
			unpruned = prices;
			unpruned_comparisons = engine.GetFrontierComparisonCount();
		}
	}
	con.Rollback();
}

TEST_CASE("CBO scalar identity preserves distinct child requests and their complete prices",
          "[cbo][cbo_search_engine][cbo_scalar_identity]") {
	const auto prune = GENERATE(false, true);
	const auto slice = GENERATE(idx_t(7), idx_t(10000));
	CAPTURE(prune, slice);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	MemoProfile profile;
	Memo memo(1000, 100000, &profile);
	auto project = []() {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
		auto plan = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
		plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		return plan;
	};
	auto root = memo.InsertLogicalPlan(project());
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	auto alias = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(2)));
	memo.MergeGroups(child, alias);
	REQUIRE(profile.counters[static_cast<idx_t>(MemoProfileKind::SCALAR_HASH_REUSE)].calls > 0);
	REQUIRE(memo.InsertLogicalPlan(project()) == root);
	auto leaf = memo.GetRepresentativeExpressionId(child);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(leaf, 1, 2), FrameworkLeaf(leaf, 2, 6, true)};
	idx_t derivations = 0;
	for (bool ordered : {false, true}) {
		auto parent = FrameworkLeaf(expression, ordered ? 4 : 3, ordered ? 1 : 4);
		parent.children = {child};
		parent.properties = cbo::MakeFixtureProperties(
		    [&, derive = parent.properties](const RequiredProperties &request,
		                                    const vector<reference<const DerivedProperties>> &inputs) {
			    derivations++;
			    return derive->Derive(request, inputs);
		    });
		parent.cost.operation = CostOperation::PROJECTION;
		parent.cost.inputs = {CostRelation()};
		parent.inputs = cbo::MakeFixtureInputs(
		    [ordered](idx_t, const OptimizationContextKey &, const vector<shared_ptr<const CostContext>> &) {
			    return FrameworkRequest(ordered);
		    });
		provider.candidates.push_back(std::move(parent));
	}
	provider.seeds = {1, 2, 3, 4};
	SearchEngine engine(memo, statistics, budget, provider, prune);
	SearchResult result;
	for (idx_t attempt = 0; attempt < 256; attempt++) {
		auto before = budget.GetConsumedWork();
		result = engine.OptimizeStages(root, FrameworkRequest(), {{SearchStageId(0), nullopt, slice}});
		REQUIRE(budget.GetConsumedWork() - before <= slice);
		if (result.outcome == SearchOutcome::COMPLETED) {
			break;
		}
		REQUIRE(result.outcome ==
		        (result.best ? SearchOutcome::STAGE_LIMIT_WITH_PLAN : SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN));
	}
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	// Unordered costs 4 + min(2, 6), ordered costs 1 + 6.
	CHECK(result.best->cost.total == 6);
	CHECK(result.best->implementation == ImplementationId(3));
	CHECK(result.best->children.at(0)->implementation == ImplementationId(1));
	const auto &context = engine.GetOptimizationContext(result.best->context);
	set<idx_t> implementations;
	set<pair<idx_t, idx_t>> pairs;
	for (auto &record : context.cost_contexts) {
		const auto id = record->implementation.index;
		implementations.insert(id);
		if (record->pruned) {
			REQUIRE(prune);
			CHECK(record->cost.total >= result.best->cost.total);
			continue;
		}
		const auto input = record->children.at(0)->implementation.index;
		pairs.emplace(id, input);
		CHECK(record->cost.total == (id == 3 ? 4 : 1) + (input == 1 ? 2 : 6));
	}
	CHECK(implementations == set<idx_t>({3, 4}));
	const set<pair<idx_t, idx_t>> legal {{3, 1}, {3, 2}, {4, 2}};
	CHECK(std::includes(legal.begin(), legal.end(), pairs.begin(), pairs.end()));
	if (!prune) {
		CHECK(pairs == legal);
	}
	REQUIRE(derivations > 0);
	auto ordered = engine.Optimize(child, FrameworkRequest(true));
	REQUIRE(ordered.best);
	CHECK(ordered.best->cost.total == 6);
	CHECK(ordered.best->implementation == ImplementationId(2));
	auto calls = provider.enumerations;
	auto derived = derivations;
	CHECK(engine.Optimize(root, FrameworkRequest()).best == result.best);
	CHECK(provider.enumerations == calls);
	CHECK(derivations == derived);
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
	parent.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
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

TEST_CASE("CBO frontier retains an evictable child with a larger peak", "[cbo][cbo_spill_frontier]") {
	for (auto pruning : {false, true}) {
		for (auto reverse : {false, true}) {
			DuckDB db(nullptr);
			Connection con(db);
			con.BeginTransaction();
			vector<unique_ptr<Expression>> middle_expressions;
			middle_expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
			auto middle = make_uniq<LogicalProjection>(TableIndex(1), std::move(middle_expressions));
			middle->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
			vector<unique_ptr<Expression>> root_expressions;
			root_expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
			auto plan = make_uniq<LogicalProjection>(TableIndex(2), std::move(root_expressions));
			plan->children.push_back(std::move(middle));
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(plan));
			auto root_expression = memo.GetRepresentativeExpressionId(root);
			auto middle_group = memo.GetChildGroups(root_expression)[0];
			auto middle_expression = memo.GetRepresentativeExpressionId(middle_group);
			auto leaf_group = memo.GetChildGroups(middle_expression)[0];
			SearchBudget budget(*con.context, 100000);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			FrameworkProvider provider(memo);
			auto leaf = FrameworkLeaf(memo.GetRepresentativeExpressionId(leaf_group), 1, 0);
			auto pinned = FrameworkLeaf(middle_expression, 2, 0);
			pinned.children = {leaf_group};
			pinned.cost.operation = CostOperation::SORT;
			CostRelation rows;
			rows.global_rows = rows.local_rows = 10;
			rows.width_bytes = 8;
			pinned.cost.output = rows;
			pinned.cost.inputs = {rows};
			pinned.cost.can_spill = true;
			pinned.inputs = cbo::MakeFixtureInputs(
			    [](idx_t, const OptimizationContextKey &, const vector<shared_ptr<const CostContext>> &) {
				    return FrameworkRequest();
			    });
			auto evictable = pinned;
			evictable.implementation = ImplementationId(3);
			evictable.physical_operator = PhysicalOperatorId(3);
			evictable.op = make_shared_ptr<TestPhysicalOperator>(evictable.physical_operator);
			evictable.cost.extra_cpu_work = 1;
			evictable.cost.fixed_memory_bytes = 20;
			evictable.cost.can_spill_while_scanning = true;
			auto parent = FrameworkLeaf(root_expression, 4, 0);
			parent.children = {middle_group};
			parent.cost.operation = CostOperation::PROJECTION;
			parent.cost.inputs = {rows};
			parent.cost.fixed_memory_bytes = 30;
			parent.inputs = pinned.inputs;
			provider.candidates = {leaf, pinned, evictable, parent};
			if (reverse) {
				std::reverse(provider.candidates.begin(), provider.candidates.end());
			}
			provider.seeds = {1, 2, 4};
			SearchEnvironment environment;
			environment.resources.memory_limit_bytes = 100;
			SearchEngine engine(memo, statistics, budget, provider, pruning);
			auto result = engine.Optimize(root, FrameworkRequest(), environment);
			REQUIRE(result.outcome == SearchOutcome::COMPLETED);
			REQUIRE(result.best);
			REQUIRE(result.best->children[0]->implementation == ImplementationId(3));
			REQUIRE(result.best->cost.peak_memory_bytes == 100);
			REQUIRE(result.best->cost.reclaimable_memory_bytes == 50);
			con.Rollback();
		}
	}
}

TEST_CASE("CBO frontier preserves allocations needed above a pinned source", "[cbo][cbo_spill_frontier]") {
	for (auto pruning : {false, true}) {
		DuckDB db(nullptr);
		Connection con(db);
		con.BeginTransaction();
		unique_ptr<LogicalOperator> plan = make_uniq<LogicalDummyScan>(TableIndex(0));
		for (idx_t table = 1; table <= 3; table++) {
			vector<unique_ptr<Expression>> expressions;
			expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
			auto node = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
			node->children.push_back(std::move(plan));
			plan = std::move(node);
		}
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(plan));
		auto root_expression = memo.GetRepresentativeExpressionId(root);
		auto middle_group = memo.GetChildGroups(root_expression)[0];
		auto middle_expression = memo.GetRepresentativeExpressionId(middle_group);
		auto child_group = memo.GetChildGroups(middle_expression)[0];
		auto child_expression = memo.GetRepresentativeExpressionId(child_group);
		auto leaf_group = memo.GetChildGroups(child_expression)[0];
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		auto leaf = FrameworkLeaf(memo.GetRepresentativeExpressionId(leaf_group), 1, 0);
		auto small = FrameworkLeaf(child_expression, 2, 0);
		CostRelation rows;
		rows.global_rows = rows.local_rows = 10;
		rows.width_bytes = 6;
		small.children = {leaf_group};
		small.cost.operation = CostOperation::SORT;
		small.cost.output = rows;
		small.cost.inputs = {rows};
		small.cost.fixed_memory_bytes = 20;
		small.cost.can_spill = small.cost.can_spill_while_scanning = true;
		small.inputs =
		    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
		                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
		auto large = small;
		large.implementation = ImplementationId(3);
		large.physical_operator = PhysicalOperatorId(3);
		large.op = make_shared_ptr<TestPhysicalOperator>(large.physical_operator);
		large.cost.fixed_memory_bytes = 30;
		large.cost.inputs[0].width_bytes = 7;
		large.cost.extra_cpu_work = 100;
		auto middle = small;
		middle.implementation = ImplementationId(4);
		middle.physical_operator = PhysicalOperatorId(4);
		middle.op = make_shared_ptr<TestPhysicalOperator>(middle.physical_operator);
		middle.expression = middle_expression;
		middle.children = {child_group};
		middle.cost.can_spill_while_scanning = false;
		auto parent = FrameworkLeaf(root_expression, 5, 0);
		parent.cost.operation = CostOperation::PROJECTION;
		parent.children = {middle_group};
		parent.cost.inputs = {rows};
		parent.cost.fixed_memory_bytes = 65;
		parent.inputs = small.inputs;
		provider.candidates = {leaf, small, large, middle, parent};
		provider.seeds = {1, 2, 4, 5};
		SearchEnvironment environment;
		environment.resources.memory_limit_bytes = 140;
		NativeCostModel model;
		auto small_cost = model.Estimate(small.cost, environment.resources, {CostEstimate()});
		auto large_cost = model.Estimate(large.cost, environment.resources, {CostEstimate()});
		REQUIRE(small_cost.peak_memory_bytes == 80);
		REQUIRE(large_cost.peak_memory_bytes == 100);
		REQUIRE(small_cost.peak_memory_bytes - small_cost.reclaimable_memory_bytes == 20);
		REQUIRE(large_cost.peak_memory_bytes - large_cost.reclaimable_memory_bytes == 30);
		auto small_middle = model.Estimate(middle.cost, environment.resources, {small_cost});
		auto large_middle = model.Estimate(middle.cost, environment.resources, {large_cost});
		REQUIRE_FALSE(model.Estimate(parent.cost, environment.resources, {small_middle}).feasible);
		REQUIRE(model.Estimate(parent.cost, environment.resources, {large_middle}).feasible);
		SearchEngine engine(memo, statistics, budget, provider, pruning);
		auto result = engine.Optimize(root, FrameworkRequest(), environment);
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		REQUIRE(result.best->children[0]->children[0]->implementation == ImplementationId(3));
		con.Rollback();
	}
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
	parent.inputs = cbo::MakeFixtureInputs(
	    [](idx_t child, const OptimizationContextKey &, const vector<shared_ptr<const CostContext>> &children) {
		    return FrameworkRequest(child == 1 && children[0]->properties.order.keys.empty());
	    });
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
			parent.inputs = cbo::MakeFixtureInputs(
			    [](idx_t, const OptimizationContextKey &, const vector<shared_ptr<const CostContext>> &) {
				    return FrameworkRequest();
			    });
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
		parent.inputs =
		    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
		                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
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
	parent.inputs = cbo::MakeFixtureInputs(
	    [](idx_t, const OptimizationContextKey &, const vector<shared_ptr<const CostContext>> &) {
		    ChildOptimizationRequest request(FrameworkRequest());
		    SearchEnvironment environment;
		    environment.correlation = 17;
		    environment.executions = 3;
		    request.environment = environment;
		    return request;
	    });
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(child), 1, 2), parent};
	provider.seeds = {1, 2};
	SearchEnvironment environment;
	environment.executions = 2;
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, FrameworkRequest(), environment);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best->cost.total == 8);
	REQUIRE(result.best->cost.executions == 2);
	REQUIRE(result.best->children[0]->key->environment.correlation == 17);
	REQUIRE(result.best->children[0]->key->environment.executions == 3);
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

TEST_CASE("CBO context search normalizes aliased output slots before matching order",
          "[cbo][cbo_search_engine][cbo_request_slot_set]") {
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
		candidate.properties = cbo::MakeFixtureProperties(
		    [slot](const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
			    DerivedProperties properties;
			    properties.columns = {{0, LogicalType::INTEGER}, {1, LogicalType::INTEGER}};
			    properties.order.keys = {{slot, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
			    properties.order.scope = PropertyScope::GLOBAL;
			    return properties;
		    });
		provider.candidates.push_back(std::move(candidate));
	}
	provider.seeds = {1, 2};
	SearchEngine engine(memo, statistics, budget, provider);
	auto request = FrameworkRequest(true);
	request.columns.push_back({1, LogicalType::INTEGER});
	auto result = engine.Optimize(alias, request);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best->implementation == ImplementationId(2));
	REQUIRE(result.best->key->required.order.keys[0].slot == 1);
	const auto contexts = engine.GetContextCount();
	const auto enumerations = provider.enumerations;
	request.order.keys[0].slot = 1;
	auto canonical = engine.Optimize(root, request);
	REQUIRE(canonical.outcome == SearchOutcome::COMPLETED);
	CHECK(canonical.best == result.best);
	CHECK(engine.GetContextCount() == contexts);
	CHECK(provider.enumerations == enumerations);

	std::swap(request.columns[0], request.columns[1]);
	CHECK(engine.Optimize(root, request).best == result.best);
	request.order.keys[0].slot = 0;
	auto different = engine.Optimize(root, request);
	REQUIRE(different.outcome == SearchOutcome::COMPLETED);
	CHECK(different.best->implementation == ImplementationId(1));
	CHECK_FALSE(different.best->context == result.best->context);
	request.columns.pop_back();
	auto subset = engine.Optimize(root, request);
	REQUIRE(subset.outcome == SearchOutcome::COMPLETED);
	CHECK_FALSE(subset.best->context == different.best->context);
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
	candidate.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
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
	parent.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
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
	REQUIRE(result.best->children[0]->key->required.order.keys.empty());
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

TEST_CASE("CBO compares a tied alternative to the current winner only once",
          "[cbo][cbo_search_engine][cbo_frontier_tie]") {
	const auto pruning = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto run = [&](bool ordered) {
		Memo memo;
		auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
		auto source = memo.GetRepresentativeExpressionId(root);
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		provider.candidates = {FrameworkLeaf(source, 1, 1), FrameworkLeaf(source, 2, 1, ordered)};
		provider.SetLevel(1, OptimizationLevel::HIGH);
		provider.SetLevel(2, OptimizationLevel::LOW);
		SearchEngine engine(memo, statistics, budget, provider, pruning);
		auto result = engine.Optimize(root, FrameworkRequest());
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		CHECK(result.best->implementation == ImplementationId(1));
		auto &context = engine.GetOptimizationContext(result.best->context);
		CHECK(context.cost_contexts.size() == 2);
		CHECK(context.frontier.size() == (ordered ? 2 : 1));
		return budget.GetConsumedWork(SearchWork::GENERATE) - engine.GetFrontierComparisonCount();
	};
	// Apart from peer lookup, eliminating the loser needs no second tie-break.
	const auto distinct = run(true);
	CHECK(run(false) <= distinct);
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
	constexpr idx_t alternatives = 20;
	for (idx_t i = 0; i < alternatives; i++) {
		auto candidate = FrameworkLeaf(memo.GetRepresentativeExpressionId(root), i + 1, double(i + 1));
		candidate.cost.fixed_memory_bytes = double(100 - i);
		provider.candidates.push_back(std::move(candidate));
	}
	provider.seeds = {1};
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	CHECK(engine.GetOptimizationContext(result.best->context).frontier.size() == alternatives);
	// Include the seed. Each new price needs at most one visit per prior entry.
	CHECK(engine.GetFrontierComparisonCount() <= alternatives * (alternatives + 1) / 2);
	REQUIRE(engine.GetFrontierComparisonCount() > 0);
	REQUIRE(budget.GetConsumedWork(SearchWork::GENERATE) >= engine.GetFrontierComparisonCount());
	con.Rollback();
}

TEST_CASE("CBO finalized implementations replace provisional cost and resource bounds", "[cbo][cbo_window_finalize]") {
	const auto pruning = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto dynamic = FrameworkLeaf(expression, 2, 1000);
	dynamic.cost.fixed_memory_bytes = 1000000;
	dynamic.pricing = cbo::MakeFixturePrice([](const CostContext &cost_context, SearchBudget &, bool) {
		const auto &children = cost_context.children;
		REQUIRE(children.empty());
		FinalizedCandidate result;
		result.implementation = ImplementationId(20);
		static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
		result.cost.extra_cpu_work = 2;
		result.cost.fixed_memory_bytes = 4;
		return optional<FinalizedCandidate>(std::move(result));
	});
	provider.candidates = {FrameworkLeaf(expression, 1, 50), dynamic};
	provider.seeds = {1};
	SearchEnvironment environment;
	environment.executions = 3;
	environment.resources.memory_limit_bytes = 16;
	SearchEngine engine(memo, statistics, budget, provider, pruning);
	auto result = engine.Optimize(root, FrameworkRequest(), environment);
	REQUIRE(result.best);
	REQUIRE(result.best->implementation == ImplementationId(20));
	REQUIRE(result.best->cost.total == 6);
	REQUIRE(result.best->cost.peak_memory_bytes == 4);
	con.Rollback();
}

TEST_CASE("CBO finalization freezes each actual child choice including zero budget", "[cbo][cbo_window_finalize]") {
	const auto limit = GENERATE(idx_t(0), idx_t(10000));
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
	auto child_expression = memo.GetRepresentativeExpressionId(child);
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto parent = FrameworkLeaf(expression, 4, 999);
	parent.children = {child};
	parent.cost.operation = CostOperation::PROJECTION;
	parent.cost.inputs = {CostRelation()};
	parent.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
	parent.pricing = cbo::MakeFixturePrice([](const CostContext &cost_context, SearchBudget &, bool) {
		const auto &children = cost_context.children;
		REQUIRE(children.size() == 1);
		const bool ordered = !children[0]->properties.order.keys.empty();
		FinalizedCandidate result;
		result.implementation = ImplementationId(ordered ? 41 : 40);
		static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
		result.cost.operation = CostOperation::PROJECTION;
		result.cost.inputs = {CostRelation()};
		result.cost.extra_cpu_work = ordered ? 1 : 100;
		return optional<FinalizedCandidate>(std::move(result));
	});
	provider.candidates = {FrameworkLeaf(child_expression, 1, 2), FrameworkLeaf(child_expression, 2, 6, true), parent};
	provider.seeds = {1, 2, 4};
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.best);
	REQUIRE(result.best->implementation == ImplementationId(limit ? 41 : 40));
	REQUIRE(result.best->cost.total == (limit ? 7 : 102));
	REQUIRE(result.best->cost.child_cost == (limit ? 6 : 2));
	const auto &selected = result.best->children[0];
	REQUIRE(selected->implementation == ImplementationId(limit ? 2 : 1));
	if (limit) {
		const auto &child_context = engine.GetOptimizationContext(selected->context);
		REQUIRE(child_context.best);
		CHECK(child_context.best != selected);
		CHECK(child_context.best->implementation == ImplementationId(1));
	}
	if (!limit) {
		REQUIRE(budget.GetConsumedWork() == 0);
	}
	con.Rollback();
}

TEST_CASE("CBO rejects absent invalid or stale finalization results", "[cbo][cbo_window_finalize]") {
	const auto mode = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3));
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto candidate = FrameworkLeaf(expression, 1, 5);
	candidate.pricing = cbo::MakeFixturePrice([&](const CostContext &cost_context, SearchBudget &, bool) {
		if (!mode) {
			return optional<FinalizedCandidate>();
		}
		FinalizedCandidate result;
		static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
		if (mode != 1) {
			result.implementation = ImplementationId(20);
		}
		if (mode == 2) {
			provider.version++;
		}
		if (mode == 3) {
			result.properties.columns[0].type = LogicalType::VARCHAR;
		}
		return optional<FinalizedCandidate>(std::move(result));
	});
	provider.candidates = {candidate};
	provider.seeds = {1};
	SearchEngine engine(memo, statistics, budget, provider);
	if (!mode) {
		REQUIRE_FALSE(engine.Optimize(root, FrameworkRequest()).best);
	} else if (mode == 1) {
		REQUIRE_THROWS_WITH(engine.Optimize(root, FrameworkRequest()), Catch::Contains("finalized implementation"));
	} else if (mode == 2) {
		REQUIRE_THROWS_WITH(engine.Optimize(root, FrameworkRequest()), Catch::Contains("Inputs changed"));
	} else {
		REQUIRE_THROWS_WITH(engine.Optimize(root, FrameworkRequest()), Catch::Contains("schema"));
	}
	con.Rollback();
}

TEST_CASE("CBO finalizer-only seeds do not inspect unused provisional metadata", "[cbo][cbo_window_finalize]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto candidate = FrameworkLeaf(expression, 1, 999);
	candidate.properties = {};
	candidate.cost.inputs = {CostRelation()};
	candidate.cost.executions = std::numeric_limits<double>::quiet_NaN();
	candidate.pricing = cbo::MakeFixturePrice([](const CostContext &cost_context, SearchBudget &, bool mandatory) {
		const auto &children = cost_context.children;
		REQUIRE(mandatory);
		REQUIRE(children.empty());
		FinalizedCandidate result;
		result.implementation = ImplementationId(20);
		static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
		result.cost.extra_cpu_work = 3;
		return optional<FinalizedCandidate>(std::move(result));
	});
	provider.candidates = {candidate};
	provider.seeds = {1};
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.best);
	REQUIRE(result.best->implementation == ImplementationId(20));
	REQUIRE(result.best->cost.total == 3);
	REQUIRE(budget.GetConsumedWork() == 0);
	con.Rollback();
}

TEST_CASE("CBO retains different child batch sizes when a vector projection reverses their ranking",
          "[cbo][cbo_search_engine][cbo_batch_frontier]") {
	const bool prune = GENERATE(false, true);
	const bool reverse = GENERATE(false, true);
	CAPTURE(prune, reverse);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto projection = make_uniq<LogicalProjection>(TableIndex(1), vector<unique_ptr<Expression>> {});
	projection->expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
	projection->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(projection));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto group = memo.GetChildGroups(expression)[0];
	auto child = memo.GetRepresentativeExpressionId(group);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto small = FrameworkLeaf(child, 1, 0);
	auto large = FrameworkLeaf(child, 2, 1);
	const auto rows = double(2 * STANDARD_VECTOR_SIZE);
	small.cost.output = {rows, rows, 0};
	small.cost.output.batch_rows = STANDARD_VECTOR_SIZE / 4;
	large.cost.output = {rows, rows, 0};
	auto parent = FrameworkLeaf(expression, 3, 0);
	parent.children = {group};
	parent.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
	parent.pricing = cbo::MakeFixturePrice([](const CostContext &owner, SearchBudget &, bool) {
		FinalizedCandidate result;
		result.implementation = ImplementationId(3);
		static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
		result.cost.operation = CostOperation::VECTOR_PROJECTION;
		result.cost.inputs = {owner.children[0]->input.output};
		return optional<FinalizedCandidate>(std::move(result));
	});
	provider.candidates = {small, large, parent};
	if (reverse) {
		std::reverse(provider.candidates.begin(), provider.candidates.end());
	}
	provider.seeds = {1, 3};
	SearchEngine engine(memo, statistics, budget, provider, prune);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	const auto &winner = *result.best->children.at(0);
	const auto &context = engine.GetOptimizationContext(winner.context);
	CHECK(context.frontier.size() == 2);
	CHECK(context.best->implementation == ImplementationId(1));
	CHECK(winner.implementation == ImplementationId(2));
	CHECK(result.best->cost.total == rows + 3);
	con.Rollback();
}

TEST_CASE("CBO preserves equal batch producers with different pipeline boundaries", "[cbo][cbo_batch_frontier]") {
	const bool prune = GENERATE(false, true);
	const bool reverse = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto ref = make_uniq<LogicalCTERef>(TableIndex(1), TableIndex(77), vector<LogicalType> {LogicalType::INTEGER},
	                                    vector<Identifier> {"k"});
	auto root = memo.InsertLogicalPlan(
	    make_uniq<LogicalMaterializedCTE>("ct", TableIndex(77), 1, make_uniq<LogicalDummyScan>(TableIndex(0)),
	                                      std::move(ref), CTEMaterialize::CTE_MATERIALIZE_ALWAYS));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto groups = memo.GetChildGroups(expression);
	auto producer = memo.GetRepresentativeExpressionId(groups[0]);
	auto consumer = memo.GetRepresentativeExpressionId(groups[1]);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto full = FrameworkLeaf(producer, 1, 0);
	full.cost.output = {1024, 1024, 8};
	full.cost.output.batch_rows = 512;
	auto split = FrameworkLeaf(producer, 2, 1);
	split.cost.output = full.cost.output;
	const auto shape = GENERATE(0, 1, 2, 3, 4);
	const auto later = shape == 1;
	const auto sliced = shape == 2;
	auto layout = make_shared_ptr<CostPipelineLayout>();
	if (shape == 3) {
		auto alternative = make_shared_ptr<CostPipelineLayout>();
		alternative->Append(512, 512);
		alternative->Append(512, 512, 0, true);
		full.cost.output.pipelines = std::move(alternative);
	}
	if (later) {
		auto alternative = make_shared_ptr<CostPipelineLayout>();
		alternative->Append(256, 512);
		alternative->Append(768, 512);
		full.cost.output.pipelines = std::move(alternative);
		layout->Append(256, 512);
	}
	if (sliced) {
		const auto window = 512 * PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS;
		full.cost.output.local_rows = full.cost.output.global_rows = window;
		split.cost.output = full.cost.output;
		auto alternative = make_shared_ptr<CostPipelineLayout>();
		alternative->Append(window, 512);
		full.cost.output.pipelines = std::move(alternative);
		layout->Append(window, 512, 256);
	} else {
		layout->Append(later ? 256 : 512, 512);
		layout->Append(512, 512);
	}
	if (shape == 4) {
		split.cost.output.uncached_pipelines = std::move(layout);
	} else {
		split.cost.output.pipelines = std::move(layout);
	}
	auto parent = FrameworkLeaf(expression, 4, 0);
	parent.children = groups;
	parent.cost.operation = CostOperation::CTE;
	parent.cost.inputs.resize(2);
	parent.cost.cte_delivery.buffered = 1;
	parent.cost.consumed_rows = later ? 257 : 1;
	parent.inputs = cbo::MakeFixtureInputs(
	    [](idx_t index, const OptimizationContextKey &key, const vector<shared_ptr<const CostContext>> &previous) {
		    ChildOptimizationRequest request(FrameworkRequest());
		    if (index == 1) {
			    auto inputs = key.inputs;
			    auto &producer = previous.at(0);
			    inputs.cte_statistics.push_back({TableIndex(77), producer->statistics, producer->baseline_statistics});
			    inputs.cte_plans.push_back({TableIndex(77), producer, CTEExecutionPolicy::ADAPTIVE});
			    request.inputs = std::move(inputs);
		    }
		    return request;
	    });
	parent.pricing = cbo::MakeFixturePrice([cost = parent.cost](const CostContext &owner, SearchBudget &, bool) {
		FinalizedCandidate result;
		result.implementation = ImplementationId(4);
		static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
		result.cost = cost;
		result.cost.inputs[0] = owner.children[0]->input.output;
		auto &input = result.cost.inputs[0];
		if (input.uncached_pipelines) {
			input.pipelines = std::move(input.uncached_pipelines);
		}
		return optional<FinalizedCandidate>(std::move(result));
	});
	provider.candidates = {full, split, FrameworkLeaf(consumer, 3, 0), parent};
	if (reverse) {
		std::reverse(provider.candidates.begin(), provider.candidates.end());
	}
	provider.seeds = {1, 3, 4};
	SearchEngine engine(memo, statistics, budget, provider, prune);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	const auto &winner = *result.best->children.at(0);
	const auto &context = engine.GetOptimizationContext(winner.context);
	CHECK(context.frontier.size() == 2);
	CHECK(context.best->implementation == ImplementationId(1));
	CHECK(winner.implementation == ImplementationId(2));
	CHECK(result.best->cost.write_bytes == (sliced ? (full.cost.output.local_rows - 256) * 8 : 4096));
	con.Rollback();
}

TEST_CASE("CBO retains a higher cost child when aggregate finalization changes the parent cost",
          "[cbo][cbo_search_engine][cbo_dense_projection_frontier]") {
	const bool prune = GENERATE(false, true);
	const bool reverse = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto project = [](idx_t index, unique_ptr<LogicalOperator> child) {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
		auto result = make_uniq<LogicalProjection>(TableIndex(index), std::move(expressions));
		result->children.push_back(std::move(child));
		return result;
	};
	Memo memo;
	auto root = memo.InsertLogicalPlan(project(2, project(1, make_uniq<LogicalDummyScan>(TableIndex(0)))));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto group = memo.GetChildGroups(expression)[0];
	auto middle = memo.GetRepresentativeExpressionId(group);
	auto child = memo.GetChildGroups(middle)[0];
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto leaf = FrameworkLeaf(memo.GetRepresentativeExpressionId(child), 1, 0);
	auto dense = FrameworkLeaf(middle, 2, 0);
	dense.children = {child};
	dense.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
	dense.cost.inputs = {CostRelation()};
	dense.cost.operation = GENERATE(CostOperation::PERFECT_HASH_AGGREGATE, CostOperation::UNGROUPED_AGGREGATE);
	dense.cost.allocated_groups = 1;
	auto ordinary = FrameworkLeaf(middle, 3, 10);
	ordinary.children = {child};
	ordinary.inputs = dense.inputs;
	ordinary.cost.inputs = dense.cost.inputs;
	ordinary.cost.operation = CostOperation::HASH_AGGREGATE;
	auto parent = FrameworkLeaf(expression, 4, 0);
	parent.children = {group};
	parent.inputs = dense.inputs;
	parent.pricing = cbo::MakeFixturePrice([](const CostContext &owner, SearchBudget &, bool) {
		FinalizedCandidate result;
		result.implementation = ImplementationId(5);
		static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
		result.cost.operation = CostOperation::PROJECTION;
		result.cost.inputs = {CostRelation()};
		result.cost.finalize_source = GetFinalizeSource(owner.children[0]->input.operation);
		return optional<FinalizedCandidate>(std::move(result));
	});
	provider.candidates = {leaf, dense, ordinary, parent};
	if (reverse) {
		std::reverse(provider.candidates.begin(), provider.candidates.end());
	}
	provider.seeds = {1, 2, 4};
	SearchEngine engine(memo, statistics, budget, provider, prune);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	CHECK(result.best->children[0]->implementation == ImplementationId(3));
	CHECK(result.best->cost.total == 10);
	con.Rollback();
}

TEST_CASE("CBO child frontiers retain complete partition source capabilities", "[cbo][cbo_window_partition_source]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
	auto logical = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
	logical->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto root = memo.InsertLogicalPlan(std::move(logical));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	auto child_expression = memo.GetRepresentativeExpressionId(child);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto capable = FrameworkLeaf(child_expression, 2, 6);
	capable.properties =
	    cbo::MakeFixtureProperties([](const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
		    DerivedProperties result;
		    static_cast<PlanProperties &>(result) = FrameworkRequest();
		    result.partition_source.source = optional_idx(17);
		    result.partition_source.columns = {optional_idx(0)};
		    return result;
	    });
	auto parent = FrameworkLeaf(expression, 4, 999);
	parent.children = {child};
	parent.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
	parent.pricing = cbo::MakeFixturePrice([](const CostContext &cost_context, SearchBudget &, bool) {
		const auto &children = cost_context.children;
		REQUIRE(children.size() == 1);
		const bool available = children[0]->properties.partition_source.source.IsValid();
		FinalizedCandidate result;
		result.implementation = ImplementationId(available ? 51 : 50);
		static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
		result.cost.operation = CostOperation::PROJECTION;
		result.cost.inputs = {CostRelation()};
		result.cost.extra_cpu_work = available ? 1 : 100;
		return optional<FinalizedCandidate>(std::move(result));
	});
	provider.candidates = {FrameworkLeaf(child_expression, 1, 2), capable, parent};
	provider.seeds = {1, 4};
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.best);
	REQUIRE(result.best->implementation == ImplementationId(51));
	REQUIRE(result.best->cost.total == 7);
	REQUIRE(result.best->children[0]->implementation == ImplementationId(2));
	con.Rollback();
}

TEST_CASE("CBO normally admitted plans precede deferred memory checks", "[cbo][cbo_deferred_memory]") {
	for (auto pruning : {false, true}) {
		for (auto estimated : {false, true}) {
			DuckDB db(nullptr);
			Connection con(db);
			con.BeginTransaction();
			vector<unique_ptr<Expression>> expressions;
			expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
			auto plan = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
			plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(plan));
			auto expression = memo.GetRepresentativeExpressionId(root);
			auto child = memo.GetChildGroups(expression)[0];
			auto child_expression = memo.GetRepresentativeExpressionId(child);
			SearchBudget budget(*con.context, 100000);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			FrameworkProvider provider(memo);
			auto deferred = FrameworkLeaf(child_expression, 1, 1);
			deferred.cost.memory_check_deferred = true;
			auto admitted = FrameworkLeaf(child_expression, 2, 100);
			admitted.cost.fixed_memory_bytes = 4;
			admitted.cost.variable_state = estimated;
			auto parent = FrameworkLeaf(expression, 3, 0);
			parent.children = {child};
			parent.cost.operation = CostOperation::PROJECTION;
			parent.cost.inputs = {CostRelation()};
			parent.inputs = cbo::MakeFixtureInputs(
			    [](idx_t, const OptimizationContextKey &, const vector<shared_ptr<const CostContext>> &) {
				    return FrameworkRequest();
			    });
			provider.candidates = {deferred, admitted, parent};
			provider.seeds = {1, 3};
			SearchEngine engine(memo, statistics, budget, provider, pruning);
			auto result = engine.Optimize(root, FrameworkRequest());
			REQUIRE(result.outcome == SearchOutcome::COMPLETED);
			REQUIRE(result.best);
			REQUIRE_FALSE(result.best->cost.memory_check_deferred);
			REQUIRE(result.best->children[0]->implementation == ImplementationId(2));
			con.Rollback();
		}
	}
}

TEST_CASE("CBO zero-budget seed alternatives retain the normally admitted choice", "[cbo][cbo_seed_alternatives]") {
	for (auto reverse : {false, true}) {
		DuckDB db(nullptr);
		Connection con(db);
		con.BeginTransaction();
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
		auto plan = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
		plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(plan));
		auto expression = memo.GetRepresentativeExpressionId(root);
		auto child = memo.GetChildGroups(expression)[0];
		auto child_expression = memo.GetRepresentativeExpressionId(child);
		SearchBudget budget(*con.context, 0);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		provider.multiple_seed_alternatives = true;
		auto deferred = FrameworkLeaf(child_expression, 1, 1);
		deferred.cost.memory_check_deferred = true;
		auto admitted = FrameworkLeaf(child_expression, 2, 100);
		admitted.cost.fixed_memory_bytes = 4;
		auto parent = FrameworkLeaf(expression, 3, 0);
		parent.children = {child};
		parent.cost.operation = CostOperation::PROJECTION;
		parent.cost.inputs = {CostRelation()};
		parent.inputs =
		    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
		                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
		provider.candidates = {deferred, admitted, parent};
		provider.seeds = reverse ? vector<idx_t> {2, 1, 3} : vector<idx_t> {1, 2, 3};
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, FrameworkRequest());
		REQUIRE(result.best);
		REQUIRE_FALSE(result.best->cost.memory_check_deferred);
		REQUIRE(result.best->children[0]->implementation == ImplementationId(2));
		REQUIRE(budget.GetConsumedWork() == 0);
		REQUIRE(provider.enumerations == 0);
		con.Rollback();
	}
}

TEST_CASE("CBO zero-budget seed alternatives check children before dropping a fallback",
          "[cbo][cbo_seed_alternatives]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
	auto plan = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
	plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.multiple_seed_alternatives = true;
	auto leaf = FrameworkLeaf(memo.GetRepresentativeExpressionId(child), 1, 1);
	auto preferred = FrameworkLeaf(expression, 2, 1);
	preferred.children = {child};
	preferred.cost.operation = CostOperation::PROJECTION;
	preferred.cost.inputs = {CostRelation()};
	preferred.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(true); });
	auto fallback = preferred;
	fallback.implementation = ImplementationId(3);
	fallback.physical_operator = PhysicalOperatorId(3);
	fallback.op = make_shared_ptr<TestPhysicalOperator>(fallback.physical_operator);
	fallback.cost.memory_check_deferred = true;
	fallback.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
	provider.candidates = {leaf, preferred, fallback};
	provider.seeds = {1, 2, 3};
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.best);
	REQUIRE(result.best->implementation == ImplementationId(3));
	REQUIRE(result.best->cost.memory_check_deferred);
	REQUIRE(budget.GetConsumedWork() == 0);
	REQUIRE(provider.enumerations == 0);
	con.Rollback();
}

TEST_CASE("Source capabilities separate cached search contexts at zero and normal budget",
          "[cbo][cbo_source_properties]") {
	for (idx_t limit : {idx_t(0), idx_t(100000)}) {
		DuckDB db(nullptr);
		Connection con(db);
		con.BeginTransaction();
		Memo memo;
		auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
		auto expression = memo.GetRepresentativeExpressionId(root);
		SearchBudget budget(*con.context, limit);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		for (idx_t mask = 0; mask < 4; mask++) {
			auto leaf = FrameworkLeaf(expression, mask + 1, double(mask + 1));
			leaf.properties = cbo::MakeFixtureProperties([mask](const RequiredProperties &,
			                                                    const vector<reference<const DerivedProperties>> &) {
				DerivedProperties result;
				static_cast<PlanProperties &>(result) = FrameworkRequest();
				result.source_batch_index = bool(mask & 1);
				result.preserve_source_order = bool(mask & 2);
				result.native_source_order =
				    (mask & 2) ? OrderPreservationType::FIXED_ORDER : OrderPreservationType::NO_ORDER;
				return result;
			});
			provider.candidates.push_back(leaf);
			provider.seeds.push_back(mask + 1);
		}
		SearchEngine engine(memo, statistics, budget, provider);
		vector<OptimizationContextId> contexts;
		for (idx_t mask = 0; mask < 4; mask++) {
			auto required = FrameworkRequest();
			required.source_batch_index = bool(mask & 1);
			required.preserve_source_order = bool(mask & 2);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			REQUIRE(result.best->implementation == ImplementationId(mask + 1));
			for (auto id : contexts) {
				REQUIRE_FALSE(id == result.best->context);
			}
			contexts.push_back(result.best->context);
		}
		vector<OptimizationContextId> exact_contexts;
		for (auto order : {OrderPreservationType::FIXED_ORDER, OrderPreservationType::NO_ORDER}) {
			auto required = FrameworkRequest();
			required.native_source_order = order;
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			REQUIRE(result.best->implementation ==
			        ImplementationId(order == OrderPreservationType::FIXED_ORDER ? 3 : 1));
			for (auto id : contexts) {
				REQUIRE_FALSE(id == result.best->context);
			}
			for (auto id : exact_contexts) {
				REQUIRE_FALSE(id == result.best->context);
			}
			exact_contexts.push_back(result.best->context);
			auto repeated = engine.Optimize(root, required);
			REQUIRE(repeated.best->context == result.best->context);
			REQUIRE(repeated.best->implementation == result.best->implementation);
		}
		auto absent = FrameworkRequest();
		absent.native_source_order = OrderPreservationType::INSERTION_ORDER;
		REQUIRE_FALSE(engine.Optimize(root, absent).best);
		for (idx_t mask = 4; mask > 0; mask--) {
			auto required = FrameworkRequest();
			required.source_batch_index = bool((mask - 1) & 1);
			required.preserve_source_order = bool((mask - 1) & 2);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best->implementation == ImplementationId(mask));
			REQUIRE(result.best->context == contexts[mask - 1]);
		}
		if (!limit) {
			REQUIRE(budget.GetConsumedWork() == 0);
			REQUIRE(provider.enumerations == 0);
		}
		con.Rollback();
	}
}

TEST_CASE("Exact source order survives child dominance when ancestor work differs", "[cbo][cbo_source_properties]") {
	for (auto pruning : {false, true}) {
		DuckDB db(nullptr);
		Connection con(db);
		con.BeginTransaction();
		auto parent = make_uniq<LogicalProjection>(TableIndex(1), vector<unique_ptr<Expression>> {});
		parent->expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
		parent->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(parent));
		auto expression = memo.GetRepresentativeExpressionId(root);
		auto child_group = memo.GetChildGroups(expression)[0];
		auto child_expression = memo.GetRepresentativeExpressionId(child_group);
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		for (idx_t id : {idx_t(1), idx_t(2)}) {
			auto leaf = FrameworkLeaf(child_expression, id, double(id));
			leaf.properties = cbo::MakeFixtureProperties([id](const RequiredProperties &,
			                                                  const vector<reference<const DerivedProperties>> &) {
				DerivedProperties result;
				static_cast<PlanProperties &>(result) = FrameworkRequest();
				result.preserve_source_order = true;
				result.native_source_order =
				    id == 1 ? OrderPreservationType::INSERTION_ORDER : OrderPreservationType::FIXED_ORDER;
				return result;
			});
			provider.candidates.push_back(leaf);
		}
		auto candidate = FrameworkLeaf(expression, 3, 0);
		candidate.children = {child_group};
		candidate.inputs =
		    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
		                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
		candidate.pricing = cbo::MakeFixturePrice([](const CostContext &cost_context, SearchBudget &, bool) {
			const auto &children = cost_context.children;
			FinalizedCandidate result;
			result.implementation = ImplementationId(3);
			static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
			result.cost.operation = CostOperation::PROJECTION;
			result.cost.inputs = {CostRelation()};
			result.cost.extra_cpu_work =
			    children[0]->properties.native_source_order &&
			            *children[0]->properties.native_source_order == OrderPreservationType::FIXED_ORDER
			        ? 0
			        : 100;
			return optional<FinalizedCandidate>(std::move(result));
		});
		provider.candidates.push_back(candidate);
		provider.seeds = {1, 2, 3};
		SearchEngine engine(memo, statistics, budget, provider, pruning);
		auto result = engine.Optimize(root, FrameworkRequest());
		REQUIRE(result.best);
		REQUIRE(result.best->children[0]->implementation == ImplementationId(2));
		REQUIRE(result.best->cost.total == 2);
		con.Rollback();
	}
}

TEST_CASE("Exact false source declarations separate cached contexts and mandatory winners", "[cbo][cbo_source_exact]") {
	for (idx_t limit : {idx_t(0), idx_t(100000)}) {
		DuckDB db(nullptr);
		Connection con(db);
		con.BeginTransaction();
		Memo memo;
		auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
		auto expression = memo.GetRepresentativeExpressionId(root);
		SearchBudget budget(*con.context, limit);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		for (idx_t mask = 0; mask < 4; mask++) {
			auto leaf = FrameworkLeaf(expression, mask + 1, double(mask + 1));
			leaf.properties = cbo::MakeFixtureProperties(
			    [mask](const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
				    DerivedProperties result;
				    static_cast<PlanProperties &>(result) = FrameworkRequest();
				    result.source_batch_index = bool(mask & 1);
				    result.single_source = bool(mask & 2);
				    result.native_source_batch_index = bool(mask & 1);
				    result.native_single_source = bool(mask & 2);
				    return result;
			    });
			provider.candidates.push_back(leaf);
			provider.seeds.push_back(mask + 1);
		}
		SearchEngine engine(memo, statistics, budget, provider);
		auto any = engine.Optimize(root, FrameworkRequest());
		REQUIRE(any.best);
		vector<OptimizationContextId> contexts;
		for (idx_t mask = 0; mask < 4; mask++) {
			auto required = FrameworkRequest();
			required.native_source_batch_index = bool(mask & 1);
			required.native_single_source = bool(mask & 2);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			REQUIRE(result.best->implementation == ImplementationId(mask + 1));
			REQUIRE_FALSE(result.best->context == any.best->context);
			for (auto context : contexts) {
				REQUIRE_FALSE(context == result.best->context);
			}
			contexts.push_back(result.best->context);
			REQUIRE(engine.Optimize(root, required).best->context == result.best->context);
		}
		if (!limit) {
			REQUIRE(budget.GetConsumedWork() == 0);
			REQUIRE(provider.enumerations == 0);
		}
		con.Rollback();
	}
}

TEST_CASE("CBO physical template identity is independent of finalized recipe and cost", "[cbo][cbo_physical_memo]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto candidate = FrameworkLeaf(expression, 7, 1);
	candidate.pricing = cbo::MakeFixturePrice([](const CostContext &cost_context, SearchBudget &, bool) {
		const auto &context_key = *cost_context.key;
		const auto &environment = context_key.environment;
		FinalizedCandidate result;
		result.implementation = ImplementationId(environment.executions == 1 ? 100 : 101);
		static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
		result.cost.extra_cpu_work = environment.executions;
		return optional<FinalizedCandidate>(std::move(result));
	});
	provider.candidates = {candidate};
	provider.seeds = {7};
	SearchEngine engine(memo, statistics, budget, provider);
	auto first = engine.Optimize(root, FrameworkRequest());
	SearchEnvironment repeated;
	repeated.executions = 2;
	auto second = engine.Optimize(root, FrameworkRequest(), repeated);
	REQUIRE(first.best);
	REQUIRE(second.best);
	REQUIRE(first.best->implementation != second.best->implementation);
	REQUIRE(first.best->cost.total != second.best->cost.total);
	REQUIRE(first.best->physical_expression == second.best->physical_expression);
	REQUIRE(memo.GetPhysicalExpression(first.best->physical_expression).implementation == PhysicalOperatorId(7));
	con.Rollback();
}

TEST_CASE("CBO search stages isolate root and child optimization contexts", "[cbo][cbo_context_lifecycle]") {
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
	auto parent = FrameworkLeaf(expression, 4, 1);
	parent.children = {child};
	parent.cost.operation = CostOperation::PROJECTION;
	parent.cost.inputs = {CostRelation()};
	parent.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(child), 1, 2), parent};
	provider.seeds = {1, 4};
	SearchEngine engine(memo, statistics, budget, provider);
	auto first = engine.Optimize(root, FrameworkRequest());
	auto next = engine.Optimize(root, FrameworkRequest(), {}, SearchStageId(1));
	REQUIRE(first.best);
	REQUIRE(next.best);
	REQUIRE(first.best->context != next.best->context);
	REQUIRE(next.best->key->stage == SearchStageId(1));
	REQUIRE(next.best->children[0]->key->stage == SearchStageId(1));
	REQUIRE(first.best->children[0]->context != next.best->children[0]->context);
	auto calls = provider.enumerations;
	auto cached = engine.Optimize(root, FrameworkRequest(), {}, SearchStageId(1));
	REQUIRE(cached.best == next.best);
	REQUIRE(provider.enumerations == calls);
	REQUIRE(engine.GetOptimizationContext(first.best->context).state == OptimizationContextState::OPTIMIZED);
	REQUIRE(engine.GetOptimizationContext(next.best->context).key->stage == SearchStageId(1));
	REQUIRE_THROWS(engine.Optimize(root, FrameworkRequest(), {}, SearchStageId()));
	con.Rollback();
}

TEST_CASE("CBO physical optimization requests retain separate selected child costs", "[cbo][cbo_context_lifecycle]") {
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
	auto child_expression = memo.GetRepresentativeExpressionId(child);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto parent = FrameworkLeaf(expression, 7, 1);
	parent.children = {child};
	parent.cost.operation = CostOperation::PROJECTION;
	parent.cost.inputs = {CostRelation()};
	parent.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(true); });
	class TwoRequests final : public cbo::TypedPhysicalOperator<TwoRequests> {
	public:
		TwoRequests() : TypedPhysicalOperator(PhysicalOperatorId(7)) {
		}
		bool ReusesSeed() const override {
			return true;
		}
		idx_t OptimizationRequests(const RequiredProperties &, idx_t arity) const override {
			REQUIRE(arity == 1);
			return 2;
		}
		void RefineInput(const cbo::InputRequestContext &ctx, ChildOptimizationRequest &child) const override {
			REQUIRE(ctx.request < 2);
			child.required = FrameworkRequest(ctx.request == 0);
		}
		hash_t HashParameters() const override {
			return 0;
		}
		bool Equals(const TwoRequests &) const {
			return true;
		}
	};
	parent.op = make_shared_ptr<TwoRequests>();
	parent.complete_for_template = GENERATE(false, true);
	const auto finalize = GENERATE(false, true);
	if (finalize) {
		parent.pricing = cbo::MakeFixturePrice([](const CostContext &plan, SearchBudget &, bool) {
			FinalizedCandidate result;
			result.implementation = ImplementationId(40 + plan.optimization_request);
			static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
			result.cost.operation = CostOperation::PROJECTION;
			result.cost.inputs = {CostRelation()};
			result.cost.extra_cpu_work = 1;
			return optional<FinalizedCandidate>(std::move(result));
		});
	}
	provider.candidates = {FrameworkLeaf(child_expression, 1, 2), FrameworkLeaf(child_expression, 2, 6, true), parent};
	provider.seeds = {1, 2, 7};
	SearchEngine engine(memo, statistics, budget, provider, false);
	const auto slice = GENERATE(idx_t(1), idx_t(10000));
	SearchResult result;
	for (idx_t attempt = 0; attempt < 256; attempt++) {
		auto before = budget.GetConsumedWork();
		result = engine.OptimizeStages(root, FrameworkRequest(), {{SearchStageId(0), nullopt, slice}});
		REQUIRE(budget.GetConsumedWork() - before <= slice);
		if (result.outcome == SearchOutcome::COMPLETED) {
			break;
		}
		REQUIRE(result.outcome ==
		        (result.best ? SearchOutcome::STAGE_LIMIT_WITH_PLAN : SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN));
	}
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	REQUIRE(result.best->optimization_request == 1);
	REQUIRE(result.best->cost.total == 3);
	REQUIRE(result.best->children[0]->implementation == ImplementationId(1));
	auto &context = engine.GetOptimizationContext(result.best->context);
	shared_ptr<const CostContext> ordered;
	idx_t ordered_prices = 0;
	for (auto &cost : context.cost_contexts) {
		REQUIRE(cost->state == CostContextState::COSTED);
		if (cost->optimization_request == 0 && cost->children.size() == 1) {
			ordered = cost;
			ordered_prices++;
		}
	}
	CHECK(ordered_prices == (parent.complete_for_template ? 1 : 2));
	REQUIRE(ordered);
	CHECK(ordered->implementation == ImplementationId(finalize ? 40 : 7));
	CHECK(result.best->implementation == ImplementationId(finalize ? 41 : 7));
	REQUIRE(ordered->physical_expression == result.best->physical_expression);
	REQUIRE(ordered->children[0]->implementation == ImplementationId(2));
	REQUIRE(ordered->cost.total == 7);
	REQUIRE(ordered->input.extra_cpu_work == 1);
	con.Rollback();
}

TEST_CASE("CBO optimization contexts own priced and pruned cost records", "[cbo][cbo_context_lifecycle]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto rejected = FrameworkLeaf(expression, 2, 1);
	rejected.cost.fixed_memory_bytes = 100;
	provider.candidates = {FrameworkLeaf(expression, 1, 4), rejected};
	provider.seeds = {1};
	SearchEnvironment environment;
	environment.resources.memory_limit_bytes = 10;
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, FrameworkRequest(), environment);
	REQUIRE(result.best);
	REQUIRE(result.best->state == CostContextState::COSTED);
	auto &context = engine.GetOptimizationContext(result.best->context);
	REQUIRE(context.state == OptimizationContextState::OPTIMIZED);
	REQUIRE(context.best == result.best);
	bool found = false;
	for (auto &cost : context.cost_contexts) {
		REQUIRE(cost->state == CostContextState::COSTED);
		if (cost->implementation == ImplementationId(2)) {
			found = true;
			REQUIRE(cost->pruned);
			REQUIRE_FALSE(cost->cost.feasible);
			REQUIRE(cost->cost.rejection == CostRejection::MEMORY);
			REQUIRE(cost->input.fixed_memory_bytes == 100);
		}
	}
	REQUIRE(found);
	con.Rollback();
}

TEST_CASE("CBO a mandatory cost context does not complete an unsearched request", "[cbo][cbo_context_lifecycle]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 4)};
	provider.seeds = {1};
	SearchEngine engine(memo, statistics, budget, provider);
	auto incumbent = engine.CreateIncumbent(root, FrameworkRequest());
	REQUIRE(incumbent);
	REQUIRE(incumbent->state == CostContextState::COSTED);
	REQUIRE(engine.GetOptimizationContext(incumbent->context).state == OptimizationContextState::UNOPTIMIZED);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.outcome == SearchOutcome::BUDGET_WITH_PLAN);
	REQUIRE(result.best == incumbent);
	REQUIRE(engine.GetOptimizationContext(incumbent->context).state == OptimizationContextState::UNOPTIMIZED);
	con.Rollback();
}

TEST_CASE("CBO groups register actual stage requests and release them with the search", "[cbo][cbo_group_requests]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 4)};
	provider.seeds = {1};
	REQUIRE(memo.GetOptimizationContextCount(root) == 0);
	{
		SearchEngine engine(memo, statistics, budget, provider);
		auto initial = engine.Optimize(root, FrameworkRequest());
		REQUIRE(initial.best);
		REQUIRE(memo.GetOptimizationContextCount(root) == 1);
		auto calls = provider.enumerations;
		REQUIRE(engine.Optimize(root, FrameworkRequest()).best == initial.best);
		REQUIRE(memo.GetOptimizationContextCount(root) == 1);
		REQUIRE(provider.enumerations == calls);
		auto next = engine.Optimize(root, FrameworkRequest(), {}, SearchStageId(1));
		REQUIRE(next.best);
		REQUIRE(next.best->context != initial.best->context);
		REQUIRE(memo.GetOptimizationContextCount(root) == 2);
	}
	REQUIRE(memo.GetOptimizationContextCount(root) == 0);
	con.Rollback();
}

TEST_CASE("CBO group request registries isolate simultaneous native search sessions", "[cbo][cbo_group_requests]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider first_provider(memo);
	first_provider.candidates = {FrameworkLeaf(expression, 1, 7)};
	first_provider.seeds = {1};
	FrameworkProvider second_provider(memo);
	second_provider.candidates = {FrameworkLeaf(expression, 1, 2)};
	second_provider.seeds = {1};
	{
		SearchEngine first(memo, statistics, budget, first_provider);
		auto first_result = first.Optimize(root, FrameworkRequest());
		REQUIRE(first_result.best->cost.total == 7);
		{
			SearchEngine second(memo, statistics, budget, second_provider);
			auto second_result = second.Optimize(root, FrameworkRequest());
			REQUIRE(second_result.best->cost.total == 2);
			REQUIRE(memo.GetOptimizationContextCount(root) == 2);
			REQUIRE(first.Optimize(root, FrameworkRequest()).best == first_result.best);
		}
		REQUIRE(memo.GetOptimizationContextCount(root) == 1);
	}
	REQUIRE(memo.GetOptimizationContextCount(root) == 0);
	con.Rollback();
}

TEST_CASE("CBO group requests invalidate logical merges and re-register canonical requests",
          "[cbo][cbo_group_requests][cbo_lifecycle_audit]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 4)};
	provider.seeds = {1};
	{
		auto binder = Binder::CreateBinder(*con.context);
		Optimizer optimizer(*binder, *con.context);
		NativeRuleRegistry registry;
		const auto active_rules = GENERATE(false, true);
		if (active_rules) {
			RegisterNativeJoinRules(registry);
		}
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		SearchEngine engine(memo, statistics, budget, provider, true, 100000, &rules, true);
		auto first = engine.Optimize(root, FrameworkRequest());
		REQUIRE(first.best);
		REQUIRE(engine.GetMemoState(root) == MemoState::OPTIMIZED);
		REQUIRE(memo.GetOptimizationContextCount(root) == 1);
		auto other = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(1)));
		// Only an active exploration phase retains local proofs across revisions.
		REQUIRE(engine.GetMemoState(root) == (active_rules ? MemoState::EXPLORED : MemoState::UNEXPLORED));
		REQUIRE(memo.GetOptimizationContextCount(root) == 0);
		memo.MergeGroups(root, other);
		REQUIRE(engine.GetMemoState(other) == MemoState::UNEXPLORED);
		REQUIRE(memo.GetOptimizationContextCount(root) == 0);
		auto next = engine.Optimize(other, FrameworkRequest());
		REQUIRE(next.best);
		REQUIRE(next.best != first.best);
		REQUIRE(next.best->key->statistics == statistics.GetVersion());
		REQUIRE_FALSE(first.best->key->statistics == next.best->key->statistics);
		REQUIRE(engine.GetMemoState(root) == MemoState::OPTIMIZED);
		for (auto kind : {SearchTaskType::MAIN, SearchTaskType::EXPLORE_GROUP}) {
			idx_t completed = 0;
			for (const auto &event : engine.GetJobEvents()) {
				completed += event.type == SearchEventType::COMPLETED && event.key.type == kind;
			}
			REQUIRE(completed == 2);
		}
		REQUIRE(next.best->key->group == memo.ResolveGroup(root));
		REQUIRE(memo.GetOptimizationContextCount(root) == 1);
		REQUIRE(memo.GetOptimizationContextCount(other) == 1);
	}
	REQUIRE(memo.GetOptimizationContextCount(root) == 0);
	con.Rollback();
}

TEST_CASE("CBO group request lookup owns collision buckets and supports idempotent registration",
          "[cbo][cbo_group_requests]") {
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	MemoRequestRegistry registry(memo);
	REQUIRE(registry.Lookup(root, 7).empty());
	registry.Insert(root, 7, OptimizationContextId(3));
	registry.Insert(root, 7, OptimizationContextId(4));
	registry.Insert(root, 7, OptimizationContextId(3));
	REQUIRE(registry.Lookup(root, 7).size() == 2);
	REQUIRE(registry.Lookup(root, 7)[0] == OptimizationContextId(3));
	REQUIRE(registry.Lookup(root, 7)[1] == OptimizationContextId(4));
	REQUIRE(registry.Lookup(root, 8).empty());
	REQUIRE(memo.GetOptimizationContextCount(root) == 2);
	registry.Clear();
	REQUIRE(registry.Lookup(root, 7).empty());
	REQUIRE(memo.GetOptimizationContextCount(root) == 0);
	REQUIRE_THROWS(registry.Insert(root, 7, OptimizationContextId()));
	registry.Insert(root, 8, OptimizationContextId(5));
	REQUIRE(registry.Lookup(root, 8).size() == 1);
}

TEST_CASE("CBO failed group merge preserves request registrations", "[cbo][cbo_group_requests]") {
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto other = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(1)));
	MemoRequestRegistry registry(memo);
	registry.Insert(root, 9, OptimizationContextId(6));
	REQUIRE(memo.GetOptimizationContextCount(root) == 1);
	auto version = memo.GetVersion();
	REQUIRE_THROWS(memo.MergeGroups(root, other, {1}));
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(memo.GetOptimizationContextCount(root) == 1);
	REQUIRE(registry.Lookup(root, 9).size() == 1);
	memo.MergeGroups(root, other);
	REQUIRE(registry.Lookup(root, 9).empty());
	REQUIRE(registry.Lookup(other, 9).empty());
	REQUIRE(memo.GetOptimizationContextCount(root) == 0);
	registry.Insert(other, 9, OptimizationContextId(7));
	REQUIRE(registry.Lookup(root, 9)[0] == OptimizationContextId(7));
	REQUIRE(memo.GetOptimizationContextCount(root) == 1);
}

namespace {
shared_ptr<const NativeStatisticsSnapshot> FrameworkStatistics(NativeStatisticsProvider &statistics, GroupId group,
                                                               idx_t rows, SearchBudget &budget) {
	auto view = statistics.GetGroupStatistics(group);
	// Controlled estimates in these framework fixtures carry no semantic row bound.
	view.relation.max_cardinality = optional_idx();
	RelationStatisticsHelper::ApplyCardinality(view.relation, rows);
	view.rows = rows;
	return statistics.CreateSnapshot(group, view, budget);
}

unique_ptr<LogicalOperator> FrameworkProjection(idx_t table, int32_t value, bool two_columns = false) {
	vector<unique_ptr<Expression>> columns;
	columns.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(value)));
	if (two_columns) {
		columns.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(value + 1)));
	}
	auto plan = make_uniq<LogicalProjection>(TableIndex(table), std::move(columns));
	plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	return std::move(plan);
}

SearchCandidate FrameworkParent(GroupExpressionId expression, idx_t id, vector<GroupId> children) {
	auto result = FrameworkLeaf(expression, id, 1);
	result.children = std::move(children);
	result.cost.operation = result.children.size() == 1 ? CostOperation::PROJECTION : CostOperation::HASH_JOIN;
	result.cost.inputs.resize(result.children.size());
	result.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
	return result;
}
} // namespace

TEST_CASE("CBO preserves admitted and cheaper deferred children with the same expression buffers",
          "[cbo][cbo_search_engine][cbo_frontier_admission]") {
	const bool prune = GENERATE(false, true);
	const bool reverse = GENERATE(false, true);
	const bool pressured = GENERATE(false, true);
	CAPTURE(prune, reverse, pressured);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(FrameworkProjection(2, 42));
	auto projection = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(projection)[0];
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto fast = FrameworkLeaf(memo.GetRepresentativeExpressionId(child), reverse ? 2 : 1, 1);
	auto admitted = FrameworkLeaf(fast.expression, reverse ? 1 : 2, 10);
	fast.cost.memory_check_deferred = true;
	fast.cost.projection_memory_bytes = 16;
	admitted.cost.projection_memory_bytes = 16;
	auto parent = FrameworkParent(projection, 3, {child});
	parent.cost.fixed_memory_bytes = pressured ? 85 : 84;
	provider.candidates = {fast, admitted, parent};
	provider.seeds = {1, 3};
	SearchEnvironment environment;
	environment.resources.memory_limit_bytes = 100;
	SearchEngine engine(memo, statistics, budget, provider, prune);
	auto first = engine.Optimize(child, FrameworkRequest(), environment);
	REQUIRE(first.outcome == SearchOutcome::COMPLETED);
	REQUIRE(first.best);
	REQUIRE(first.best->cost.memory_check_deferred);
	REQUIRE_FALSE(first.best->cost.deferred_admission);
	REQUIRE(first.best->implementation == admitted.implementation);
	auto &frontier = engine.GetOptimizationContext(first.best->context).frontier;
	CHECK(frontier.size() == 2);
	auto second = engine.Optimize(root, FrameworkRequest(), environment);
	REQUIRE(second.outcome == SearchOutcome::COMPLETED);
	REQUIRE(second.best);
	CHECK(second.best->cost.deferred_admission == pressured);
	CHECK(second.best->children.at(0)->implementation == (pressured ? fast.implementation : admitted.implementation));
	con.Rollback();
}

TEST_CASE("CBO root bounds do not hide a more expensive low-memory input from another root",
          "[cbo][cbo_search_engine][cbo_root_bound]") {
	class Provider final : public FrameworkProvider {
	public:
		using FrameworkProvider::FrameworkProvider;
		bool CanBoundRootCost(const OptimizationContextKey &root) const override {
			return root.required.order.keys.empty();
		}
	};
	const bool prune = GENERATE(false, true);
	const bool reverse = GENERATE(false, true);
	const auto scenario = GENERATE(0, 1, 2);
	const bool deferred = scenario == 1;
	const double small_work = scenario == 2 ? 2 : 20;
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto plan = FrameworkProjection(2, 42);
	plan->children[0] = make_uniq<LogicalCrossProduct>(make_uniq<LogicalDummyScan>(TableIndex(0)),
	                                                   make_uniq<LogicalDummyScan>(TableIndex(1)));
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto projection = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(projection)[0];
	auto join = memo.GetRepresentativeExpressionId(child);
	auto inputs = memo.GetChildGroups(join);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	Provider provider(memo);
	auto fast = FrameworkLeaf(memo.GetRepresentativeExpressionId(inputs[0]), 1, 1);
	fast.cost.fixed_memory_bytes = 60;
	fast.cost.memory_check_deferred = deferred;
	auto small = FrameworkLeaf(fast.expression, 2, small_work);
	auto right = FrameworkLeaf(memo.GetRepresentativeExpressionId(inputs[1]), 3, 1);
	auto pair = FrameworkParent(join, 4, inputs);
	pair.cost.operation = CostOperation::NESTED_LOOP_JOIN;
	if (reverse) {
		pair.child_optimization_order = {1, 0};
	}
	auto parent = FrameworkParent(projection, 5, {child});
	parent.properties = FrameworkLeaf(projection, 5, 1, true).properties;
	parent.cost.fixed_memory_bytes = 60;
	provider.candidates = {fast, small, right, pair, parent};
	provider.seeds = {1, 3, 4, 5};
	SearchEnvironment environment;
	environment.resources.memory_limit_bytes = 100;
	SearchEngine engine(memo, statistics, budget, provider, prune);
	auto first = engine.Optimize(child, FrameworkRequest(), environment);
	REQUIRE(first.outcome == SearchOutcome::COMPLETED);
	REQUIRE(first.best);
	CHECK_FALSE(first.best->cost.deferred_admission);
	CHECK(first.best->cost.total == (deferred ? small_work + 2 : 3));
	auto &frontier = engine.GetOptimizationContext(first.best->context).frontier;
	// Equality must survive, even when the local join work will eventually break the tie.
	CHECK(frontier.size() == (prune && !deferred && small_work > 3 ? 1 : 2));
	auto second = engine.Optimize(root, FrameworkRequest(true), environment);
	REQUIRE(second.outcome == SearchOutcome::COMPLETED);
	REQUIRE(second.best);
	CHECK(second.best->cost.total == small_work + 3);
	CHECK(second.best->children.at(0)->children.at(0)->implementation == ImplementationId(2));
	auto again = engine.Optimize(child, FrameworkRequest(), environment);
	CHECK(again.best == first.best);
	con.Rollback();
}

TEST_CASE("CBO prices a current child improvement before its group finishes and still visits the full frontier",
          "[cbo][cbo_stage_sequence][cbo_child_progress]") {
	const bool prune = GENERATE(false, true);
	const bool improves = GENERATE(false, true);
	CAPTURE(prune, improves);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto run = [&](idx_t slice) {
		Memo memo;
		auto root = memo.InsertLogicalPlan(FrameworkProjection(1, 42));
		auto expression = memo.GetRepresentativeExpressionId(root);
		auto child = memo.GetChildGroups(expression)[0];
		auto scan = memo.GetRepresentativeExpressionId(child);
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		provider.candidates = {FrameworkLeaf(scan, 1, 10), FrameworkLeaf(scan, 2, improves ? 1 : 20, true),
		                       FrameworkParent(expression, 3, {child}), FrameworkParent(expression, 4, {child})};
		provider.SetLevel(1, OptimizationLevel::HIGH);
		provider.SetLevel(2, OptimizationLevel::LOW);
		SearchEngine engine(memo, statistics, budget, provider, prune, 100000, nullptr, true);
		bool early = false;
		for (;;) {
			auto before = budget.GetConsumedWork();
			auto result = engine.OptimizeStages(root, FrameworkRequest(), {{SearchStageId(7), nullopt, slice}});
			REQUIRE(budget.GetConsumedWork() > before);
			REQUIRE(budget.GetConsumedWork() - before <= slice);
			if (result.outcome == SearchOutcome::COMPLETED) {
				REQUIRE(result.best);
				CHECK(result.best->children.at(0)->implementation == ImplementationId(improves ? 2 : 1));
				auto &parent = engine.GetOptimizationContext(result.best->context);
				vector<pair<idx_t, idx_t>> prices;
				for (auto &plan : parent.cost_contexts) {
					prices.emplace_back(plan->implementation.index, plan->children.at(0)->implementation.index);
				}
				std::sort(prices.begin(), prices.end());
				const vector<pair<idx_t, idx_t>> expected {{3, 1}, {3, 2}, {4, 1}, {4, 2}};
				CHECK(prices == expected);
				if (slice > 1) {
					// Price a live improvement in the same turn, then rotate between stable frontier entries.
					bool prepared = false;
					bool immediate = false;
					bool deferred = false;
					for (auto &event : engine.GetJobEvents()) {
						if (event.key.type != SearchTaskType::OPTIMIZE_EXPRESSION ||
						    event.key.object != result.best->context.index) {
							continue;
						}
						if (event.type == SearchEventType::STARTED) {
							prepared = false;
						} else if (event.type == SearchEventType::STATE) {
							auto phase = static_cast<ExpressionOptimizationState>(event.state);
							if (phase == ExpressionOptimizationState::SELF_OPTIMIZED) {
								immediate |= prepared;
								deferred |= !prepared;
							}
							prepared = phase == ExpressionOptimizationState::ENFORCED_PROPERTIES_CHECKED;
						}
					}
					CHECK(immediate);
					if (!improves) {
						CHECK(deferred);
					}
				}
				return make_pair(budget.GetConsumedWork(), early);
			}
			REQUIRE_FALSE(budget.IsExhausted());
			if (result.best) {
				REQUIRE(result.best->IsExecutable());
				auto &input = *result.best->children.at(0);
				REQUIRE(input.IsExecutable());
				if (engine.GetOptimizationContext(input.context).state == OptimizationContextState::OPTIMIZING) {
					early |= input.implementation == ImplementationId(1);
				}
			}
		}
	};
	auto full = run(10000);
	auto stepped = run(1);
	CHECK(stepped.first == full.first);
	CHECK(stepped.second);
	con.Rollback();
}

TEST_CASE("CBO formal costing reuses only unrefined logical statistics on identical child inputs",
          "[cbo][cbo_input_contexts][cbo_seed_pair]") {
	const bool refine = GENERATE(false, true);
	const bool pruning = GENERATE(false, true);
	const bool inspect = GENERATE(false, true);
	CAPTURE(refine, pruning, inspect);
	struct Binding : cbo::TypedPhysicalBinding<Binding> {};
	weak_ptr<const cbo::PhysicalBinding> discarded;
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(FrameworkProjection(1, 42));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto leaf = FrameworkLeaf(memo.GetRepresentativeExpressionId(child), 1, 1);
	auto current = FrameworkStatistics(statistics, child, 10, budget);
	auto baseline = FrameworkStatistics(statistics, child, 100, budget);
	leaf.pricing = cbo::MakeFixturePrice([=](const CostContext &plan, SearchBudget &, bool) {
		FinalizedCandidate result;
		result.implementation = leaf.implementation;
		result.properties = leaf.properties->Derive(plan.key->required, {});
		result.cost = leaf.cost;
		result.statistics = PlanStatistics {current, baseline};
		return optional<FinalizedCandidate>(std::move(result));
	});
	auto parent = FrameworkParent(expression, 2, {child});
	parent.derive_plan_statistics = true;
	auto physical = FrameworkStatistics(statistics, root, 3, budget);
	PlanStatistics seed;
	PlanStatistics sibling;
	idx_t visits = 0;
	parent.pricing = cbo::MakeFixturePrice([&, parent](const CostContext &plan, SearchBudget &, bool initial) {
		FinalizedCandidate result;
		result.implementation = plan.implementation;
		result.properties = parent.properties->Derive(plan.key->required, {});
		result.cost = parent.cost;
		REQUIRE(plan.statistics);
		REQUIRE(plan.baseline_statistics);
		CHECK(plan.statistics->estimated_rows == 10);
		CHECK(plan.baseline_statistics->estimated_rows == 100);
		if (initial) {
			seed = {plan.statistics, plan.baseline_statistics};
			if (refine) {
				result.statistics = PlanStatistics {physical, physical};
			}
		} else {
			visits++;
			if (plan.implementation == ImplementationId(3)) {
				result.cost.extra_cpu_work += 100;
				result.parameters = make_shared_ptr<Binding>();
				discarded = result.parameters;
			}
			if (!sibling.current) {
				sibling = {plan.statistics, plan.baseline_statistics};
			} else {
				CHECK(plan.statistics == sibling.current);
				CHECK(plan.baseline_statistics == sibling.baseline);
			}
			if (!refine) {
				CHECK(plan.statistics == seed.current);
				CHECK(plan.baseline_statistics == seed.baseline);
			}
		}
		return optional<FinalizedCandidate>(std::move(result));
	});
	auto other = FrameworkParent(expression, 3, {child});
	other.derive_plan_statistics = true;
	other.pricing = parent.pricing;
	provider.candidates = {leaf, parent, other};
	provider.seeds = {1, 2};
	SearchEngine engine(memo, statistics, budget, provider, pruning, 100000, nullptr, false, nullptr,
	                    inspect ? SearchEngine::CostHistory::KEEP : SearchEngine::CostHistory::DISCARD);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(seed.current);
	CHECK(visits == 2);
	REQUIRE(result.best);
	CHECK(result.best->implementation == ImplementationId(2));
	CHECK(engine.GetOptimizationContext(result.best->context).cost_contexts.empty() == !inspect);
	if (!pruning) {
		CHECK(discarded.expired() == !inspect);
	}
	con.Rollback();
}

TEST_CASE("CBO retains logical estimates across interleaved group and child statistics",
          "[cbo][cbo_input_contexts][cbo_owned_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(FrameworkProjection(1, 42));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	auto source = memo.GetRepresentativeExpressionId(child);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	auto view = statistics.GetGroupStatistics(child);
	RelationStatisticsHelper::ApplyCardinality(view.relation, 0.5);
	auto fractional = statistics.CreateSnapshot(child, view, budget);
	auto leaf = FrameworkLeaf(source, 1, 1);
	auto alternate = FrameworkLeaf(source, 2, 2);
	alternate.pricing = cbo::MakeFixturePrice([=](const CostContext &plan, SearchBudget &, bool) {
		FinalizedCandidate result;
		result.implementation = alternate.implementation;
		result.properties = alternate.properties->Derive(plan.key->required, {});
		result.cost = alternate.cost;
		result.statistics = PlanStatistics {fractional, fractional};
		return optional<FinalizedCandidate>(std::move(result));
	});
	FrameworkProvider provider(memo);
	provider.candidates = {leaf, alternate};
	// Seed the fractional input before both parents visit the group estimate.
	provider.seeds = {2, 3};
	shared_ptr<const NativeStatisticsSnapshot> prior;
	idx_t shared = 0, owned = 0;
	for (idx_t id = 3; id <= 4; id++) {
		auto parent = FrameworkParent(expression, id, {child});
		parent.derive_plan_statistics = true;
		parent.pricing = cbo::MakeFixturePrice([&, parent](const CostContext &plan, SearchBudget &, bool) {
			REQUIRE(plan.statistics);
			CHECK(plan.statistics->estimated_rows == 1);
			if (plan.children.front()->OwnsStatistics()) {
				CHECK(plan.statistics->cardinality.GetDouble() == 0.5);
				if (prior) {
					CHECK(prior == plan.statistics);
				}
				prior = plan.statistics;
				owned++;
			} else {
				CHECK(plan.statistics->cardinality.GetDouble() == 1);
				shared++;
			}
			FinalizedCandidate result;
			result.implementation = plan.implementation;
			result.properties = parent.properties->Derive(plan.key->required, {});
			result.cost = parent.cost;
			return optional<FinalizedCandidate>(std::move(result));
		});
		provider.candidates.push_back(std::move(parent));
	}
	SearchEngine engine(memo, statistics, budget, provider, false);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.best);
	CHECK(owned >= 2);
	CHECK(shared >= 2);
	con.Rollback();
}

TEST_CASE("CBO input snapshots freeze native column metadata", "[cbo][cbo_input_contexts]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto group = memo.InsertLogicalPlan(FrameworkProjection(1, 42));
	SearchBudget budget(*con.context, 1000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	auto view = statistics.GetGroupStatistics(group);
	auto mutable_stats = make_shared_ptr<BaseStatistics>(BaseStatistics::FromConstant(Value::INTEGER(42)));
	view.columns[0].statistics = mutable_stats;
	auto snapshot = statistics.CreateSnapshot(group, view, budget);
	NumericStats::SetMin(*mutable_stats, Value::INTEGER(7));
	REQUIRE(NumericStats::Min(*snapshot->GetColumns()[0].statistics) == Value::INTEGER(42));
	REQUIRE(snapshot->bindings == memo.GetOriginalOutputBindings(group));
	con.Rollback();
}

TEST_CASE("CBO input current baseline and CTE identity reach actual finalization", "[cbo][cbo_input_contexts]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	auto current = FrameworkStatistics(statistics, root, 10, budget);
	auto baseline = FrameworkStatistics(statistics, root, 100, budget);
	auto cte = FrameworkStatistics(statistics, root, 3, budget);
	FrameworkProvider provider(memo);
	auto candidate = FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 999);
	candidate.pricing = cbo::MakeFixturePrice([](const CostContext &cost_context, SearchBudget &, bool) {
		const auto &key = *cost_context.key;
		FinalizedCandidate result;
		result.implementation = ImplementationId(1);
		static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
		result.cost.extra_cpu_work = key.inputs.outer_statistics[0].selected->estimated_rows +
		                             key.inputs.outer_statistics[0].baseline->estimated_rows / 10 +
		                             key.inputs.cte_statistics[0].selected->estimated_rows;
		return optional<FinalizedCandidate>(std::move(result));
	});
	provider.candidates = {candidate};
	provider.seeds = {1};
	SearchEngine engine(memo, statistics, budget, provider);
	OptimizationInputs inputs;
	inputs.outer_statistics.push_back({current, baseline, 1});
	inputs.cte_statistics.push_back({TableIndex(7), cte, cte});
	auto first = engine.Optimize(root, FrameworkRequest(), {}, SearchStageId(0), inputs);
	REQUIRE(first.best);
	REQUIRE(first.best->cost.total == 23);
	OptimizationInputs equivalent;
	equivalent.outer_statistics.push_back(
	    {FrameworkStatistics(statistics, root, 10, budget), FrameworkStatistics(statistics, root, 100, budget), 1});
	auto equal_cte = FrameworkStatistics(statistics, root, 3, budget);
	equivalent.cte_statistics = {{TableIndex(7), equal_cte, equal_cte}, {TableIndex(7), equal_cte, equal_cte}};
	REQUIRE(engine.Optimize(root, FrameworkRequest(), {}, SearchStageId(0), equivalent).best == first.best);
	REQUIRE(engine.Optimize(root, FrameworkRequest(), {}, SearchStageId(0), inputs).best == first.best);
	inputs.outer_statistics[0].baseline = FrameworkStatistics(statistics, root, 200, budget);
	auto second = engine.Optimize(root, FrameworkRequest(), {}, SearchStageId(0), inputs);
	REQUIRE(second.best->cost.total == 33);
	REQUIRE(second.best->context != first.best->context);
	inputs.cte_statistics[0].cte = TableIndex(8);
	auto third = engine.Optimize(root, FrameworkRequest(), {}, SearchStageId(0), inputs);
	REQUIRE(third.best->context != second.best->context);
	REQUIRE(first.best->key->inputs.outer_statistics[0].baseline == baseline);
	con.Rollback();
}

TEST_CASE("CBO relational statistics requirements differ from physical output requirements",
          "[cbo][cbo_input_contexts]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(FrameworkProjection(1, 42, true));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(child), 1, 1),
	                       FrameworkParent(expression, 4, {child})};
	provider.seeds = {1, 4};
	SearchEngine engine(memo, statistics, budget, provider);
	OptimizationInputs inputs;
	inputs.relational.statistics_columns = {{1, LogicalType::INTEGER}};
	auto first = engine.Optimize(root, FrameworkRequest(), {}, SearchStageId(0), inputs);
	REQUIRE(first.best);
	REQUIRE(first.best->properties.columns.size() == 1);
	REQUIRE(first.best->key->inputs.relational.statistics_columns.size() == 1);
	REQUIRE(first.best->key->inputs.relational.statistics_columns[0].slot == 1);
	REQUIRE(first.best->children[0]->key->inputs.relational.statistics_columns.empty());
	inputs.relational.statistics_columns = {{1, LogicalType::INTEGER}, {0, LogicalType::INTEGER}};
	auto second = engine.Optimize(root, FrameworkRequest(), {}, SearchStageId(0), inputs);
	REQUIRE(first.best->context != second.best->context);
	inputs.relational.statistics_columns = {
	    {0, LogicalType::INTEGER}, {1, LogicalType::INTEGER}, {0, LogicalType::INTEGER}};
	REQUIRE(engine.Optimize(root, FrameworkRequest(), {}, SearchStageId(0), inputs).best == second.best);
	inputs.relational.statistics_columns = {{1, LogicalType::INTEGER}, {1, LogicalType::INTEGER}};
	REQUIRE(engine.Optimize(root, FrameworkRequest(), {}, SearchStageId(0), inputs).best == first.best);
	inputs.relational.statistics_columns.back().type = LogicalType::BIGINT;
	SearchEngine invalid(memo, statistics, budget, provider);
	REQUIRE_THROWS_MATCHES(invalid.Optimize(root, FrameworkRequest(), {}, SearchStageId(0), inputs), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("changes a column type")));
	inputs.relational.statistics_columns = {{2, LogicalType::INTEGER}};
	REQUIRE_THROWS(engine.Optimize(root, FrameworkRequest(), {}, SearchStageId(0), inputs));
	con.Rollback();
}

TEST_CASE("CBO correlated projection derives selected and baseline outer statistics",
          "[cbo][cbo_input_contexts][cbo_a54_outer_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto outer = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(77)));
	vector<unique_ptr<Expression>> columns;
	columns.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER,
	                                                      ColumnBinding(TableIndex(77), ProjectionIndex(0)), 1));
	auto plan = make_uniq<LogicalProjection>(TableIndex(1), std::move(columns));
	plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(child), 1, 1),
	                       FrameworkParent(expression, 4, {child})};
	provider.seeds = {1, 4};
	const bool derive = GENERATE(false, true);
	provider.candidates[1].derive_plan_statistics = derive;
	auto required = FrameworkRequest();
	required.correlations = {{ColumnBinding(TableIndex(77), ProjectionIndex(0)), 1, LogicalType::INTEGER}};
	provider.candidates[1].properties = cbo::MakeFixtureProperties(
	    [required](const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
		    DerivedProperties result;
		    static_cast<PlanProperties &>(result) = required;
		    return result;
	    });
	auto frame = [&](idx_t rows) {
		auto view = FrameworkStatistics(statistics, outer, rows, budget)->CopyStatistics(budget);
		auto metadata = make_shared_ptr<BaseStatistics>(BaseStatistics::FromConstant(Value::INTEGER(rows)));
		view.columns[0].statistics = metadata;
		view.relation.columns[0].base_stats = metadata;
		view.relation.columns[0].value_bounds = metadata;
		return statistics.CreateSnapshot(outer, view, budget);
	};
	OptimizationInputs inputs;
	inputs.outer_statistics.push_back({frame(10), nullptr, 1});
	{
		SearchEngine invalid(memo, statistics, budget, provider);
		REQUIRE_THROWS(invalid.Optimize(root, required, {}, SearchStageId(0), inputs));
	}
	inputs.outer_statistics[0].baseline = frame(100);
	SearchEngine valid(memo, statistics, budget, provider);
	auto result = valid.Optimize(root, required, {}, SearchStageId(0), inputs);
	REQUIRE(result.best);
	REQUIRE(result.best->statistics->GetColumns()[0].statistics);
	REQUIRE(result.best->baseline_statistics->GetColumns()[0].statistics);
	CHECK(NumericStats::Min(*result.best->statistics->GetColumns()[0].statistics) == Value::INTEGER(10));
	CHECK(NumericStats::Min(*result.best->baseline_statistics->GetColumns()[0].statistics) == Value::INTEGER(100));
	CHECK(result.best->OwnsStatistics());
	REQUIRE(valid.GetContextCount() == 2);
	REQUIRE(valid.GetOptimizationContext(OptimizationContextId(0)).key->inputs.outer_statistics[0].baseline ==
	        inputs.outer_statistics[0].baseline);
	REQUIRE(valid.GetOptimizationContext(OptimizationContextId(1)).key->inputs.outer_statistics[0].selected ==
	        inputs.outer_statistics[0].selected);

	inputs.outer_statistics[0] = {frame(10), frame(100), 1};
	auto equivalent = valid.Optimize(root, required, {}, SearchStageId(1), inputs);
	REQUIRE(equivalent.best);
	CHECK(equivalent.best->context != result.best->context);
	if (derive) {
		CHECK(equivalent.best->statistics == result.best->statistics);
		CHECK(equivalent.best->baseline_statistics == result.best->baseline_statistics);
	}

	inputs.outer_statistics[0].baseline = frame(200);
	auto changed = valid.Optimize(root, required, {}, SearchStageId(2), inputs);
	REQUIRE(changed.best);
	REQUIRE(changed.best->baseline_statistics->GetColumns()[0].statistics);
	CHECK(NumericStats::Min(*changed.best->baseline_statistics->GetColumns()[0].statistics) == Value::INTEGER(200));
	con.Rollback();
}

TEST_CASE("CBO matches CTE plans and statistics by producer and validates duplicates in one pass",
          "[cbo][cbo_input_contexts][cbo_cte_input_walk]") {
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
	auto producer = engine.CreateIncumbent(root, FrameworkRequest());
	REQUIRE(producer);
	REQUIRE(producer->statistics);
	OptimizationInputs inputs;
	for (idx_t id : {9, 3, 5}) {
		inputs.cte_statistics.push_back(
		    {TableIndex(id), producer->statistics, id == 5 ? nullptr : producer->baseline_statistics});
	}
	for (idx_t id : {9, 3, 3}) {
		inputs.cte_plans.push_back({TableIndex(id), producer});
	}
	auto bind = [&]() {
		return engine.CreateIncumbent(root, FrameworkRequest(), {}, SearchStageId(0), inputs);
	};
	auto first = bind();
	REQUIRE(first);
	auto &key = first->key->inputs;
	REQUIRE(key.cte_statistics.size() == 3);
	REQUIRE(key.cte_plans.size() == 2);
	CHECK(key.cte_statistics[1].cte == TableIndex(5));
	CHECK(key.cte_plans[0].cte == TableIndex(3));
	CHECK(key.cte_plans[1].cte == TableIndex(9));

	auto before = budget.GetMandatoryWorkCount();
	REQUIRE(bind() == first);
	const auto lookup = budget.GetMandatoryWorkCount() - before;
	// The statistics-only producer reuses the same immutable snapshot.
	inputs.cte_statistics.push_back(inputs.cte_statistics.back());
	before = budget.GetMandatoryWorkCount();
	REQUIRE(bind() == first);
	// Visit the duplicate and check its version without walking its columns again.
	CHECK(budget.GetMandatoryWorkCount() - before == lookup + 2);

	auto bind_invalid = [&]() {
		SearchEngine isolated(memo, statistics, budget, provider);
		return isolated.CreateIncumbent(root, FrameworkRequest(), {}, SearchStageId(0), inputs);
	};
	inputs.cte_plans[1].execution_policy = CTEExecutionPolicy::MATERIALIZE;
	REQUIRE_THROWS_WITH(bind_invalid(), Catch::Contains("ambiguous producers"));
	inputs.cte_plans[1].cte = TableIndex(7);
	REQUIRE_THROWS_WITH(bind_invalid(), Catch::Contains("statistics pair"));
	auto snapshot = producer->statistics;
	inputs.cte_plans.clear();
	inputs.cte_statistics.back().selected = make_shared_ptr<NativeStatisticsSnapshot>(
	    snapshot->version, snapshot->group, snapshot->CopyStatistics(budget), budget, GroupPropertyVersion {},
	    vector<NativeStatisticsDependency> {});
	REQUIRE_THROWS_WITH(bind(), Catch::Contains("stale"));
	con.Rollback();
}

TEST_CASE("CBO input contexts reject foreign stale and ambiguous CTE snapshots", "[cbo][cbo_input_contexts]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativeStatisticsProvider foreign(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 1)};
	provider.seeds = {1};
	auto expect_rejected = [&](OptimizationInputs inputs) {
		SearchEngine engine(memo, statistics, budget, provider);
		REQUIRE_THROWS(engine.Optimize(root, FrameworkRequest(), {}, SearchStageId(0), std::move(inputs)));
	};
	OptimizationInputs inputs;
	inputs.outer_statistics.push_back({FrameworkStatistics(foreign, root, 10, budget), nullptr, 1});
	expect_rejected(inputs);
	auto first = FrameworkStatistics(statistics, root, 10, budget);
	auto other = FrameworkStatistics(statistics, root, 20, budget);
	inputs = {};
	inputs.cte_statistics = {{TableIndex(7), first, first}, {TableIndex(7), other, other}};
	expect_rejected(inputs);
	inputs = {};
	inputs.outer_statistics = {{first, first, 1}};
	memo.InsertLogicalPlan(FrameworkProjection(3, 99));
	expect_rejected(inputs);
	con.Rollback();
}

TEST_CASE("CBO child statistics requests follow each selected prefix cost context",
          "[cbo][cbo_input_contexts][cbo_a53_dependencies]") {
	const auto reverse = GENERATE(false, true);
	const auto use_baseline = GENERATE(false, true);
	const auto pruning = GENERATE(false, true);
	CAPTURE(reverse, use_baseline, pruning);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root =
	    memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(FrameworkProjection(1, 10), FrameworkProjection(2, 20)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto groups = memo.GetChildGroups(expression);
	const idx_t first = reverse ? 1 : 0;
	const idx_t second = 1 - first;
	auto first_expression = memo.GetRepresentativeExpressionId(groups[first]);
	auto second_expression = memo.GetRepresentativeExpressionId(groups[second]);
	auto dummy = memo.GetChildGroups(first_expression)[0];
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto preceding = FrameworkParent(first_expression, 2, {dummy});
	preceding.cost.output.global_rows = preceding.cost.output.local_rows = 10;
	auto alternative = preceding;
	alternative.implementation = ImplementationId(3);
	alternative.physical_operator = PhysicalOperatorId(3);
	alternative.op = make_shared_ptr<TestPhysicalOperator>(alternative.physical_operator);
	alternative.cost.output.global_rows = alternative.cost.output.local_rows = 20;
	alternative.properties =
	    cbo::MakeFixtureProperties([](const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
		    DerivedProperties result;
		    static_cast<PlanProperties &>(result) = FrameworkRequest(true);
		    return result;
	    });
	auto with_statistics = [&](SearchCandidate &candidate, idx_t rows) {
		auto current = FrameworkStatistics(statistics, groups[first], rows, budget);
		auto baseline = FrameworkStatistics(statistics, groups[first], (30 - rows) * 10, budget);
		auto input = candidate.cost;
		auto derive = candidate.properties;
		auto implementation = candidate.implementation;
		candidate.pricing = cbo::MakeFixturePrice([=](const CostContext &plan, SearchBudget &, bool) {
			FinalizedCandidate result;
			result.implementation = implementation;
			result.properties = derive->Derive(plan.key->required, {});
			result.cost = input;
			result.statistics = PlanStatistics {current, baseline};
			return optional<FinalizedCandidate>(std::move(result));
		});
	};
	with_statistics(preceding, 10);
	with_statistics(alternative, 20);
	bool seen_ten = false;
	bool seen_twenty = false;
	auto following = FrameworkParent(second_expression, 4, {memo.GetChildGroups(second_expression)[0]});
	following.pricing = cbo::MakeFixturePrice([&](const CostContext &cost_context, SearchBudget &, bool) {
		const auto &key = *cost_context.key;
		REQUIRE(key.inputs.outer_statistics.size() == 1);
		auto &input = key.inputs.outer_statistics[0];
		REQUIRE(input.selected);
		REQUIRE(input.baseline);
		auto rows = input.selected->estimated_rows;
		CHECK(input.baseline->estimated_rows == (30 - rows) * 10);
		seen_ten = seen_ten || rows == 10;
		seen_twenty = seen_twenty || rows == 20;
		FinalizedCandidate result;
		result.implementation = ImplementationId(4);
		static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
		result.cost.operation = CostOperation::PROJECTION;
		result.cost.inputs.resize(1);
		result.cost.extra_cpu_work = use_baseline ? input.baseline->estimated_rows : rows;
		return optional<FinalizedCandidate>(std::move(result));
	});
	auto parent = FrameworkParent(expression, 5, groups);
	class DependentInputs final : public cbo::TypedPhysicalOperator<DependentInputs> {
	public:
		explicit DependentInputs(idx_t first) : TypedPhysicalOperator(PhysicalOperatorId(5)), first(first) {
		}
		bool AcceptsArity(idx_t arity) const override {
			return arity == 2;
		}
		vector<idx_t> ChildOptimizationOrder() const override {
			return {first, 1 - first};
		}
		void RefineInput(const cbo::InputRequestContext &ctx, ChildOptimizationRequest &request) const override {
			REQUIRE(ctx.selected.size() == 2);
			REQUIRE_FALSE(ctx.selected[ctx.slot]);
			if (ctx.slot == first) {
				REQUIRE_FALSE(ctx.selected[1 - first]);
				return;
			}
			const auto &producer = ctx.Producer(first);
			OptimizationInputs inputs = ctx.parent.inputs;
			inputs.outer_statistics.push_back({producer->statistics, producer->baseline_statistics, 1});
			request.inputs = std::move(inputs);
		}
		hash_t HashParameters() const override {
			return Hash(first);
		}
		bool Equals(const DependentInputs &other) const {
			return first == other.first;
		}

	private:
		const idx_t first;
	};
	parent.op = make_shared_ptr<DependentInputs>(first);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(dummy), 1, 0), preceding, alternative,
	                       following, parent};
	provider.seeds = {1, 2, 4, 5};
	SearchEngine engine(memo, statistics, budget, provider, pruning);
	auto seed = engine.CreateIncumbent(root, FrameworkRequest());
	REQUIRE(seed);
	auto seed_first = seed->children[first];
	auto seed_second = seed->children[second];
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(seen_ten);
	REQUIRE(seen_twenty);
	REQUIRE(result.best);
	const auto &context = engine.GetOptimizationContext(result.best->context);
	const auto &resources = context.key->environment.resources;
	// Price both prefixes independently. Baseline statistics reverse the cheapest continuation.
	NativeCostModel model;
	auto price = [&](const SearchCandidate &prefix, double work) {
		auto left = model.Estimate(prefix.cost, resources, {CostEstimate()});
		auto suffix = following.cost;
		suffix.extra_cpu_work = work;
		auto right = model.Estimate(suffix, resources, {CostEstimate()});
		return reverse ? model.Estimate(parent.cost, resources, {right, left})
		               : model.Estimate(parent.cost, resources, {left, right});
	};
	auto ten = price(preceding, use_baseline ? 200 : 10);
	auto twenty = price(alternative, use_baseline ? 100 : 20);
	REQUIRE(ten.feasible);
	REQUIRE(twenty.feasible);
	REQUIRE((twenty.total < ten.total) == use_baseline);
	CHECK(result.best->cost.total == MinValue(ten.total, twenty.total));
	CHECK(result.best->children[first]->implementation == (use_baseline ? alternative : preceding).implementation);
	bool retained_ten = false;
	bool retained_twenty = false;
	for (auto &cost : context.cost_contexts) {
		REQUIRE(cost->children.size() == 2);
		auto &selected = *cost->children[first];
		auto &dependent = *cost->children[second];
		REQUIRE(selected.key->group == groups[first]);
		REQUIRE(dependent.key->group == groups[second]);
		REQUIRE(dependent.key->inputs.outer_statistics.size() == 1);
		auto &input = dependent.key->inputs.outer_statistics[0];
		CHECK(input.selected == selected.statistics);
		CHECK(input.baseline == selected.baseline_statistics);
		auto expected = selected.statistics->estimated_rows;
		CHECK((expected == 10 || expected == 20));
		CHECK(input.baseline->estimated_rows == (30 - expected) * 10);
		CHECK(dependent.input.extra_cpu_work == (use_baseline ? (30 - expected) * 10 : expected));
		const auto &full = expected == 10 ? ten : twenty;
		if (cost->pruned) {
			REQUIRE(pruning);
			CheckPruningWitness(context, *cost, full);
		} else {
			CHECK(cost->cost.total == full.total);
		}
		retained_ten = retained_ten || expected == 10;
		retained_twenty = retained_twenty || expected == 20;
	}
	REQUIRE(retained_ten);
	REQUIRE(retained_twenty);
	CHECK(seed->children[first] == seed_first);
	CHECK(seed->children[second] == seed_second);
	CHECK(seed_first->statistics->estimated_rows == 10);
	CHECK(seed_first->baseline_statistics->estimated_rows == 200);
	CHECK(seed_second->key->inputs.outer_statistics[0].selected == seed_first->statistics);
	CHECK(seed_second->key->inputs.outer_statistics[0].baseline == seed_first->baseline_statistics);
	con.Rollback();
}

TEST_CASE("CBO resumes an interrupted implementation factory before publishing templates",
          "[cbo][cbo_implementation_jobs][cbo_implementation_resume]") {
	const idx_t prefix = GENERATE(0, 1, 2);
	const bool change_version = GENERATE(false, true);
	CAPTURE(prefix, change_version);
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto source = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 10000);
	FrameworkProvider provider(memo);
	for (idx_t id = 1; id <= 3; id++) {
		provider.candidates.push_back(FrameworkLeaf(source, id, 1));
	}
	idx_t calls = 0;
	provider.on_templates = [&]() {
		if (++calls == 1) {
			while (budget.GetRemainingWork() > prefix) {
				REQUIRE(budget.TryConsumeWork(SearchWork::GENERATE));
			}
		}
	};
	MemoSearch jobs(memo, budget, nullptr, &provider);
	jobs.Prepare();
	SearchScheduler scheduler(budget, 1000);
	jobs.ScheduleImplementation(scheduler, root);
	{
		SearchBudget::WorkScope stage(budget, 256, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
		REQUIRE(stage.IsSearchStopped());
		REQUIRE(memo.GetGroupExpressions(root).size() == 1);
	}
	if (change_version) {
		provider.version++;
		REQUIRE_THROWS_WITH(scheduler.ExecuteTasks(), Catch::Contains("Inputs changed during CBO implementation"));
		CHECK(memo.GetGroupExpressions(root).size() == 1);
		return;
	}
	auto before = budget.GetConsumedWork(SearchWork::GENERATE);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(budget.GetConsumedWork(SearchWork::GENERATE) - before == 3 - prefix);
	CHECK(calls == 2);
	auto members = memo.GetGroupExpressions(root);
	REQUIRE(members.size() == 4);
	for (idx_t i = 1; i < members.size(); i++) {
		CHECK(memo.GetPhysicalExpression(members[i]).implementation == PhysicalOperatorId(i));
	}
	CHECK(jobs.GetState(root) == MemoState::IMPLEMENTED);
}

TEST_CASE("CBO implementation jobs release each rule and count duplicates across batches",
          "[cbo][cbo_implementation_jobs][cbo_rule_batches]") {
	enum class Mode { NORMAL, LIMIT, MEMORY, CANCEL };
	const auto mode = GENERATE(Mode::NORMAL, Mode::LIMIT, Mode::MEMORY, Mode::CANCEL);
	CAPTURE(mode);
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 2000000);
	struct Provider : FrameworkProvider {
		Provider(const Memo &memo, Mode mode) : FrameworkProvider(memo), mode(mode) {
		}
		Mode mode;
		idx_t calls = 0;
		bool AppendImplementationTemplates(GroupExpressionId source, SearchBudget &work,
		                                   ImplementationTemplateCursor &cursor) override {
			REQUIRE(cursor.expressions.empty());
			CHECK(cursor.expressions.capacity() == 0);
			++calls;
			const auto count = mode == Mode::LIMIT ? ImplementationTemplate::MAX_TEMPLATES : 1;
			if (calls == 2) {
				CHECK(cursor.released == count);
				CHECK(memo.GetGroupExpressions(memo.GetExpressionGroup(source)).size() == 2);
				if (mode == Mode::MEMORY) {
					throw OutOfMemoryException("test rule memory failure");
				}
				if (mode == Mode::CANCEL) {
					throw InterruptException();
				}
			}
			PhysicalExpressionDescriptor physical;
			physical.origin = source;
			physical.implementation = PhysicalOperatorId(calls);
			physical.op = make_shared_ptr<TestPhysicalOperator>(physical.implementation);
			physical.implementation_version = version;
			for (idx_t i = 0; i < (calls == 1 ? count : 1); ++i) {
				cursor.CheckCapacity();
				REQUIRE(work.TryConsumeWork(SearchWork::GENERATE));
				cursor.expressions.push_back({physical, {}});
			}
			cursor.more_rules = calls == 1;
			return true;
		}
	} provider(memo, mode);
	MemoSearch jobs(memo, budget, nullptr, &provider);
	jobs.Prepare();
	SearchScheduler scheduler(budget, 1000);
	jobs.ScheduleImplementation(scheduler, root);
	if (mode == Mode::NORMAL) {
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
		CHECK(jobs.GetState(root) == MemoState::IMPLEMENTED);
		CHECK(memo.GetGroupExpressions(root).size() == 3);
	} else {
		if (mode == Mode::LIMIT) {
			REQUIRE_THROWS_WITH(scheduler.ExecuteTasks(), Catch::Contains("implementation template limit exceeded"));
			CHECK(budget.GetConsumedWork(SearchWork::GENERATE) == 100000);
		} else if (mode == Mode::MEMORY) {
			REQUIRE_THROWS_MATCHES(
			    scheduler.ExecuteTasks(), std::exception,
			    ExceptionMatches(ExceptionType::OUT_OF_MEMORY, Catch::Contains("test rule memory failure")));
		} else {
			REQUIRE_THROWS_MATCHES(scheduler.ExecuteTasks(), std::exception,
			                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("")));
		}
		CHECK(jobs.GetState(root) != MemoState::IMPLEMENTED);
		CHECK(memo.GetGroupExpressions(root).size() == 2);
	}
	CHECK(provider.calls == 2);
}

TEST_CASE("CBO native template cursor enumerates aggregate implementations one at a time",
          "[cbo][cbo_implementation_jobs][cbo_implementation_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	const bool grouped = GENERATE(false, true);
	parser.ParseQuery(grouped ? "SELECT i,count(*) FROM range(8) t(i) GROUP BY i" : "SELECT count(*) FROM range(8)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto source = memo.GetRepresentativeExpressionId(root);
	if (memo.GetOperatorSnapshot(source).GetOperator().type == LogicalOperatorType::LOGICAL_PROJECTION) {
		source = memo.GetRepresentativeExpressionId(memo.GetChildGroups(source).at(0));
	}
	REQUIRE(memo.GetOperatorSnapshot(source).GetOperator().type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	auto expected = CollectTemplatesForTest(provider, source, budget);
	REQUIRE(expected.complete);
	if (grouped) {
		REQUIRE(expected.expressions.size() > 1);
	} else {
		REQUIRE(expected.expressions.size() == 1);
		REQUIRE(expected.expressions[0].physical.op->TryCast<cbo::PhysicalUngroupedAggregate>());
	}
	CollectedTemplates cursor;
	for (idx_t i = 0; i < expected.expressions.size(); i++) {
		SearchBudget::WorkScope stage(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		const auto complete = AppendTemplatesForTest(provider, source, budget, cursor);
		CHECK(complete == (i + 1 == expected.expressions.size()));
		CHECK(stage.IsSearchStopped() == !complete);
		REQUIRE(cursor.expressions.size() == i + 1);
		auto &actual = cursor.expressions[i];
		auto &reference = expected.expressions[i];
		CHECK(actual.physical.origin == source);
		CHECK(actual.physical.implementation == reference.physical.implementation);
		CHECK(actual.physical.optimization_level == reference.physical.optimization_level);
		CHECK(actual.children == reference.children);
	}
	con.Rollback();
}

TEST_CASE("CBO implementation visits leaf templates within each stage budget",
          "[cbo][cbo_implementation_jobs][cbo_template_walk]") {
	DuckDB db(nullptr);
	Connection con(db);
	constexpr idx_t width = 65;
	for (idx_t slice : {10000, 1, 7}) {
		CAPTURE(slice);
		Memo memo;
		auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(1)));
		auto source = memo.GetRepresentativeExpressionId(root);
		FrameworkProvider provider(memo);
		for (idx_t i = 1; i <= width; i++) {
			provider.candidates.push_back(FrameworkLeaf(source, i, 1));
		}
		SearchBudget budget(*con.context, 10000);
		idx_t before = 0;
		provider.on_templates = [&]() {
			before = budget.GetConsumedWork(SearchWork::CONTEXT);
		};
		MemoSearch jobs(memo, budget, nullptr, &provider);
		jobs.Prepare();
		SearchScheduler scheduler(budget);
		jobs.ScheduleImplementation(scheduler, root);
		for (idx_t step = 0; step < 1024; step++) {
			const auto start = budget.GetConsumedWork();
			SearchBudget::WorkScope stage(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			auto result = scheduler.ExecuteTasks();
			REQUIRE(budget.GetConsumedWork() - start <= slice);
			if (result == SchedulerResult::COMPLETED) {
				break;
			}
			REQUIRE(stage.IsSearchStopped());
		}
		REQUIRE(jobs.GetState(root) == MemoState::IMPLEMENTED);
		CHECK(memo.GetGroupExpressions(root).size() == width + 1);
		CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - before == width);
	}
}

TEST_CASE("CBO group optimization resumes without revisiting obsolete physical templates",
          "[cbo][cbo_optimization_jobs][cbo_template_walk]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	const idx_t width = GENERATE(0, 65);
	CAPTURE(width);
	for (idx_t slice : {10000, 1, 7}) {
		CAPTURE(slice);
		Memo memo;
		auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(1)));
		auto source = memo.GetRepresentativeExpressionId(root);
		for (idx_t i = 1; i <= width; i++) {
			PhysicalExpressionDescriptor descriptor;
			descriptor.origin = source;
			descriptor.implementation = PhysicalOperatorId(i);
			descriptor.op = make_shared_ptr<TestPhysicalOperator>(descriptor.implementation);
			REQUIRE(memo.InsertPhysicalExpression(descriptor, {}));
		}
		memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(2)));
		REQUIRE(memo.GetGroupExpressions(root).size() == 1);
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		provider.candidates = {FrameworkLeaf(source, 1, 2), FrameworkLeaf(source, 2, 1)};
		idx_t before = 0;
		provider.on_templates = [&]() {
			before = budget.GetConsumedWork(SearchWork::CONTEXT);
		};
		vector<idx_t> visits;
		provider.on_enumerate = [&]() {
			visits.push_back(budget.GetConsumedWork(SearchWork::CONTEXT) - before);
		};
		SearchEngine engine(memo, statistics, budget, provider, false);
		SearchResult result;
		for (idx_t step = 0; step < 1024; step++) {
			const auto start = budget.GetConsumedWork();
			result = engine.OptimizeStages(root, FrameworkRequest(), {{SearchStageId(4), nullopt, slice}});
			REQUIRE(budget.GetConsumedWork() - start <= slice);
			if (result.outcome == SearchOutcome::COMPLETED) {
				break;
			}
			REQUIRE(result.outcome ==
			        (result.best ? SearchOutcome::STAGE_LIMIT_WITH_PLAN : SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN));
		}
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		CHECK(result.best->implementation == ImplementationId(2));
		REQUIRE_FALSE(visits.empty());
		// Publish and visit each current template once, regardless of the obsolete prefix.
		CHECK(visits.front() == 2 * provider.candidates.size());
		CHECK(engine.GetOptimizationContext(result.best->context).cost_contexts.size() == 2);
	}
	con.Rollback();
}

TEST_CASE("CBO implementation resumes wide logical and physical child lists",
          "[cbo][cbo_implementation_jobs][cbo_implementation_resume]") {
	const idx_t limit = GENERATE(1, 2, 32, 10000);
	CAPTURE(limit);
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	const idx_t width = 48;
	vector<unique_ptr<LogicalOperator>> inputs;
	for (idx_t i = 0; i < width; i++) {
		vector<unique_ptr<Expression>> columns;
		columns.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(int32_t(i))));
		auto project = make_uniq<LogicalProjection>(TableIndex(i + 1), std::move(columns));
		project->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		inputs.push_back(std::move(project));
	}
	auto plan =
	    make_uniq<LogicalSetOperation>(TableIndex(100), 1, std::move(inputs), LogicalOperatorType::LOGICAL_UNION, true);
	plan->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto source = memo.GetRepresentativeExpressionId(root);
	FrameworkProvider provider(memo);
	auto candidate = FrameworkLeaf(source, 1, 1);
	candidate.children = memo.GetChildGroups(source);
	provider.candidates.push_back(std::move(candidate));
	SearchBudget budget(*con.context, 100000);
	MemoSearch jobs(memo, budget, nullptr, &provider);
	jobs.Prepare();
	SearchScheduler scheduler(budget, 10000);
	jobs.ScheduleImplementation(scheduler, root);
	idx_t stops = 0;
	for (;;) {
		SearchBudget::WorkScope stage(budget, limit, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		auto start = budget.GetConsumedWork();
		auto result = scheduler.ExecuteTasks();
		CHECK(budget.GetConsumedWork() - start <= limit);
		if (result == SchedulerResult::COMPLETED) {
			break;
		}
		REQUIRE(stage.IsSearchStopped());
		REQUIRE(++stops < (limit <= 2 ? 8192 : 256));
	}
	CHECK((stops > 0) == (limit < 10000));
	CHECK(jobs.GetState(root) == MemoState::IMPLEMENTED);
	auto members = memo.GetGroupExpressions(root);
	REQUIRE(members.size() == 2);
	CHECK(memo.GetChildGroups(members.back()) == memo.GetChildGroups(source));
	CHECK(budget.GetConsumedWork(SearchWork::INSERT) == width + 2);
	for (auto child : memo.GetChildGroups(source)) {
		CHECK(jobs.GetState(child) == MemoState::IMPLEMENTED);
	}
}

namespace {
unique_ptr<LogicalProjection> FilterInputProjection(idx_t table) {
	vector<unique_ptr<Expression>> columns;
	columns.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
	auto plan = make_uniq<LogicalProjection>(TableIndex(table), std::move(columns));
	plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	plan->ResolveOperatorTypes();
	return plan;
}

GroupId InsertWideFilter(Memo &memo, idx_t width) {
	auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	filter->children.push_back(FilterInputProjection(1));
	filter->ResolveOperatorTypes();
	auto target = memo.InsertLogicalPlan(std::move(filter));
	auto root = memo.GetChildGroups(memo.GetRepresentativeExpressionId(target)).front();
	auto source = memo.GetRepresentativeExpressionId(root);
	for (idx_t i = 1; i < width; i++) {
		auto snapshot = NativeOperatorSnapshot::CaptureOperator(FilterInputProjection(i + 1));
		memo.InsertEquivalentExpression(root, std::move(snapshot.snapshot), memo.GetChildGroups(source));
	}
	return target;
}
} // namespace

static GroupId InsertImplementationUnion(Memo &memo, idx_t width) {
	vector<unique_ptr<LogicalOperator>> inputs;
	for (idx_t i = 0; i < width; i++) {
		inputs.push_back(FilterInputProjection(i + 1));
	}
	auto plan =
	    make_uniq<LogicalSetOperation>(TableIndex(100), 1, std::move(inputs), LogicalOperatorType::LOGICAL_UNION, true);
	plan->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto source = memo.GetRepresentativeExpressionId(root);
	auto children = memo.GetChildGroups(source);
	D_ASSERT(children.size() == width);
	for (idx_t i = 0; i < width; i++) {
		const auto child = memo.GetRepresentativeExpressionId(children[i]);
		for (idx_t j = 1; j < width; j++) {
			auto extra = NativeOperatorSnapshot::CaptureOperator(FilterInputProjection(j * width + i + 1));
			memo.InsertEquivalentExpression(children[i], std::move(extra.snapshot), memo.GetChildGroups(child));
		}
	}
	return root;
}

TEST_CASE("CBO empty exploration performs the same work with and without a local limit",
          "[cbo][cbo_exploration_jobs][cbo_empty_exploration]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto run = [&](optional<idx_t> limit) {
		Memo memo;
		auto root = memo.InsertLogicalPlan(FrameworkProjection(1, 42));
		SearchBudget budget(*con.context, 10000);
		MemoSearch jobs(memo, budget);
		jobs.Prepare();
		SearchScheduler scheduler(budget);
		SearchBudget::WorkScope stage(budget, limit, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		jobs.ScheduleExploration(scheduler, root);
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
		REQUIRE(jobs.GetState(root) == MemoState::EXPLORED);
		return budget.GetConsumedWork();
	};
	CHECK(run(nullopt) == run(10000));
}

TEST_CASE("CBO exploration without a rule registry rechecks children after a Memo revision",
          "[cbo][cbo_exploration_jobs][cbo_empty_exploration]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(FrameworkProjection(1, 42));
	auto source = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(source).at(0);
	SearchBudget budget(*con.context, 10000);
	MemoSearch jobs(memo, budget);
	jobs.Prepare();
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 10000, &events);
	jobs.ScheduleExploration(scheduler, root);
	bool waiting = false;
	for (idx_t i = 0; i < 100 && !waiting; i++) {
		SearchBudget::WorkScope stage(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
		for (auto &event : events) {
			waiting |= event.type == SearchEventType::YIELDED && event.key.type == SearchTaskType::EXPLORE_EXPRESSION &&
			           event.key.object == source.index;
		}
	}
	REQUIRE(waiting);
	REQUIRE(jobs.GetState(child) < MemoState::EXPLORED);
	auto version = memo.GetVersion();
	memo.InsertLogicalPlan(FrameworkProjection(3, 99));
	REQUIRE(memo.GetVersion() != version);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(jobs.GetState(child) == MemoState::EXPLORED);
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
}

TEST_CASE("CBO implementation revalidates partially scheduled dependencies after a Memo revision",
          "[cbo][cbo_implementation_jobs][cbo_impl_revision]") {
	enum class Change { MEMBER, UNRELATED, MERGE };
	const auto change = GENERATE(Change::MEMBER, Change::UNRELATED, Change::MERGE);
	enum class Cut { GROUP_EDGE, GROUP_CREATED, EXPRESSION_EDGE, EXPRESSION_CREATED, INSERTING, PUBLISHED };
	const auto cut = GENERATE(Cut::GROUP_EDGE, Cut::GROUP_CREATED, Cut::EXPRESSION_EDGE, Cut::EXPRESSION_CREATED,
	                          Cut::INSERTING, Cut::PUBLISHED);
	const bool group_cut = cut == Cut::GROUP_EDGE || cut == Cut::GROUP_CREATED;
	const bool linked = cut == Cut::GROUP_EDGE || cut == Cut::EXPRESSION_EDGE;
	const idx_t slice = GENERATE(1, 10000);
	CAPTURE(change, cut, slice);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = InsertImplementationUnion(memo, 3);
	const auto source = memo.GetRepresentativeExpressionId(root);
	auto children = memo.GetChildGroups(source);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession factory(*con.context, memo, statistics);
	MemoSearch jobs(memo, budget, nullptr, &factory);
	jobs.Prepare();
	SearchScheduler exploration(budget);
	jobs.ScheduleExploration(exploration, root);
	REQUIRE(exploration.ExecuteTasks() == SchedulerResult::COMPLETED);
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 10000, &events);
	jobs.ScheduleImplementation(scheduler, root);
	const auto parent = group_cut ? SearchTaskType::IMPLEMENT_GROUP : SearchTaskType::IMPLEMENT_EXPRESSION;
	const auto child = group_cut ? SearchTaskType::IMPLEMENT_EXPRESSION : SearchTaskType::IMPLEMENT_GROUP;
	const auto object = group_cut ? children.front().index : source.index;
	const auto first_member = memo.GetRepresentativeExpressionId(children.front());
	optional<GroupExpressionId> stale;
	bool stopped = false;
	idx_t edges = 0;
	for (idx_t i = 0; i < 2048 && !stopped; i++) {
		const auto before = events.size();
		const auto inserts = budget.GetConsumedWork(SearchWork::INSERT);
		SearchBudget::WorkScope stage(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
		if (cut == Cut::INSERTING || cut == Cut::PUBLISHED) {
			stale = memo.NextImplementation(first_member);
			if (cut == Cut::PUBLISHED) {
				stopped = bool(stale);
			} else if (budget.GetConsumedWork(SearchWork::INSERT) > inserts) {
				stopped = std::any_of(events.begin() + before, events.end(), [&](const SearchEvent &event) {
					return event.type == SearchEventType::STARTED &&
					       event.key.type == SearchTaskType::IMPLEMENT_TRANSFORM &&
					       event.key.object == first_member.index;
				});
				if (stopped) {
					REQUIRE_FALSE(stale);
				}
			}
			continue;
		}
		for (idx_t j = before; j < events.size(); j++) {
			const auto &event = events[j];
			if (event.type == SearchEventType::WAITING && event.key.type == parent && event.key.object == object) {
				edges++;
				stopped = linked && edges == 1;
			}
			if (!linked && edges == 1 && event.type == SearchEventType::CREATED && event.key.type == child) {
				stopped = true;
			}
		}
	}
	REQUIRE(stopped);
	if (cut != Cut::INSERTING && cut != Cut::PUBLISHED) {
		REQUIRE(edges == 1);
	}
	const auto revision = memo.GetRevision();
	const auto original = factory.GetVersion();
	if (change == Change::MEMBER) {
		auto extra = NativeOperatorSnapshot::CaptureOperator(FilterInputProjection(80));
		memo.InsertEquivalentExpression(children.front(), std::move(extra.snapshot), memo.GetChildGroups(first_member));
	} else if (change == Change::MERGE) {
		memo.MergeGroups(children.front(), children.back());
	} else {
		memo.InsertLogicalPlan(FilterInputProjection(80));
	}
	REQUIRE(memo.GetRevision() != revision);
	REQUIRE(factory.GetVersion() != original);
	if (stale) {
		REQUIRE_THROWS_WITH(memo.GetPhysicalExpression(*stale), Catch::Contains("Stale physical"));
		REQUIRE_FALSE(memo.NextImplementation(first_member));
	}
	auto result = SchedulerResult::BUDGET_EXHAUSTED;
	for (idx_t i = 0; i < 4096 && result != SchedulerResult::COMPLETED; i++) {
		auto before = budget.GetConsumedWork();
		SearchBudget::WorkScope stage(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		result = scheduler.ExecuteTasks();
		REQUIRE(budget.GetConsumedWork() - before <= slice);
	}
	REQUIRE(result == SchedulerResult::COMPLETED);
	if (stale) {
		REQUIRE_THROWS_WITH(memo.GetPhysicalExpression(*stale), Catch::Contains("Stale physical"));
		auto fresh = memo.NextImplementation(first_member);
		REQUIRE(fresh);
		CHECK(*fresh != *stale);
	}
	children.push_back(root);
	for (auto group : children) {
		group = memo.ResolveGroup(group);
		CAPTURE(group.index);
		REQUIRE(jobs.GetState(group) == MemoState::IMPLEMENTED);
		for (auto logical : memo.GetLogicalGroupExpressions(group)) {
			auto expected = CollectTemplatesForTest(factory, logical, budget);
			REQUIRE(expected.complete);
			REQUIRE_FALSE(expected.expressions.empty());
			for (auto physical : memo.GetGroupExpressions(group)) {
				if (memo.IsLogicalExpression(physical)) {
					continue;
				}
				const auto &descriptor = memo.GetPhysicalExpression(physical);
				if (descriptor.origin != logical) {
					continue;
				}
				REQUIRE(descriptor.implementation_version == factory.GetVersion());
				auto match =
				    std::find_if(expected.expressions.begin(), expected.expressions.end(), [&](const auto &entry) {
					    return entry.physical.implementation == descriptor.implementation &&
					           entry.children == memo.GetChildGroups(physical);
				    });
				REQUIRE(match != expected.expressions.end());
				expected.expressions.erase(match);
			}
			REQUIRE(expected.expressions.empty());
		}
	}
	con.Rollback();
}

TEST_CASE("CBO implementation links sibling dependencies in serial order across stage stops",
          "[cbo][cbo_implementation_jobs][cbo_impl_dependencies]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	vector<SearchEvent> expected;
	vector<idx_t> work;
	idx_t quota = 100000;
	const idx_t width = 5;
	for (idx_t slice : {100000, 1, 2, 7}) {
		CAPTURE(slice);
		Memo memo;
		auto root = InsertImplementationUnion(memo, width);
		auto children = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root));
		REQUIRE(children.size() == width);
		SearchBudget budget(*con.context, quota);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession factory(*con.context, memo, statistics);
		MemoSearch jobs(memo, budget, nullptr, &factory);
		jobs.Prepare();
		SearchScheduler exploration(budget);
		jobs.ScheduleExploration(exploration, root);
		REQUIRE(exploration.ExecuteTasks() == SchedulerResult::COMPLETED);
		vector<SearchEvent> events;
		SearchScheduler scheduler(budget, 10000, &events);
		jobs.ScheduleImplementation(scheduler, root);
		auto result = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t i = 0; i < 4096 && result != SchedulerResult::COMPLETED; i++) {
			auto before = budget.GetConsumedWork();
			SearchBudget::WorkScope stage(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			result = scheduler.ExecuteTasks();
			REQUIRE(budget.GetConsumedWork() - before <= slice);
		}
		REQUIRE(result == SchedulerResult::COMPLETED);
		CHECK(jobs.GetState(root) == MemoState::IMPLEMENTED);
		for (auto group : children) {
			CHECK(jobs.GetState(group) == MemoState::IMPLEMENTED);
			REQUIRE(memo.GetGroupExpressions(group).size() == 2 * width);
		}
		vector<idx_t> counts;
		for (auto kind : {SearchWork::SCHEDULE, SearchWork::DEPENDENCY, SearchWork::CONTEXT, SearchWork::GENERATE,
		                  SearchWork::INSERT}) {
			counts.push_back(budget.GetConsumedWork(kind));
		}
		// Resuming the same dispatch emits another STARTED event.
		events.erase(std::remove_if(events.begin(), events.end(),
		                            [](const SearchEvent &event) { return event.type == SearchEventType::STARTED; }),
		             events.end());
		if (expected.empty()) {
			expected = events;
			work = counts;
			quota = budget.GetConsumedWork();
		}
		CHECK(budget.GetConsumedWork() == quota);
		CHECK(counts == work);
		REQUIRE(events.size() == expected.size());
		for (idx_t i = 0; i < events.size(); i++) {
			CAPTURE(i);
			REQUIRE(events[i].type == expected[i].type);
			REQUIRE(events[i].key == expected[i].key);
			REQUIRE(events[i].task == expected[i].task);
			REQUIRE(events[i].dependency == expected[i].dependency);
			REQUIRE(events[i].state == expected[i].state);
		}
	}
	con.Rollback();
}

TEST_CASE("CBO implementation visits every group member across stage stops",
          "[cbo][cbo_implementation_jobs][cbo_implementation_resume]") {
	const bool native = GENERATE(false, true);
	const idx_t limit = GENERATE(1, 2, 32, 10000);
	CAPTURE(native, limit);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	const idx_t width = 48;
	auto target = InsertWideFilter(memo, width);
	auto root = memo.GetChildGroups(memo.GetRepresentativeExpressionId(target)).front();
	auto members = memo.GetLogicalGroupExpressions(root);
	REQUIRE(members.size() == width);
	FrameworkProvider provider(memo);
	for (auto member : members) {
		auto candidate = FrameworkLeaf(member, 1, 1);
		candidate.children = memo.GetChildGroups(member);
		provider.candidates.push_back(std::move(candidate));
	}
	SearchBudget budget(*con.context, 100000);
	const auto logical_count = memo.GetExpressionCount();
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession factory(*con.context, memo, statistics);
	PhysicalCandidateProvider &selected = native ? static_cast<PhysicalCandidateProvider &>(factory) : provider;
	MemoSearch jobs(memo, budget, nullptr, &selected);
	jobs.Prepare();
	SearchScheduler scheduler(budget, 10000);
	jobs.ScheduleImplementation(scheduler, native ? target : root);
	idx_t stops = 0;
	for (;;) {
		SearchBudget::WorkScope stage(budget, limit, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		const auto start = budget.GetConsumedWork();
		auto result = scheduler.ExecuteTasks();
		CHECK(budget.GetConsumedWork() - start <= limit);
		if (result == SchedulerResult::COMPLETED) {
			break;
		}
		REQUIRE(stage.IsSearchStopped());
		REQUIRE(++stops < (limit <= 2 ? 8192 : 256));
	}
	CHECK((stops > 0) == (limit < 10000));
	CHECK(jobs.GetState(root) == MemoState::IMPLEMENTED);
	auto complete = memo.GetGroupExpressions(root);
	REQUIRE(complete.size() == 2 * width);
	for (auto id : complete) {
		if (!memo.IsLogicalExpression(id)) {
			auto origin = memo.GetPhysicalExpression(id).origin;
			auto found = std::find(members.begin(), members.end(), origin);
			REQUIRE(found != members.end());
			members.erase(found);
		}
	}
	CHECK(members.empty());
	if (native) {
		CHECK(jobs.GetState(target) == MemoState::IMPLEMENTED);
		CHECK(memo.GetGroupExpressions(target).size() == 2);
		CHECK(budget.GetConsumedWork(SearchWork::GENERATE) == logical_count + width);
	}
	con.Rollback();
}

TEST_CASE("CBO checks staged inputs once per canonical group and ignores unrelated transforms",
          "[cbo][cbo_filter_capability][cbo_staged_sharing]") {
	const bool shared = GENERATE(false, true);
	const bool unrelated = GENERATE(false, true);
	const bool sliced = GENERATE(false, true);
	CAPTURE(shared, unrelated, sliced);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	constexpr idx_t parents = 12, members = 16;
	vector<GroupExpressionId> filters;
	GroupId group;
	for (idx_t i = 0; i < parents; ++i) {
		if (!shared || i == 0) {
			auto base = 1 + members * i;
			group = memo.InsertLogicalPlan(FilterInputProjection(base));
			auto source = memo.GetRepresentativeExpressionId(group);
			for (idx_t j = 1; j < members; ++j) {
				auto snapshot = NativeOperatorSnapshot::CaptureOperator(FilterInputProjection(base + j));
				memo.InsertEquivalentExpression(group, std::move(snapshot.snapshot), memo.GetChildGroups(source));
			}
		}
		auto predicate = BoundComparisonExpression::Bind(*con.context, ExpressionType::COMPARE_EQUAL,
		                                                 make_uniq<BoundConstantExpression>(Value::BIGINT(i)),
		                                                 make_uniq<BoundConstantExpression>(Value::BIGINT(i)));
		auto filter = make_uniq<LogicalFilter>(std::move(predicate));
		filter->children.push_back(memo.CopyRepresentativePlan(group));
		filter->ResolveOperatorTypes();
		auto snapshot = NativeOperatorSnapshot::CaptureOperator(std::move(filter));
		filters.push_back(memo.InsertGroupExpression(std::move(snapshot.snapshot), {group}).expression);
	}
	NativeRuleRegistry registry;
	for (auto rule : DefaultImplementationRules().Implementations()) {
		registry.RegisterImplementation(std::move(rule));
	}
	if (unrelated) {
		for (const auto &entry : DefaultImplementationRules().Implementations()) {
			if (entry.name != "CrossToProduct") {
				continue;
			}
			for (idx_t i = 0; i < 64; ++i) {
				auto extra = entry;
				extra.id = nullopt;
				extra.name = "unrelated_product_" + to_string(i);
				registry.RegisterImplementation(std::move(extra));
			}
		}
	}
	registry.Freeze();
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	SearchTaskProfile profile;
	PhysicalSearchSession provider(*con.context, memo, statistics, registry, profile);
	for (auto expression : filters) {
		CollectedTemplates cursor;
		bool done = false;
		for (idx_t i = 0; i < 64 && !done; ++i) {
			SearchBudget::WorkScope scope(budget, sliced ? 1 : 10000, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			done = AppendTemplatesForTest(provider, expression, budget, cursor);
			CHECK(scope.IsSearchStopped() == !done);
		}
		REQUIRE(done);
		REQUIRE(cursor.expressions.size() == 1);
	}
	const auto &counts = profile.implementations;
	const auto groups = shared ? 1 : parents;
	CHECK(counts.rules == 2 * parents);
	CHECK(counts.members == groups * members);
	CHECK(counts.outputs == parents);
	CHECK(counts.peak_groups == groups);
	CHECK(counts.peak_batch == 1);
	CHECK(budget.GetConsumedWork(SearchWork::GENERATE) == parents + groups * members);
	CHECK(profile.seeds.rules == 0);
	con.Rollback();
}

TEST_CASE("CBO physical templates isolate repeated requests by stage and environment", "[cbo][cbo_seed_template]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(FrameworkProjection(1, 42));
	auto source = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	auto batch = CollectTemplatesForTest(provider, source, budget);
	REQUIRE(batch.complete);
	REQUIRE_FALSE(batch.expressions.empty());
	auto &entry = batch.expressions.front();
	auto physical = memo.InsertPhysicalExpression(std::move(entry.physical), std::move(entry.children));
	REQUIRE(physical);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEnvironment environment;
	RequestCursor cursor;
	auto prepare = [&]() {
		auto start = budget.GetConsumedWork();
		auto result = provider.PrepareCandidate(physical->expression, required, environment, budget, cursor);
		REQUIRE(result.complete);
		REQUIRE(result.candidates.size() == 1);
		REQUIRE(result.candidates[0].children.size() == 1);
		result.candidates[0].children.clear();
		return budget.GetConsumedWork() - start;
	};
	prepare();
	auto full = prepare();
	auto reused = prepare();
	CHECK(reused < full);
	cursor.stage++;
	CHECK(prepare() > reused);
	CHECK(prepare() == reused);
	environment.executions++;
	CHECK(prepare() > reused);
	SearchBudget::WorkScope stage(budget, 10000, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
	CHECK(prepare() > reused);
	con.Rollback();
}

TEST_CASE("CBO repeated seed requests isolate copies and invalidate on input changes", "[cbo][cbo_seed_template]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	SearchTaskProfile profile;
	PhysicalSearchSession provider(*con.context, memo, statistics, DefaultImplementationRules(), profile);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEnvironment environment;
	auto get = [&]() {
		return provider.GetSeedCandidates(root, required, environment, budget);
	};
	REQUIRE(get().size() == 1);
	auto seeds = get();
	REQUIRE(seeds.size() == 1);
	const auto id = seeds[0].implementation;
	const auto rules = profile.seeds.rules;
	REQUIRE(rules > 0);
	seeds[0].children.push_back(root);
	auto copy = get();
	REQUIRE(copy.size() == 1);
	CHECK(copy[0].children.empty());
	CHECK(copy[0].implementation == id);
	CHECK(profile.seeds.rules == rules);
	environment.executions = 2;
	REQUIRE(get().size() == 1);
	CHECK(profile.seeds.rules > rules);
	const auto changed = profile.seeds.rules;
	memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(make_uniq<LogicalDummyScan>(TableIndex(1)),
	                                                      make_uniq<LogicalDummyScan>(TableIndex(2))));
	REQUIRE(get().size() == 1);
	CHECK(profile.seeds.rules > changed);
	con.Rollback();
}

TEST_CASE("CBO staged input checks discard a negative result when the scan group is merged",
          "[cbo][cbo_filter_capability][cbo_staged_sharing]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	TableFunction function("staged_input", vector<LogicalType> {}, nullptr);
	function.get_staged_filter = [](ClientContext &, const LogicalGet &, const vector<unique_ptr<Expression>> &,
	                                const vector<idx_t> &,
	                                shared_ptr<TableFunctionInfo> &) -> shared_ptr<const TableScanPlan> {
		return nullptr;
	};
	auto get = make_uniq<LogicalGet>(TableIndex(1), BoundTableFunction(function), cow_ptr<FunctionData>(),
	                                 vector<LogicalType> {LogicalType::INTEGER}, vector<Identifier> {"v"});
	get->AddColumnId(0);
	auto wrap = [](unique_ptr<LogicalOperator> child, bool value) {
		auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(value)));
		filter->children.push_back(std::move(child));
		filter->ResolveOperatorTypes();
		return filter;
	};
	get->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(wrap(wrap(std::move(get), true), false));
	auto target = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(target).at(0);
	auto leaf = memo.GetChildGroups(memo.GetRepresentativeExpressionId(child)).at(0);
	if (GENERATE(true, false)) {
		auto alternate = NativeOperatorSnapshot::CaptureOperator(wrap(memo.CopyRepresentativePlan(leaf), false));
		auto denied = memo.InsertGroupExpression(std::move(alternate.snapshot), {leaf}).expression;
		NativeRuleRegistry rules;
		for (auto rule : DefaultImplementationRules().Implementations()) {
			if (rule.name == "FilterToStagedFilter") {
				rule.first_input = [](const LogicalOperator &parent, const LogicalOperator &) {
					return parent.Cast<LogicalFilter>()
					    .expressions.at(0)
					    ->Cast<BoundConstantExpression>()
					    .GetValue()
					    .GetValue<bool>();
				};
			}
			rules.RegisterImplementation(std::move(rule));
		}
		rules.Freeze();
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		SearchTaskProfile profile;
		PhysicalSearchSession restricted(*con.context, memo, statistics, rules, profile);
		auto allowed = memo.GetRepresentativeExpressionId(child);
		for (auto origin : {denied, allowed, denied, allowed}) {
			auto batch = CollectTemplatesForTest(restricted, origin, budget);
			REQUIRE(batch.complete);
			CHECK(batch.expressions.size() == (origin == allowed ? 2 : 1));
		}
		CHECK(profile.implementations.members == 1);
		con.Rollback();
		return;
	}
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	SearchTaskProfile profile;
	PhysicalSearchSession provider(*con.context, memo, statistics, DefaultImplementationRules(), profile);
	auto check = [&](idx_t expected) {
		auto batch = CollectTemplatesForTest(provider, target, budget);
		REQUIRE(batch.complete);
		CHECK(batch.expressions.size() == expected);
	};
	check(1);
	check(1);
	CHECK(profile.implementations.members == 1);
	memo.MergeGroups(child, leaf);
	check(2);
	check(2);
	CHECK(profile.implementations.members == 2);
	CHECK(profile.implementations.peak_groups == 1);
	con.Rollback();
}

TEST_CASE("CBO staged inputs keep only verified progress when a cursor is cancelled",
          "[cbo][cbo_staged_sharing][cbo_filter_capability]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	const idx_t width = 24;
	auto root = InsertWideFilter(memo, width);
	auto source = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	SearchTaskProfile profile;
	PhysicalSearchSession provider(*con.context, memo, statistics, DefaultImplementationRules(), profile);
	{
		CollectedTemplates cursor;
		{
			SearchBudget::WorkScope scope(budget, 6, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			REQUIRE_FALSE(AppendTemplatesForTest(provider, source, budget, cursor));
			REQUIRE(scope.IsSearchStopped());
		}
		CHECK(profile.implementations.members == 5);
		con.Interrupt();
		REQUIRE_THROWS_MATCHES(AppendTemplatesForTest(provider, source, budget, cursor), std::exception,
		                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("")));
		con.context->ClearInterrupt();
		CHECK(profile.implementations.members == 5);
	}
	auto result = CollectTemplatesForTest(provider, source, budget);
	REQUIRE(result.complete);
	REQUIRE(result.expressions.size() == 1);
	CHECK(profile.implementations.members == width);
	CHECK(profile.implementations.outputs == 2);
	con.Rollback();
}

TEST_CASE("CBO filter preparation shares input capability checks until the Memo changes",
          "[cbo][cbo_implementation_jobs][cbo_filter_capability]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	const idx_t width = 48;
	auto root = InsertWideFilter(memo, width);
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto input = memo.GetChildGroups(expression).at(0);
	auto source = memo.GetRepresentativeExpressionId(input);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	auto add_templates = [&](GroupExpressionId origin) {
		for (idx_t i = 0; i < 65; i++) {
			PhysicalExpressionDescriptor descriptor;
			descriptor.origin = origin;
			descriptor.implementation = PhysicalOperatorId(i);
			descriptor.op = make_shared_ptr<TestPhysicalOperator>(descriptor.implementation);
			REQUIRE(memo.InsertPhysicalExpression(descriptor, memo.GetChildGroups(origin)));
		}
	};
	add_templates(source);
	auto check = [&](GroupId target, idx_t members, idx_t count, idx_t skipped) {
		CAPTURE(members, count);
		auto filter = memo.GetRepresentativeExpressionId(target);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(target, budget);
		auto before = budget.GetConsumedWork(SearchWork::GENERATE);
		auto context = budget.GetConsumedWork(SearchWork::CONTEXT);
		auto templates = CollectTemplatesForTest(provider, filter, budget);
		REQUIRE(templates.complete);
		CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - context == skipped);
		REQUIRE(templates.expressions.size() == count);
		CHECK(budget.GetConsumedWork(SearchWork::GENERATE) - before == members + count);
		for (auto &entry : templates.expressions) {
			auto physical = memo.InsertPhysicalExpression(std::move(entry.physical), std::move(entry.children));
			REQUIRE(physical);
			SearchBudget::WorkScope stage(budget, 32, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			auto batch = provider.PrepareCandidate(physical->expression, required, {}, budget);
			CHECK(batch.complete);
			REQUIRE(batch.candidates.size() == 1);
			CHECK(batch.candidates.front().physical_expression == physical->expression);
		}
		SearchBudget::WorkScope stage(budget, count, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		auto repeated = CollectTemplatesForTest(provider, filter, budget);
		CHECK(repeated.complete);
		CHECK(repeated.expressions.size() == count);
	};
	CollectedTemplates cursor;
	auto resume = [&](idx_t limit, bool complete) {
		SearchBudget::WorkScope stage(budget, limit, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(AppendTemplatesForTest(provider, expression, budget, cursor) == complete);
		REQUIRE(cursor.expressions.size() == 1);
	};
	resume(13, false);
	resume(width + 1 - 13 + 7, false);
	CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) == 7);
	resume(59, true);
	CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) == 65);
	CHECK(budget.GetConsumedWork(SearchWork::GENERATE) == width + 1);
	check(root, 0, 1, 0);
	auto version = provider.GetVersion();
	auto extra = NativeOperatorSnapshot::CaptureOperator(FilterInputProjection(width + 1));
	memo.InsertEquivalentExpression(input, std::move(extra.snapshot), memo.GetChildGroups(source));
	REQUIRE(provider.GetVersion() != version);
	check(root, width + 1, 1, 65);

	TableFunction function("staged_input", vector<LogicalType> {}, nullptr);
	function.get_staged_filter = [](ClientContext &, const LogicalGet &, const vector<unique_ptr<Expression>> &,
	                                const vector<idx_t> &,
	                                shared_ptr<TableFunctionInfo> &) -> shared_ptr<const TableScanPlan> {
		return nullptr;
	};
	auto get = make_uniq<LogicalGet>(TableIndex(width + 2), BoundTableFunction(function), cow_ptr<FunctionData>(),
	                                 vector<LogicalType> {LogicalType::INTEGER}, vector<Identifier> {"v"});
	get->AddColumnId(0);
	get->ResolveOperatorTypes();
	auto staged = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	staged->children.push_back(std::move(get));
	staged->ResolveOperatorTypes();
	auto staged_root = memo.InsertLogicalPlan(std::move(staged));
	add_templates(
	    memo.GetRepresentativeExpressionId(memo.GetChildGroups(memo.GetRepresentativeExpressionId(staged_root))[0]));
	check(staged_root, 1, 2, 0);
	con.Rollback();
}

TEST_CASE("CBO implementation closure precedes parent request preparation", "[cbo][cbo_implementation_jobs]") {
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
	auto child_expression = memo.GetRepresentativeExpressionId(child);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto parent = FrameworkLeaf(expression, 4, 1);
	parent.children = {child};
	parent.cost.operation = CostOperation::PROJECTION;
	parent.cost.inputs = {CostRelation()};
	parent.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
	provider.candidates = {FrameworkLeaf(child_expression, 1, 2), FrameworkLeaf(child_expression, 2, 6), parent};
	provider.seeds = {1, 4};
	bool preparation_saw_child_closure = true;
	provider.on_enumerate = [&]() {
		bool saw_second_implementation = false;
		for (auto id : memo.GetGroupExpressions(child)) {
			if (!memo.IsLogicalExpression(id)) {
				saw_second_implementation |= memo.GetPhysicalExpression(id).implementation == PhysicalOperatorId(2);
			}
		}
		preparation_saw_child_closure &= saw_second_implementation;
	};
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	REQUIRE(result.best->IsExecutable());
	REQUIRE(preparation_saw_child_closure);
	con.Rollback();
}

namespace {
class ImplementationEpochProvider : public PhysicalSearchSession {
public:
	ImplementationEpochProvider(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics,
	                            bool exhaust)
	    : PhysicalSearchSession(context, memo, statistics), memo(memo), initial_version(memo.GetVersion()),
	      exhaust(exhaust) {
	}
	vector<SearchCandidate> GetSeedCandidates(GroupId group, const RequiredProperties &required,
	                                          const SearchEnvironment &environment, SearchBudget &budget,
	                                          optional_ptr<const cbo::PhysicalBinding> previous = nullptr) override {
		seed_versions[group.index].push_back(memo.GetVersion());
		return PhysicalSearchSession::GetSeedCandidates(group, required, environment, budget, previous);
	}

	SearchCandidateBatch PrepareCandidate(GroupExpressionId physical, const RequiredProperties &required,
	                                      const SearchEnvironment &environment, SearchBudget &budget,
	                                      optional_ptr<RequestCursor> cursor = nullptr) override {
		prepared[memo.GetPhysicalExpression(physical).origin.index]++;
		prepared_physical.insert(physical.index);
		return PhysicalSearchSession::PrepareCandidate(physical, required, environment, budget, cursor);
	}

	unordered_map<idx_t, idx_t> prepared;
	unordered_set<idx_t> prepared_physical;
	unordered_map<idx_t, vector<idx_t>> seed_versions;

	bool AppendImplementationTemplates(GroupExpressionId expression, SearchBudget &budget,
	                                   ImplementationTemplateCursor &cursor) override {
		if (exhaust && memo.GetVersion() != initial_version) {
			while (budget.TryConsumeWork(SearchWork::CONTEXT)) {
			}
		}
		return PhysicalSearchSession::AppendImplementationTemplates(expression, budget, cursor);
	}

private:
	const Memo &memo;
	idx_t initial_version;
	bool exhaust;
};
} // namespace

TEST_CASE("CBO implementation walks a template once when its original input slots are guaranteed",
          "[cbo][cbo_implementation_jobs][cbo_template_walk][cbo_original_inputs]") {
	const bool original = GENERATE(true, false);
	CAPTURE(original);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT * FROM range(32) a(i) JOIN range(7) b(j) ON i = j");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan->children.at(0)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession factory(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = factory.GetOutputColumns(root, budget);
	FrameworkProvider provider(memo);
	provider.candidates = factory.GetSeedCandidates(root, required, {}, budget);
	REQUIRE(provider.candidates.size() == 1);
	auto &candidate = provider.candidates.front();
	REQUIRE(candidate.children.size() == 2);
	REQUIRE(candidate.op->RequiresOriginalInputs());
	if (!original) {
		candidate.op = make_shared_ptr<TestPhysicalOperator>(candidate.physical_operator);
		std::swap(candidate.children[0], candidate.children[1]);
	}
	idx_t before = 0;
	provider.on_templates = [&]() {
		before = budget.GetConsumedWork(SearchWork::CONTEXT);
	};
	MemoSearch jobs(memo, budget, nullptr, &provider);
	jobs.Prepare();
	SearchScheduler scheduler(budget);
	jobs.ScheduleImplementation(scheduler, root);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(jobs.GetState(root) == MemoState::IMPLEMENTED);
	auto physical = memo.NextImplementation(candidate.expression, {});
	REQUIRE(physical);
	CHECK(memo.GetChildGroups(*physical) == candidate.children);
	CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - before == (original ? 1 : candidate.children.size()));
	con.Rollback();
}

TEST_CASE("CBO reuses prepared joins without suppressing other implementations",
          "[cbo][cbo_implementation_jobs][cbo_comparison_seed]") {
	const bool equality = GENERATE(false, true);
	const bool product = !equality && GENERATE(false, true);
	const bool routed = GENERATE(false, true);
	const bool pruning = GENERATE(false, true);
	CAPTURE(equality, product, routed, pruning);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	const string comparison = equality ? "=" : "<>";
	parser.ParseQuery(product ? "SELECT * FROM range(32) a(i) CROSS JOIN range(7) b(j)"
	                          : "SELECT * FROM range(32) a(i) JOIN range(7) b(j) ON i " + comparison + " j");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE(planner.plan->children.at(0)->type ==
	        (product ? LogicalOperatorType::LOGICAL_CROSS_PRODUCT : LogicalOperatorType::LOGICAL_COMPARISON_JOIN));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan->children[0]));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	ImplementationEpochProvider provider(*con.context, memo, statistics, false);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	required.single_source = routed;
	SearchEngine engine(memo, statistics, budget, provider, pruning);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	auto &context = engine.GetOptimizationContext(result.best->context);
	REQUIRE(context.seed_plan);
	auto &seed = *context.seed_plan;
	auto hash = equality && !routed;
	CHECK(seed.input.operation == (hash ? CostOperation::HASH_JOIN : CostOperation::NESTED_LOOP_JOIN));
	CHECK(provider.prepared_physical.count(seed.physical_expression.index) == (routed ? 1 : 0));
	bool loop = false;
	for (auto &cost : context.cost_contexts) {
		loop |= cost->input.operation == CostOperation::NESTED_LOOP_JOIN && cost->optimization_request == 0;
	}
	CHECK(loop);
	con.Rollback();
}

TEST_CASE("CBO reuses ordinary aggregate preparation and still prices competing grouping methods",
          "[cbo][cbo_implementation_jobs][cbo_aggregate_seed]") {
	const bool grouped = GENERATE(false, true);
	const bool routed = GENERATE(false, true);
	const bool pruning = GENERATE(false, true);
	CAPTURE(grouped, routed, pruning);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE items AS SELECT (i%4)::TINYINT k FROM range(1000) t(i)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(grouped ? "SELECT k, count(*) FROM items GROUP BY k" : "SELECT count(*) FROM items");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE(planner.plan->children.at(0)->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan->children[0]));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	ImplementationEpochProvider provider(*con.context, memo, statistics, false);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	required.single_source = routed;
	SearchEngine engine(memo, statistics, budget, provider, pruning);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	auto &context = engine.GetOptimizationContext(result.best->context);
	REQUIRE(context.seed_plan);
	auto &seed = *context.seed_plan;
	CHECK(provider.prepared_physical.count(seed.physical_expression.index) == (routed ? 1 : 0));
	if (grouped) {
		bool hash = false;
		bool perfect = false;
		for (auto &cost : context.cost_contexts) {
			if (cost->IsExecutable()) {
				hash |= cost->input.operation == CostOperation::HASH_AGGREGATE;
				perfect |= cost->input.operation == CostOperation::PERFECT_HASH_AGGREGATE;
			}
		}
		CHECK(hash);
		CHECK(perfect);
	} else {
		CHECK(seed.input.operation == CostOperation::UNGROUPED_AGGREGATE);
	}
	con.Rollback();
}

TEST_CASE("CBO reuses ordinary scan, unary and union seeds but prepares source-routed templates independently",
          "[cbo][cbo_implementation_jobs][cbo_filter_seed]") {
	const bool routed = GENERATE(false, true);
	const bool pruning = GENERATE(false, true);
	const bool ordered = !routed && GENERATE(false, true);
	const bool union_all = !routed && !ordered && GENERATE(false, true);
	CAPTURE(routed, pruning, ordered, union_all);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	string sql = "SELECT i + 1 FROM range(32) t(i) WHERE i > 7";
	if (union_all) {
		sql += " UNION ALL SELECT i FROM range(5) t(i)";
	}
	parser.ParseQuery(ordered ? sql + " ORDER BY 1 LIMIT 5" : sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	ImplementationEpochProvider provider(*con.context, memo, statistics, false);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	required.single_source = routed;
	SearchEngine engine(memo, statistics, budget, provider, pruning);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	auto group = root;
	auto selected = result.best;
	vector<LogicalOperatorType> types;
	if (union_all) {
		types.push_back(LogicalOperatorType::LOGICAL_UNION);
	}
	if (ordered) {
		types.push_back(LogicalOperatorType::LOGICAL_LIMIT);
		types.push_back(LogicalOperatorType::LOGICAL_ORDER_BY);
	}
	types.insert(types.end(), {LogicalOperatorType::LOGICAL_PROJECTION, LogicalOperatorType::LOGICAL_FILTER,
	                           LogicalOperatorType::LOGICAL_GET});
	for (auto type : types) {
		auto expression = memo.GetRepresentativeExpressionId(group);
		REQUIRE(memo.GetOperatorSnapshot(expression).GetOperator().type == type);
		CAPTURE(type);
		CHECK(provider.prepared[expression.index] == (routed ? 1 : 0));
		const auto &context = engine.GetOptimizationContext(selected->context);
		REQUIRE(context.seed_plan);
		if (!routed) {
			auto &seed = *context.seed_plan;
			idx_t prices = 0;
			for (auto &cost : context.cost_contexts) {
				if (cost->physical_expression == seed.physical_expression && cost->children == seed.children &&
				    cost->optimization_request == seed.optimization_request) {
					prices++;
				}
			}
			CHECK(prices == 1);
		}
		if (type == LogicalOperatorType::LOGICAL_GET) {
			CHECK(selected->children.empty());
			break;
		}
		selected = selected->children.at(0);
		group = memo.GetChildGroups(expression).at(0);
	}
	CHECK(result.best->optimization_request == 0);
	con.Rollback();
}

TEST_CASE("CBO prices a late projection against its original tree through single-unit stages",
          "[cbo][cbo_stage_sequence][cbo_dispatch_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	auto projection = [](idx_t table, unique_ptr<LogicalOperator> child) {
		vector<unique_ptr<Expression>> values;
		values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
		auto plan = make_uniq<LogicalProjection>(TableIndex(table), std::move(values));
		plan->children.push_back(std::move(child));
		plan->ResolveOperatorTypes();
		return plan;
	};
	auto run = [&](idx_t slice, bool pruning) {
		CAPTURE(slice, pruning);
		Memo memo;
		auto root = memo.InsertLogicalPlan(projection(2, projection(1, make_uniq<LogicalDummyScan>(TableIndex(0)))));
		auto original = memo.GetRepresentativeExpressionId(root);
		NativeRuleRegistry registry;
		NativeRuleDefinition rule;
		rule.name = "late_constant_projection";
		rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
		auto dummy = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_DUMMY_SCAN);
		auto inner = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION, {dummy});
		rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION, {inner});
		rule.legal = [](const MemoBinding &, NativeRuleContext &) {
			return true;
		};
		rule.generate = [&](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
			auto plan = projection(3, make_uniq<LogicalDummyScan>(TableIndex(0)));
			emit.EmitCandidate(NativeOperatorSnapshot::CaptureOperator(std::move(plan)).snapshot,
			                   context.memo.GetChildGroups(binding.children[0].expression));
		};
		registry.RegisterRule(std::move(rule));
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		SearchEngine engine(memo, statistics, budget, provider, pruning, 10000, &rules, true);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto seed = engine.CreateIncumbent(root, required);
		REQUIRE(seed);
		REQUIRE(seed->expression == original);
		SearchResult result;
		for (idx_t attempt = 0; attempt < 1024; attempt++) {
			auto before = budget.GetConsumedWork();
			result = engine.OptimizeStages(root, required, {{SearchStageId(0), nullopt, slice}});
			REQUIRE(budget.GetConsumedWork() - before <= slice);
			REQUIRE(result.best);
			REQUIRE(result.best->IsExecutable());
			REQUIRE(result.best->key->statistics == statistics.GetVersion());
			if (result.outcome == SearchOutcome::COMPLETED) {
				break;
			}
			REQUIRE(result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
		}
		CAPTURE(budget.GetConsumedWork(), budget.GetConsumedWork(SearchWork::SCHEDULE),
		        budget.GetConsumedWork(SearchWork::MATCH), budget.GetConsumedWork(SearchWork::GENERATE),
		        budget.GetConsumedWork(SearchWork::INSERT), budget.GetConsumedWork(SearchWork::CONTEXT),
		        budget.GetConsumedWork(SearchWork::DEPENDENCY));
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(rules.GetCandidateRecords().size() == 1);
		REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 2);
		REQUIRE(result.best->expression == rules.GetCandidateRecords().front().insertion.expression);
		REQUIRE(result.best->cost.total < seed->cost.total);
		REQUIRE(engine.GetMemoState(root) >= MemoState::IMPLEMENTED);
		auto &context = engine.GetOptimizationContext(result.best->context);
		REQUIRE(context.state == OptimizationContextState::OPTIMIZED);
		if (!pruning) {
			bool priced_original = false;
			bool priced_late = false;
			for (auto &cost : context.cost_contexts) {
				if (cost->IsExecutable()) {
					priced_original |= cost->expression == original;
					priced_late |= cost->expression == result.best->expression;
					CHECK(cost->cost.total >= result.best->cost.total);
				}
			}
			CHECK(priced_original);
			CHECK(priced_late);
		}
		return result.best->cost.total;
	};
	auto expected = run(10000, false);
	for (bool pruning : {false, true}) {
		for (idx_t slice : {1, 2, 7, 17}) {
			CHECK(run(slice, pruning) == expected);
		}
	}
	con.Rollback();
}

TEST_CASE("CBO main job rebinds native root statistics after exploration", "[cbo][cbo_implementation_jobs]") {
	const auto exhaust = GENERATE(false, true);
	const auto staged = GENERATE(false, true);
	const auto timed = staged && GENERATE(false, true);
	const auto pruning = GENERATE(false, true);
	CAPTURE(exhaust, staged, timed, pruning);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
	auto plan = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
	plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto root = memo.InsertLogicalPlan(std::move(plan));
	NativeRuleRegistry registry;
	NativeRuleDefinition rule;
	rule.name = "root_binding_alternative";
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                  {MemoPattern::CreateGroupPattern()});
	rule.legal = [root](const MemoBinding &binding, NativeRuleContext &context) {
		return binding.group == root && context.memo.GetLogicalGroupExpressions(root).size() == 1;
	};
	rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
		auto plan = make_uniq<LogicalProjection>(TableIndex(99), std::move(expressions));
		plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		plan->ResolveOperatorTypes();
		emit.EmitCandidate(NativeOperatorSnapshot::CaptureOperator(std::move(plan)).snapshot,
		                   context.memo.GetChildGroups(binding.expression));
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	ImplementationEpochProvider provider(*con.context, memo, statistics, exhaust);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	SearchEngine engine(memo, statistics, budget, provider, pruning, 100000, &rules);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto initial = engine.CreateIncumbent(root, required);
	REQUIRE(initial);
	auto original_version = initial->key->statistics;
	const auto before = memo.GetVersion();
	vector<SearchStage> stages;
	if (staged) {
		stages.push_back({SearchStageId(0), vector<RuleId> {}});
	}
	const auto last = SearchStageId(staged ? 1 : 0);
	stages.push_back({last});
	if (timed) {
		stages.back().time_limit_ms = 60000;
	}
	auto result = engine.OptimizeStages(root, required, stages);
	vector<idx_t> expected {before};
	if (timed) {
		expected.push_back(before);
	}
	expected.push_back(memo.GetVersion());
	CHECK(provider.seed_versions.at(root.index) == expected);
	REQUIRE(result.outcome == (exhaust ? SearchOutcome::BUDGET_WITH_PLAN : SearchOutcome::COMPLETED));
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 2);
	REQUIRE(result.best);
	REQUIRE(result.best->IsExecutable());
	REQUIRE(result.best->key->statistics == statistics.GetVersion());
	REQUIRE_FALSE(result.best->key->statistics == original_version);
	REQUIRE(initial->key->statistics == original_version);
	REQUIRE(result.best->statistics->version == result.best->key->statistics);
	REQUIRE(result.best->baseline_statistics->version == result.best->key->statistics);
	if (!exhaust) {
		REQUIRE(engine.GetMemoState(root) >= MemoState::IMPLEMENTED);
		const auto representative = memo.GetRepresentativeExpressionId(root);
		for (const auto member : memo.GetLogicalGroupExpressions(root)) {
			CHECK(provider.prepared[member.index] == (member == representative ? 0 : 1));
		}
		auto used = budget.GetConsumedWork();
		auto repeated = engine.Optimize(root, required, {}, last);
		REQUIRE(repeated.outcome == SearchOutcome::COMPLETED);
		REQUIRE(budget.GetConsumedWork() == used);
	}
	con.Rollback();
}

TEST_CASE("CBO implementation rejects physical factory changes during its closure", "[cbo][cbo_implementation_jobs]") {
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
	provider.on_templates = [&]() {
		provider.version++;
	};
	SearchEngine engine(memo, statistics, budget, provider);
	REQUIRE_THROWS(engine.Optimize(root, FrameworkRequest()));
	REQUIRE_THROWS(engine.Optimize(root, FrameworkRequest()));
	con.Rollback();
}

TEST_CASE("CBO optimization prices higher levels before damping to low", "[cbo][cbo_optimization_jobs]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(expression, 1, 4), FrameworkLeaf(expression, 2, 2),
	                       FrameworkLeaf(expression, 9, 20)};
	provider.seeds = {9};
	provider.SetLevel(2, OptimizationLevel::HIGH);
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best->implementation == ImplementationId(2));
	vector<idx_t> priced;
	for (auto &cost : engine.GetOptimizationContext(result.best->context).cost_contexts) {
		if (cost->implementation == ImplementationId(1) || cost->implementation == ImplementationId(2)) {
			priced.push_back(cost->implementation.index);
		}
	}
	REQUIRE(priced == vector<idx_t> {2, 1});
	con.Rollback();
}

TEST_CASE("CBO main schedules group optimization before implementation and resumes it",
          "[cbo][cbo_optimization_jobs]") {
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
	SearchEngine engine(memo, statistics, budget, provider, true, 100000, nullptr, true);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	const auto &events = engine.GetJobEvents();
	idx_t optimize = DConstants::INVALID_INDEX;
	idx_t implement = DConstants::INVALID_INDEX;
	SearchTaskId root_task;
	for (idx_t i = 0; i < events.size(); i++) {
		if (events[i].type == SearchEventType::CREATED && events[i].key.type == SearchTaskType::OPTIMIZE &&
		    optimize == DConstants::INVALID_INDEX) {
			optimize = i;
			root_task = events[i].task;
		}
		if (events[i].type == SearchEventType::CREATED && events[i].key.type == SearchTaskType::IMPLEMENT_GROUP &&
		    implement == DConstants::INVALID_INDEX) {
			implement = i;
		}
	}
	REQUIRE(optimize != DConstants::INVALID_INDEX);
	REQUIRE(implement != DConstants::INVALID_INDEX);
	REQUIRE(optimize < implement);
	bool waited = false;
	bool resumed = false;
	for (auto &event : events) {
		if (event.task == root_task) {
			waited |= event.type == SearchEventType::WAITING;
			resumed |= event.type == SearchEventType::RESUMED;
		}
	}
	REQUIRE(waited);
	REQUIRE(resumed);
	con.Rollback();
	SearchTaskId expression_task;
	for (auto &event : events) {
		if (event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::OPTIMIZE_EXPRESSION) {
			expression_task = event.task;
			break;
		}
	}
	REQUIRE(expression_task.IsValid());
	vector<idx_t> phases;
	for (auto &event : events) {
		if (event.task == expression_task && event.type == SearchEventType::STATE) {
			phases.push_back(event.state);
		}
	}
	REQUIRE(phases == vector<idx_t> {static_cast<idx_t>(ExpressionOptimizationState::INITIALIZED),
	                                 static_cast<idx_t>(ExpressionOptimizationState::OPTIMIZING_CHILDREN),
	                                 static_cast<idx_t>(ExpressionOptimizationState::CHILDREN_OPTIMIZED),
	                                 static_cast<idx_t>(ExpressionOptimizationState::ENFORCED_PROPERTIES_CHECKED),
	                                 static_cast<idx_t>(ExpressionOptimizationState::SELF_OPTIMIZED),
	                                 static_cast<idx_t>(ExpressionOptimizationState::COMPLETED)});
}

TEST_CASE("CBO rejected properties neither publish a cost nor claim self optimization",
          "[cbo][cbo_optimization_jobs]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 2)};
	SearchEngine engine(memo, statistics, budget, provider, true, 100000, nullptr, true);
	auto result = engine.Optimize(root, FrameworkRequest(true));
	REQUIRE(result.outcome == SearchOutcome::NO_FEASIBLE_PLAN);
	REQUIRE_FALSE(result.best);
	REQUIRE(engine.GetOptimizationContext(OptimizationContextId(0)).cost_contexts.empty());
	bool completed_expression = false;
	for (auto &event : engine.GetJobEvents()) {
		if (event.key.type == SearchTaskType::OPTIMIZE_EXPRESSION && event.type == SearchEventType::STATE) {
			REQUIRE(event.state != static_cast<idx_t>(ExpressionOptimizationState::SELF_OPTIMIZED));
			completed_expression |= event.state == static_cast<idx_t>(ExpressionOptimizationState::COMPLETED);
		}
	}
	REQUIRE(completed_expression);
	con.Rollback();
}

TEST_CASE("CBO root task identity survives context ID reuse across native stages",
          "[cbo][cbo_optimization_jobs][cbo_stage_sequence]") {
	const auto late = GENERATE(false, true);
	CAPTURE(late);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	auto constant = [](idx_t table, int32_t value) -> unique_ptr<LogicalOperator> {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(value)));
		auto plan = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
		plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		return std::move(plan);
	};
	Memo memo;
	auto product = make_uniq<LogicalCrossProduct>(constant(1, 11), constant(2, 22));
	auto root = memo.InsertLogicalPlan(std::move(product));
	auto logical = memo.GetRepresentativeExpressionId(root);
	auto left = memo.GetChildGroups(logical)[0];
	optional_ptr<SearchEngine> active_engine;
	NativeRuleRegistry registry;
	NativeRuleDefinition rule;
	rule.name = "commute_root_for_epoch";
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT,
	                                       {MemoPattern::CreateGroupPattern(), MemoPattern::CreateGroupPattern()});
	rule.legal = [root, late, &active_engine](const MemoBinding &binding, NativeRuleContext &context) {
		return (!late || (active_engine && !active_engine->GetStageResults().empty())) && binding.group == root &&
		       context.memo.GetLogicalGroupExpressions(root).size() == 1;
	};
	rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto children = context.memo.GetChildGroups(binding.expression);
		auto plan = make_uniq<LogicalCrossProduct>(context.memo.CopyRepresentativePlan(children[1]),
		                                           context.memo.CopyRepresentativePlan(children[0]));
		plan->ResolveOperatorTypes();
		emit.EmitCandidate(NativeOperatorSnapshot::CaptureOperator(std::move(plan)).snapshot,
		                   {children[1], children[0]}, {1, 0});
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	SearchEngine engine(memo, statistics, budget, provider, true, 100000, &rules, true);
	active_engine = engine;
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(left, budget);
	REQUIRE(engine.CreateIncumbent(left, required));
	required.columns = provider.GetOutputColumns(root, budget);
	auto initial = engine.CreateIncumbent(root, required);
	REQUIRE(initial);
	REQUIRE(initial->context.index > 0);
	auto selected = engine.OptimizeStages(root, required, {{SearchStageId(0)}, {SearchStageId(1)}});
	REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
	REQUIRE(selected.best);
	REQUIRE(selected.best->key->statistics == statistics.GetVersion());
	const auto &stages = engine.GetStageResults();
	REQUIRE(stages.size() == 2);
	auto first = stages[0].result.best;
	REQUIRE(first);
	if (late) {
		REQUIRE_FALSE(first->key->statistics == statistics.GetVersion());
		REQUIRE(selected.best == stages[1].result.best);
		REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, *first, provider, budget),
		                    Catch::Contains("provider"));
	} else {
		auto earlier = NativePlanSelection::ExtractPhysicalTree(memo, root, *first, provider, budget);
		CHECK(earlier->source_stage == stages[0].stage.index);
		CHECK(earlier->source_cost_context == first->id.index);
		CHECK(NativeBinding(*earlier).implementation == NativePhysicalImplementation::CROSS_PRODUCT);
	}
	auto winner = NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget);
	CHECK(winner->source_stage == selected.best->key->stage.index);
	CHECK(winner->source_cost_context == selected.best->id.index);
	for (const auto &stage_result : stages) {
		auto stage = stage_result.stage.index;
		const auto &result = stage_result.result;
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		REQUIRE(result.best->IsExecutable());
		bool reused_id = false;
		vector<shared_ptr<const CostContext>> pending {result.best};
		while (!pending.empty()) {
			auto plan = pending.back();
			pending.pop_back();
			REQUIRE(plan->key->stage == SearchStageId(stage));
			REQUIRE(plan->key->statistics == result.best->key->statistics);
			if (!late || stage == 1) {
				REQUIRE(plan->key->statistics == statistics.GetVersion());
				REQUIRE(engine.GetOptimizationContext(plan->context).key == plan->key);
			}
			reused_id |= plan->context == initial->context && plan->key->group != memo.ResolveGroup(root);
			for (auto &child : plan->children) {
				pending.push_back(child);
			}
		}
		if (stage == (late ? 1 : 0)) {
			REQUIRE(reused_id);
		}
		REQUIRE(first->key->stage == SearchStageId(0));
		bool root_created = false;
		bool root_completed = false;
		for (auto &event : engine.GetJobEvents()) {
			if (event.stage == stage && event.key.type == SearchTaskType::OPTIMIZE &&
			    event.key.object == DConstants::INVALID_INDEX) {
				root_created |= event.type == SearchEventType::CREATED;
				root_completed |= event.type == SearchEventType::COMPLETED;
			}
		}
		REQUIRE(root_created);
		REQUIRE(root_completed);
	}
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 2);
	con.Rollback();
}

TEST_CASE("CBO engine owns stage scheduling and records independent results", "[cbo][cbo_stage_sequence]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 2)};
	SearchEngine engine(memo, statistics, budget, provider, true, 100000, nullptr, true);
	auto result = engine.OptimizeStages(root, FrameworkRequest(), {{SearchStageId(4)}, {SearchStageId(7)}});
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	const auto &stages = engine.GetStageResults();
	REQUIRE(stages.size() == 2);
	REQUIRE(stages[0].stage == SearchStageId(4));
	REQUIRE(stages[1].stage == SearchStageId(7));
	REQUIRE(stages[0].result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(stages[1].result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(stages[0].result.best);
	REQUIRE(stages[1].result.best);
	REQUIRE(stages[0].result.best->key->stage == SearchStageId(4));
	REQUIRE(stages[1].result.best->key->stage == SearchStageId(7));
	REQUIRE(stages[0].result.best->context != stages[1].result.best->context);
	for (auto stage : {idx_t(4), idx_t(7)}) {
		bool created = false;
		bool completed = false;
		for (auto &event : engine.GetJobEvents()) {
			if (event.stage == stage && event.key.type == SearchTaskType::MAIN) {
				created |= event.type == SearchEventType::CREATED;
				completed |= event.type == SearchEventType::COMPLETED;
			}
		}
		REQUIRE(created);
		REQUIRE(completed);
	}
	con.Rollback();
}

TEST_CASE("CBO stage budget stop retains a compatible earlier winner", "[cbo][cbo_stage_sequence]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 2)};
	SearchEngine engine(memo, statistics, budget, provider, true, 100000, nullptr, true);
	provider.on_templates = [&]() {
		if (!engine.GetStageResults().empty()) {
			while (budget.TryConsumeWork(SearchWork::GENERATE)) {
			}
		}
	};
	auto result =
	    engine.OptimizeStages(root, FrameworkRequest(), {{SearchStageId(0)}, {SearchStageId(1)}, {SearchStageId(2)}});
	REQUIRE(result.outcome == SearchOutcome::BUDGET_WITH_PLAN);
	REQUIRE(result.best);
	REQUIRE(result.best->IsExecutable());
	REQUIRE(result.best->key->stage == SearchStageId(0));
	REQUIRE(result.best->key->statistics == statistics.GetVersion());
	REQUIRE(result.best->key->implementations == provider.GetVersion());
	const auto &stages = engine.GetStageResults();
	REQUIRE(stages.size() == 2);
	REQUIRE(stages[0].result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(stages[0].result.best == result.best);
	REQUIRE(stages[1].result.outcome == SearchOutcome::BUDGET_WITHOUT_PLAN);
	REQUIRE_FALSE(stages[1].result.best);
	REQUIRE(budget.IsExhausted());
	REQUIRE(budget.GetConsumedWork() == 10000);
	for (auto &event : engine.GetJobEvents()) {
		REQUIRE(event.stage != 2);
	}
	con.Rollback();
}

TEST_CASE("CBO engine rejects invalid stage sequences before scheduling", "[cbo][cbo_stage_sequence]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	SearchStage invalid_recovery {SearchStageId(2)};
	invalid_recovery.resume_pricing = true;
	for (auto stages : vector<vector<SearchStage>> {
	         {}, {{SearchStageId()}}, {{SearchStageId(3)}, {SearchStageId(3)}}, {invalid_recovery}}) {
		Memo memo;
		auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 2)};
		bool called = false;
		provider.on_templates = [&]() {
			called = true;
		};
		SearchEngine engine(memo, statistics, budget, provider, true, 100000, nullptr, true);
		REQUIRE_THROWS_MATCHES(engine.OptimizeStages(root, FrameworkRequest(), stages), std::exception,
		                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("stage")));
		REQUIRE_FALSE(called);
		REQUIRE(engine.GetJobEvents().empty());
		REQUIRE(engine.GetStageResults().empty());
		REQUIRE(budget.GetConsumedWork() == 0);
	}
	con.Rollback();
}

TEST_CASE("CBO engine freezes the accepted stage sequence before callbacks", "[cbo][cbo_stage_sequence]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 2)};
	vector<SearchStage> stages {{SearchStageId(4)}, {SearchStageId(7)}};
	provider.on_templates = [&]() {
		stages[1].id = SearchStageId(99);
		stages[1].optional_work_limit = 0;
	};
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.OptimizeStages(root, FrameworkRequest(), stages);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(engine.GetStageResults().size() == 2);
	REQUIRE(engine.GetStageResults()[1].stage == SearchStageId(7));
	REQUIRE(engine.GetStageResults()[1].result.best->key->stage == SearchStageId(7));
	con.Rollback();
}

TEST_CASE("CBO cancellation destroys prepared unpublished expression costs", "[cbo][cbo_optimization_jobs]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto first = FrameworkLeaf(expression, 1, 2);
	auto second = FrameworkLeaf(expression, 2, 3);
	auto derive = second.properties;
	second.properties = cbo::MakeFixtureProperties(
	    [&, derive](const RequiredProperties &required, const vector<reference<const DerivedProperties>> &children) {
		    con.Interrupt();
		    return derive->Derive(required, children);
	    });
	provider.candidates = {first, second};
	SearchEngine engine(memo, statistics, budget, provider, true, 100000, nullptr, true);
	REQUIRE_THROWS_WITH(engine.Optimize(root, FrameworkRequest()), Catch::Contains("Interrupted!"));
	bool prepared = false;
	bool priced = false;
	for (auto &event : engine.GetJobEvents()) {
		if (event.key.type == SearchTaskType::OPTIMIZE_EXPRESSION && event.type == SearchEventType::STATE) {
			prepared |= event.state == static_cast<idx_t>(ExpressionOptimizationState::ENFORCED_PROPERTIES_CHECKED);
			priced |= event.state == static_cast<idx_t>(ExpressionOptimizationState::SELF_OPTIMIZED);
		}
	}
	REQUIRE(prepared);
	REQUIRE_FALSE(priced);
	REQUIRE_FALSE(budget.IsExhausted());
	const auto &context = engine.GetOptimizationContext(OptimizationContextId(0));
	REQUIRE(context.cost_contexts.empty());
	REQUIRE_FALSE(context.best);
	REQUIRE_THROWS_WITH(engine.Optimize(root, FrameworkRequest()), Catch::Contains("failed CBO search"));
	con.Rollback();
}

TEST_CASE("CBO stage reentry preserves prior results and poisons the owner", "[cbo][cbo_stage_sequence]") {
	const auto incumbent = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 2)};
	SearchEngine engine(memo, statistics, budget, provider, true, 100000, nullptr, true);
	bool rejected = false;
	provider.on_templates = [&]() {
		if (engine.GetStageResults().empty()) {
			return;
		}
		try {
			if (incumbent) {
				engine.CreateIncumbent(root, FrameworkRequest());
			} else {
				engine.OptimizeStages(root, FrameworkRequest(), {{SearchStageId(99)}});
			}
		} catch (const InternalException &) {
			rejected = true;
		}
		REQUIRE(engine.GetStageResults().size() == 1);
		REQUIRE(engine.GetStageResults()[0].stage == SearchStageId(4));
		REQUIRE(engine.GetStageResults()[0].result.best->IsExecutable());
	};
	REQUIRE_THROWS_WITH(engine.OptimizeStages(root, FrameworkRequest(), {{SearchStageId(4)}, {SearchStageId(7)}}),
	                    Catch::Contains("failed CBO search"));
	REQUIRE(rejected);
	REQUIRE(engine.GetStageResults().size() == 1);
	for (const auto &event : engine.GetJobEvents()) {
		REQUIRE(event.stage != 99);
	}
	REQUIRE_THROWS_WITH(engine.CreateIncumbent(root, FrameworkRequest()), Catch::Contains("failed CBO search"));
	con.Rollback();
}

namespace {
unique_ptr<LogicalOperator> SharedOrderPlan() {
	auto constant = [](idx_t table, int32_t value) -> unique_ptr<LogicalOperator> {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(value)));
		auto plan = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
		plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		return std::move(plan);
	};
	return make_uniq<LogicalCrossProduct>(constant(1, 11), constant(2, 22));
}

class OrderedSharedProvider : public PhysicalSearchSession {
public:
	OrderedSharedProvider(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics,
	                      GroupExpressionId root, bool reverse)
	    : PhysicalSearchSession(context, memo, statistics), context(context), root(root), first(reverse ? 1 : 0) {
	}

	vector<SearchCandidate> GetSeedCandidates(GroupId group, const RequiredProperties &required,
	                                          const SearchEnvironment &environment, SearchBudget &budget,
	                                          optional_ptr<const cbo::PhysicalBinding> previous = nullptr) override {
		return Observe(PhysicalSearchSession::GetSeedCandidates(group, required, environment, budget, previous), true);
	}

	SearchCandidateBatch PrepareCandidate(GroupExpressionId physical, const RequiredProperties &required,
	                                      const SearchEnvironment &environment, SearchBudget &budget,
	                                      optional_ptr<RequestCursor> cursor = nullptr) override {
		auto batch = PhysicalSearchSession::PrepareCandidate(physical, required, environment, budget, cursor);
		batch.candidates = Observe(std::move(batch.candidates), false);
		return batch;
	}

	optional<bool> cancel_initial;
	bool interrupted = false;
	idx_t seed_requests = 0;
	idx_t optional_requests = 0;

private:
	vector<SearchCandidate> Observe(vector<SearchCandidate> candidates, bool initial) {
		for (auto &candidate : candidates) {
			if (candidate.expression != root) {
				continue;
			}
			candidate.child_optimization_order = {first, 1 - first};
			auto request = std::move(candidate.inputs);
			candidate.inputs = cbo::MakeFixtureInputs([this, initial, request, groups = candidate.children](
			                                              idx_t child, const OptimizationContextKey &key,
			                                              const vector<shared_ptr<const CostContext>> &selected) {
				REQUIRE(selected.size() == 2);
				REQUIRE(child < 2);
				REQUIRE_FALSE(selected[child]);
				(initial ? seed_requests : optional_requests)++;
				if (child == first) {
					REQUIRE_FALSE(selected[1 - first]);
				} else {
					REQUIRE(selected[first]);
					CHECK(selected[first]->key->group == groups[first]);
					REQUIRE(selected[first]->statistics);
					REQUIRE(selected[first]->baseline_statistics);
					if (cancel_initial && *cancel_initial == initial) {
						interrupted = true;
						context.Interrupt();
						context.InterruptCheck();
					}
				}
				return request->Request(child, key, selected);
			});
		}
		return candidates;
	}

	ClientContext &context;
	GroupExpressionId root;
	idx_t first;
};

void CheckSharedExploration(const vector<SearchEvent> &events, GroupId common) {
	SearchTaskId exploration;
	for (auto &event : events) {
		if (event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::EXPLORE_GROUP &&
		    event.key.object == common.index) {
			REQUIRE_FALSE(exploration.IsValid());
			exploration = event.task;
		}
	}
	REQUIRE(exploration.IsValid());
	idx_t waiters = 0;
	for (idx_t i = 0; i < events.size(); i++) {
		auto &event = events[i];
		if (event.type != SearchEventType::WAITING || event.dependency != exploration) {
			continue;
		}
		waiters++;
		bool dependency_completed = false;
		bool resumed = false;
		bool completed = false;
		for (idx_t j = i + 1; j < events.size(); j++) {
			auto &later = events[j];
			dependency_completed |= later.type == SearchEventType::COMPLETED && later.task == exploration;
			if (later.type == SearchEventType::RESUMED && later.task == event.task) {
				CHECK(dependency_completed);
				resumed = true;
			}
			if (later.type == SearchEventType::COMPLETED && later.task == event.task) {
				CHECK(resumed);
				completed = true;
			}
		}
		CHECK(resumed);
		CHECK(completed);
	}
	CHECK(waiters == 2);
}
} // namespace

TEST_CASE("CBO native shared groups coalesce jobs and survive a rejected merge",
          "[cbo][cbo_lifecycle_audit][cbo_a53_dependencies]") {
	const auto reverse = GENERATE(false, true);
	CAPTURE(reverse);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(SharedOrderPlan());
	auto children = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root));
	auto common = memo.GetChildGroups(memo.GetRepresentativeExpressionId(children[0]))[0];
	REQUIRE(common == memo.GetChildGroups(memo.GetRepresentativeExpressionId(children[1]))[0]);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	NativeRuleRegistry registry;
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	OrderedSharedProvider provider(*con.context, memo, statistics, memo.GetRepresentativeExpressionId(root), reverse);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	SearchEngine engine(memo, statistics, budget, provider, true, 100000, &rules, true);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	REQUIRE(result.best->children.size() == 2);
	CHECK(provider.seed_requests >= 2);
	CHECK(provider.optional_requests >= 2);
	auto left = result.best->children[0];
	auto right = result.best->children[1];
	REQUIRE(left->children.size() == 1);
	REQUIRE(right->children.size() == 1);
	REQUIRE(left->children[0] == right->children[0]);
	auto shared = left->children[0];
	REQUIRE(shared->key->group == common);
	REQUIRE(memo.GetOptimizationContextCount(common) == 1);
	SearchTaskId exploration;
	for (auto kind : {SearchTaskType::EXPLORE_GROUP, SearchTaskType::IMPLEMENT_GROUP, SearchTaskType::OPTIMIZE}) {
		idx_t created = 0;
		for (const auto &event : engine.GetJobEvents()) {
			auto object = kind == SearchTaskType::OPTIMIZE ? shared->context.index : common.index;
			if (event.type == SearchEventType::CREATED && event.key.type == kind && event.key.object == object) {
				created++;
				if (kind == SearchTaskType::EXPLORE_GROUP) {
					exploration = event.task;
				}
			}
		}
		REQUIRE(created == 1);
	}
	CheckSharedExploration(engine.GetJobEvents(), common);
	auto version = memo.GetVersion();
	auto used = budget.GetConsumedWork();
	auto events = engine.GetJobEvents().size();
	REQUIRE_THROWS_WITH(memo.MergeGroups(children[0], common, {99}), Catch::Contains("output bijection"));
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(engine.GetMemoState(root) == MemoState::OPTIMIZED);
	REQUIRE(engine.GetMemoState(common) == MemoState::OPTIMIZED);
	REQUIRE(engine.Optimize(root, required).best == result.best);
	REQUIRE(budget.GetConsumedWork() == used);
	REQUIRE(engine.GetJobEvents().size() == events);
	con.Rollback();
}

TEST_CASE("CBO ordered shared requests cancel without publishing incomplete parent choices",
          "[cbo][cbo_lifecycle_audit][cbo_a53_dependencies]") {
	const auto reverse = GENERATE(false, true);
	const auto initial = GENERATE(false, true);
	CAPTURE(reverse, initial);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(SharedOrderPlan());
	auto children = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root));
	auto common = memo.GetChildGroups(memo.GetRepresentativeExpressionId(children[0]))[0];
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	NativeRuleRegistry registry;
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	OrderedSharedProvider provider(*con.context, memo, statistics, memo.GetRepresentativeExpressionId(root), reverse);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	SearchEngine engine(memo, statistics, budget, provider, true, 100000, &rules, true);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	shared_ptr<const CostContext> seed;
	if (!initial) {
		seed = engine.CreateIncumbent(root, required);
		REQUIRE(seed);
		REQUIRE(seed->children.size() == 2);
		REQUIRE(seed->children[0]->children[0] == seed->children[1]->children[0]);
	}
	provider.cancel_initial = initial;
	REQUIRE_THROWS_WITH(engine.Optimize(root, required), Catch::Contains("Interrupted!"));
	CHECK(provider.interrupted);
	CHECK_FALSE(budget.IsExhausted());
	const auto &context = engine.GetOptimizationContext(OptimizationContextId(0));
	CHECK(context.best == seed);
	CHECK(context.cost_contexts.size() == (initial ? 0 : 1));
	if (seed) {
		CHECK(context.cost_contexts[0] == seed);
		CHECK(seed->children[0]->key->group == children[0]);
		CHECK(seed->children[1]->key->group == children[1]);
		CHECK(seed->children[0]->children[0] == seed->children[1]->children[0]);
		CHECK(seed->IsExecutable());
		CheckSharedExploration(engine.GetJobEvents(), common);
	}
	REQUIRE_THROWS_WITH(engine.Optimize(root, required), Catch::Contains("failed CBO search"));
	con.Rollback();
	REQUIRE_NO_FAIL(con.Query("SELECT 11,22"));
}

namespace {
class SessionFrameworkProvider : public FrameworkProvider {
public:
	explicit SessionFrameworkProvider(const Memo &memo) : FrameworkProvider(memo) {
	}
	idx_t GetVersion() const override {
		version_reads++;
		return FrameworkProvider::GetVersion();
	}
	mutable idx_t version_reads = 0;
};
} // namespace

TEST_CASE("CBO rule services outlive engines without retaining physical providers", "[cbo][cbo_review_r4]") {
	const auto invalid = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	NativeRuleRegistry registry;
	NativeRuleDefinition observe;
	observe.name = "session_epoch_observer";
	observe.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_DUMMY_SCAN);
	observe.legal = [](const MemoBinding &, NativeRuleContext &) {
		return false;
	};
	observe.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(observe));
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	SessionFrameworkProvider first(memo);
	first.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 1)};
	first.seeds = {1};
	if (invalid) {
		REQUIRE_THROWS_WITH(SearchEngine(memo, statistics, budget, first, true, 0, &rules),
		                    Catch::Contains("context limit"));
	} else {
		SearchEngine engine(memo, statistics, budget, first, true, 100000, &rules);
		auto result = engine.Optimize(root, FrameworkRequest());
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best->implementation == ImplementationId(1));
	}
	memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(1)));
	auto reads = first.version_reads;
	auto triggers = rules.GetRuleTriggers().size();
	REQUIRE(rules.Explore(root) == SchedulerResult::COMPLETED);
	CHECK(first.version_reads == reads);
	REQUIRE(rules.GetRuleTriggers().size() > triggers);
	SessionFrameworkProvider next(memo);
	next.version = 1;
	next.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 2, 1)};
	next.seeds = {2};
	auto run_next = [&]() {
		SearchEngine engine(memo, statistics, budget, next, true, 100000, &rules);
		auto result = engine.Optimize(root, FrameworkRequest());
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best->implementation == ImplementationId(2));
	};
	REQUIRE_NOTHROW(run_next());
	con.Rollback();
}

TEST_CASE("CBO engine rejects rule services from another memo or budget before work", "[cbo][cbo_review_r4]") {
	const auto other_memo = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	Memo foreign;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto foreign_root = foreign.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(1)));
	SearchBudget budget(*con.context, 10000);
	SearchBudget foreign_budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	SessionFrameworkProvider provider(memo);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	NativeRuleRegistry registry;
	NativeRuleSearch rules(optimizer, other_memo ? foreign : memo, other_memo ? budget : foreign_budget, registry);
	auto version = memo.GetVersion();
	auto foreign_version = foreign.GetVersion();
	auto mandatory = budget.GetMandatoryWorkCount();
	auto foreign_mandatory = foreign_budget.GetMandatoryWorkCount();
	CHECK_THROWS_WITH(SearchEngine(memo, statistics, budget, provider, true, 100000, &rules),
	                  Catch::Contains("session"));
	CHECK(provider.version_reads == 0);
	CHECK(budget.GetConsumedWork() == 0);
	CHECK(budget.GetMandatoryWorkCount() == mandatory);
	CHECK(foreign_budget.GetConsumedWork() == 0);
	CHECK(foreign_budget.GetMandatoryWorkCount() == foreign_mandatory);
	CHECK(memo.GetVersion() == version);
	CHECK(foreign.GetVersion() == foreign_version);
	CHECK(memo.GetOptimizationContextCount(root) == 0);
	CHECK(foreign.GetOptimizationContextCount(foreign_root) == 0);
	con.Rollback();
}

TEST_CASE("CBO frontier preserves complete selected and baseline statistics for parent pricing",
          "[cbo][cbo_review_r1]") {
	const auto baseline = GENERATE(false, true);
	const auto pruning = GENERATE(false, true);
	const auto only_feasible = GENERATE(false, true);
	CAPTURE(baseline, pruning, only_feasible);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(FrameworkProjection(1, 42));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	auto child_expression = memo.GetRepresentativeExpressionId(child);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto common = FrameworkStatistics(statistics, child, 7, budget);
	double exhaustive = std::numeric_limits<double>::max();
	NativeCostModel model;
	for (idx_t id = 1; id <= 3; id++) {
		auto rows = id == 1 ? 1000 : 1;
		auto varying = FrameworkStatistics(statistics, child, rows, budget);
		auto leaf = FrameworkLeaf(child_expression, id, id == 1 ? 1 : id == 2 ? 3 : 7);
		auto input = leaf.cost;
		leaf.pricing = cbo::MakeFixturePrice([=](const CostContext &, SearchBudget &, bool) {
			FinalizedCandidate result;
			result.implementation = ImplementationId(id);
			static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
			result.cost = input;
			result.statistics = baseline ? PlanStatistics {common, varying} : PlanStatistics {varying, common};
			return optional<FinalizedCandidate>(std::move(result));
		});
		provider.candidates.push_back(std::move(leaf));
		if (!only_feasible || rows <= 10) {
			CostInput parent_input;
			parent_input.operation = CostOperation::PASS_THROUGH;
			parent_input.inputs.resize(1);
			parent_input.extra_cpu_work = rows;
			auto cost = model.Estimate(parent_input, {}, {model.Estimate(input, {}, {})});
			REQUIRE(cost.feasible);
			exhaustive = MinValue(exhaustive, cost.total);
		}
	}
	auto parent = FrameworkParent(expression, 4, {child});
	parent.pricing = cbo::MakeFixturePrice([=](const CostContext &plan, SearchBudget &, bool) {
		REQUIRE(plan.children.size() == 1);
		auto &selected = *plan.children[0];
		auto rows = (baseline ? selected.baseline_statistics : selected.statistics)->estimated_rows;
		if (only_feasible && rows > 10) {
			return optional<FinalizedCandidate>();
		}
		FinalizedCandidate result;
		result.implementation = ImplementationId(4);
		static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
		result.cost.operation = CostOperation::PASS_THROUGH;
		result.cost.inputs.resize(1);
		result.cost.extra_cpu_work = rows;
		return optional<FinalizedCandidate>(std::move(result));
	});
	provider.candidates.push_back(std::move(parent));
	provider.seeds = {1, 4};
	SearchEngine engine(memo, statistics, budget, provider, pruning);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	REQUIRE(result.best->cost.total == exhaustive);
	REQUIRE(exhaustive == 4);
	REQUIRE(result.best->children[0]->implementation == ImplementationId(2));
	auto &frontier = engine.GetOptimizationContext(result.best->children[0]->context).frontier;
	REQUIRE(frontier.size() == 2);
	for (const auto &cost : frontier) {
		REQUIRE(cost->implementation != ImplementationId(3));
	}
	con.Rollback();
}

namespace {
class EnforcerTimingProvider : public FrameworkProvider {
public:
	EnforcerTimingProvider(const Memo &memo, GroupId group, idx_t &fixed)
	    : FrameworkProvider(memo), group(group), fixed(fixed) {
	}
	SearchCandidateBatch GetEnforcers(const CostContext &selected, SearchBudget &budget,
	                                  optional_ptr<RequestCursor> cursor = nullptr) override {
		if (selected.key->group == group && !selected.key->required.order.keys.empty()) {
			CHECK(selected.state == CostContextState::COSTING);
			REQUIRE(selected.statistics);
			REQUIRE(selected.baseline_statistics);
			REQUIRE(selected.children.size() == 1);
			CHECK(selected.children[0]->IsExecutable());
			requests++;
			early |= fixed == 0;
		}
		return FrameworkProvider::GetEnforcers(selected, budget, cursor);
	}
	GroupId group;
	idx_t &fixed;
	idx_t requests = 0;
	bool early = false;
};
} // namespace

TEST_CASE("CBO fixed child combinations trigger enforcers before group priority damping", "[cbo][cbo_review_r2]") {
	const auto natural = GENERATE(false, true);
	const auto level = GENERATE(OptimizationLevel::LOW, OptimizationLevel::HIGH);
	CAPTURE(natural, level);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(FrameworkProjection(1, 42));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	auto child_expression = memo.GetRepresentativeExpressionId(child);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	idx_t fixed = 0;
	EnforcerTimingProvider provider(memo, root, fixed);
	for (idx_t id = 1; id <= 2; id++) {
		auto snapshot = FrameworkStatistics(statistics, child, id * 10, budget);
		auto leaf = FrameworkLeaf(child_expression, id, double(id));
		auto input = leaf.cost;
		leaf.pricing = cbo::MakeFixturePrice([=](const CostContext &, SearchBudget &, bool) {
			FinalizedCandidate result;
			result.implementation = ImplementationId(id);
			static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
			result.cost = input;
			result.statistics = PlanStatistics {snapshot, snapshot};
			return optional<FinalizedCandidate>(std::move(result));
		});
		provider.candidates.push_back(std::move(leaf));
	}
	auto parent = FrameworkParent(expression, 4, {child});
	auto input = parent.cost;
	parent.pricing = cbo::MakeFixturePrice([&, input](const CostContext &plan, SearchBudget &, bool initial) {
		REQUIRE(plan.children.size() == 1);
		REQUIRE(plan.children[0]->IsExecutable());
		if (!initial && !plan.key->required.order.keys.empty()) {
			fixed++;
		}
		FinalizedCandidate result;
		result.implementation = ImplementationId(4);
		static_cast<PlanProperties &>(result.properties) = FrameworkRequest(natural);
		result.cost = input;
		return optional<FinalizedCandidate>(std::move(result));
	});
	provider.candidates.push_back(std::move(parent));
	provider.candidates.push_back(FrameworkSort(expression, root));
	provider.seeds = {1, 4};
	provider.SetLevel(3, level);
	provider.SetLevel(4, level);
	SearchEngine engine(memo, statistics, budget, provider, true, 100000, nullptr, true);
	auto result = engine.Optimize(root, FrameworkRequest(true));
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	CHECK_FALSE(provider.early);
	CHECK(fixed == 2);
	CHECK(provider.requests == (natural ? 0 : 2));
	CHECK(result.best->enforcer == !natural);
	idx_t enforcers = 0;
	for (auto id : memo.GetGroupExpressions(root)) {
		if (!memo.IsLogicalExpression(id) && memo.GetPhysicalExpression(id).enforcer) {
			enforcers++;
			CHECK(memo.GetPhysicalExpression(id).optimization_level == level);
		}
	}
	CHECK(enforcers == (natural ? 0 : 1));
	idx_t created = 0;
	bool damped = false;
	for (const auto &event : engine.GetJobEvents()) {
		if (event.key.type == SearchTaskType::OPTIMIZE && event.key.object == DConstants::INVALID_INDEX &&
		    event.type == SearchEventType::STATE &&
		    event.state == static_cast<idx_t>(GroupOptimizationState::DAMPING_LEVEL)) {
			damped = true;
		}
		if (event.key.type == SearchTaskType::ENFORCE && event.key.object == result.best->context.index &&
		    event.type == SearchEventType::CREATED) {
			created++;
			CHECK_FALSE(damped);
		}
	}
	CHECK(created == (natural ? 0 : 1));
	con.Rollback();
}

TEST_CASE("CBO explicit child order preserves physical slots and recomputes dependent suffix requests",
          "[cbo][cbo_search_engine][cbo_a53_child_order]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	const auto reverse = GENERATE(false, true);
	const auto limit = GENERATE(idx_t(0), idx_t(10000));
	const auto pruning = GENERATE(false, true);
	CAPTURE(reverse, limit, pruning);
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(make_uniq<LogicalDummyScan>(TableIndex(0)),
	                                                                  make_uniq<LogicalDummyScan>(TableIndex(1))));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto groups = memo.GetChildGroups(expression);
	const idx_t first = reverse ? 1 : 0;
	const idx_t last = 1 - first;
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto parent = FrameworkLeaf(expression, 5, 1);
	parent.children = groups;
	parent.child_optimization_order = {first, last};
	parent.cost.operation = CostOperation::NESTED_LOOP_JOIN;
	parent.cost.inputs = {CostRelation(), CostRelation()};
	vector<idx_t> requests;
	vector<bool> suffix_ordered;
	parent.inputs = cbo::MakeFixtureInputs(
	    [&](idx_t child, const OptimizationContextKey &, const vector<shared_ptr<const CostContext>> &selected) {
		    requests.push_back(child);
		    CHECK(selected.size() == groups.size());
		    if (selected.size() != groups.size()) {
			    return FrameworkRequest();
		    }
		    CHECK_FALSE(selected[child]);
		    if (child == first) {
			    CHECK_FALSE(selected[last]);
			    return FrameworkRequest();
		    }
		    CHECK(child == last);
		    REQUIRE(selected[first]);
		    CHECK(selected[first]->key->group == groups[first]);
		    CHECK(selected[first]->statistics);
		    CHECK(selected[first]->baseline_statistics);
		    auto ordered = selected[first]->properties.order.keys.empty();
		    suffix_ordered.push_back(ordered);
		    return FrameworkRequest(ordered);
	    });
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(groups[0]), 1, 1),
	                       FrameworkLeaf(memo.GetRepresentativeExpressionId(groups[0]), 2, reverse ? 20 : 4, true),
	                       FrameworkLeaf(memo.GetRepresentativeExpressionId(groups[1]), 3, 1),
	                       FrameworkLeaf(memo.GetRepresentativeExpressionId(groups[1]), 4, reverse ? 4 : 20, true),
	                       parent};
	provider.seeds = {1, 2, 3, 4, 5};
	SearchEngine engine(memo, statistics, budget, provider, pruning);
	auto incumbent = engine.CreateIncumbent(root, FrameworkRequest());
	REQUIRE(incumbent);
	CHECK(requests == vector<idx_t> {first, last});
	CHECK(incumbent->cost.total == 22);
	REQUIRE(incumbent->children.size() == 2);
	CHECK(incumbent->children[0]->key->group == groups[0]);
	CHECK(incumbent->children[1]->key->group == groups[1]);
	CHECK(incumbent->children[first]->implementation == ImplementationId(first ? 3 : 1));
	CHECK(incumbent->children[last]->implementation == ImplementationId(last ? 4 : 2));
	requests.clear();
	suffix_ordered.clear();
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.best);
	CHECK(result.best->children[0]->key->group == groups[0]);
	CHECK(result.best->children[1]->key->group == groups[1]);
	if (limit) {
		CHECK(result.outcome == SearchOutcome::COMPLETED);
		CHECK(result.best->cost.total == 6);
		CHECK(result.best->children[first]->implementation == ImplementationId(first ? 4 : 2));
		CHECK(result.best->children[last]->implementation == ImplementationId(last ? 3 : 1));
		REQUIRE_FALSE(requests.empty());
		CHECK(requests[0] == first);
		CHECK(std::find(suffix_ordered.begin(), suffix_ordered.end(), true) != suffix_ordered.end());
		CHECK(std::find(suffix_ordered.begin(), suffix_ordered.end(), false) != suffix_ordered.end());
	} else {
		CHECK(result.outcome == SearchOutcome::BUDGET_WITH_PLAN);
		CHECK(result.best->cost.total == 22);
		CHECK(budget.GetConsumedWork() == 0);
	}
	CHECK(incumbent->cost.total == 22);
	CHECK(incumbent->children[first]->implementation == ImplementationId(first ? 3 : 1));
	CHECK(incumbent->children[last]->implementation == ImplementationId(last ? 4 : 2));
	con.Rollback();
}

TEST_CASE("CBO invalid child optimization permutations fail before issuing requests",
          "[cbo][cbo_search_engine][cbo_a53_child_order]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	const auto invalid = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3));
	const auto seed = GENERATE(false, true);
	CAPTURE(invalid, seed);
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(make_uniq<LogicalDummyScan>(TableIndex(0)),
	                                                                  make_uniq<LogicalDummyScan>(TableIndex(1))));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto groups = memo.GetChildGroups(expression);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto parent = FrameworkLeaf(expression, 5, 1);
	parent.children = groups;
	parent.cost.operation = CostOperation::NESTED_LOOP_JOIN;
	parent.cost.inputs = {CostRelation(), CostRelation()};
	switch (invalid) {
	case 0:
		parent.child_optimization_order = {0};
		break;
	case 1:
		parent.child_optimization_order = {0, 0};
		break;
	case 2:
		parent.child_optimization_order = {0, 2};
		break;
	default:
		parent.child_optimization_order = {1, 0, 0};
		break;
	}
	bool requested = false;
	parent.inputs = cbo::MakeFixtureInputs(
	    [&](idx_t, const OptimizationContextKey &, const vector<shared_ptr<const CostContext>> &) {
		    requested = true;
		    return FrameworkRequest();
	    });
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(groups[0]), 1, 1),
	                       FrameworkLeaf(memo.GetRepresentativeExpressionId(groups[1]), 3, 1), parent};
	provider.seeds = {1, 3};
	if (seed) {
		provider.seeds.push_back(5);
	}
	SearchEngine engine(memo, statistics, budget, provider);
	CHECK_THROWS_WITH(engine.Optimize(root, FrameworkRequest()),
	                  Catch::Contains("Invalid CBO child optimization order"));
	CHECK_FALSE(requested);
	CHECK_THROWS_WITH(engine.Optimize(root, FrameworkRequest()), Catch::Contains("failed CBO search"));
	con.Rollback();
}

TEST_CASE("CBO scoped Filter publishes selected and baseline estimates as one pair",
          "[cbo][cbo_input_contexts][cbo_a54_outer_filter]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto outer = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(77)));
	auto condition = BoundComparisonExpression::Bind(
	    *con.context, ExpressionType::COMPARE_EQUAL,
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))),
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(77), ProjectionIndex(0)),
	                                        1));
	auto plan = make_uniq<LogicalFilter>(std::move(condition));
	plan->children.push_back(FrameworkProjection(1, 7));
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	auto child_expression = memo.GetRepresentativeExpressionId(child);
	auto dummy = memo.GetChildGroups(child_expression)[0];
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto required = FrameworkRequest();
	required.correlations = {{ColumnBinding(TableIndex(77), ProjectionIndex(0)), 1, LogicalType::INTEGER}};
	auto parent = FrameworkParent(expression, 3, {child});
	parent.properties = cbo::MakeFixtureProperties(
	    [required](const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
		    DerivedProperties result;
		    static_cast<PlanProperties &>(result) = required;
		    return result;
	    });
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(dummy), 1, 1),
	                       FrameworkParent(child_expression, 2, {dummy}), parent};
	provider.seeds = {1, 2, 3};
	auto frame = [&](int32_t value) {
		auto view = statistics.GetGroupStatistics(outer);
		auto metadata = make_shared_ptr<BaseStatistics>(BaseStatistics::FromConstant(Value::INTEGER(value)));
		view.columns[0].statistics = metadata;
		view.relation.columns[0].base_stats = metadata;
		view.relation.columns[0].value_bounds = metadata;
		return statistics.CreateSnapshot(outer, view, budget);
	};
	OptimizationInputs inputs;
	inputs.outer_statistics = {{frame(9), frame(7), 1}};
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, required, {}, SearchStageId(0), inputs);
	REQUIRE(result.best);
	CHECK(result.best->statistics->estimated_rows == 0);
	CHECK(result.best->statistics->max_cardinality == optional_idx(0));
	CHECK(result.best->baseline_statistics->estimated_rows == 1);
	CHECK(result.best->baseline_statistics->max_cardinality == optional_idx(1));
	CHECK(result.best->statistics->bindings == memo.GetOriginalOutputBindings(root));
	CHECK(result.best->baseline_statistics->bindings == result.best->statistics->bindings);
	CHECK(result.best->key->inputs == inputs);
	CHECK(result.best->OwnsStatistics());
	con.Rollback();
}

TEST_CASE("CBO scoped INNER Join publishes selected and baseline estimates as one pair",
          "[cbo][cbo_input_contexts][cbo_a54_outer_join]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto outer = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(77)));
	auto plan = make_uniq<LogicalComparisonJoin>(JoinType::INNER);
	plan->conditions.emplace_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))),
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(77), ProjectionIndex(0)), 1),
	    ExpressionType::COMPARE_EQUAL);
	plan->children.push_back(FrameworkProjection(1, 7));
	plan->children.push_back(FrameworkProjection(2, 8));
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto children = memo.GetChildGroups(expression);
	auto child = children[0];
	auto child_expression = memo.GetRepresentativeExpressionId(child);
	auto dummy = memo.GetChildGroups(child_expression)[0];
	auto right_expression = memo.GetRepresentativeExpressionId(children[1]);
	auto right_dummy = memo.GetChildGroups(right_expression)[0];
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto required = FrameworkRequest();
	required.correlations = {{ColumnBinding(TableIndex(77), ProjectionIndex(0)), 1, LogicalType::INTEGER}};
	auto parent = FrameworkParent(expression, 3, children);
	parent.properties = cbo::MakeFixtureProperties(
	    [required](const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
		    DerivedProperties result;
		    static_cast<PlanProperties &>(result) = required;
		    return result;
	    });
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(dummy), 1, 1),
	                       FrameworkParent(child_expression, 2, {dummy}),
	                       FrameworkLeaf(memo.GetRepresentativeExpressionId(right_dummy), 4, 1),
	                       FrameworkParent(right_expression, 5, {right_dummy}), parent};
	provider.seeds = {1, 2, 3, 4, 5};
	auto frame = [&](int32_t value) {
		auto view = statistics.GetGroupStatistics(outer);
		auto metadata = make_shared_ptr<BaseStatistics>(BaseStatistics::FromConstant(Value::INTEGER(value)));
		view.columns[0].statistics = metadata;
		view.relation.columns[0].base_stats = metadata;
		view.relation.columns[0].value_bounds = metadata;
		return statistics.CreateSnapshot(outer, view, budget);
	};
	OptimizationInputs inputs;
	inputs.outer_statistics = {{frame(9), frame(7), 1}};
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, required, {}, SearchStageId(0), inputs);
	REQUIRE(result.best);
	CHECK(result.best->statistics->estimated_rows == 0);
	CHECK(result.best->statistics->max_cardinality == optional_idx(0));
	CHECK(result.best->baseline_statistics->estimated_rows == 1);
	CHECK(result.best->baseline_statistics->max_cardinality == optional_idx(1));
	CHECK(result.best->statistics->bindings == memo.GetOriginalOutputBindings(root));
	CHECK(result.best->baseline_statistics->bindings == result.best->statistics->bindings);
	CHECK(result.best->key->inputs == inputs);
	CHECK(result.best->OwnsStatistics());
	con.Rollback();
}

TEST_CASE("CBO equal peak candidates retain different output pipeline lifetimes",
          "[cbo][cbo_search_engine][cbo_projection_lifetime]") {
	const bool pruning = GENERATE(false, true);
	const bool reverse = GENERATE(false, true);
	CAPTURE(pruning, reverse);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	unique_ptr<LogicalOperator> plan = make_uniq<LogicalDummyScan>(TableIndex(0));
	for (idx_t i = 1; i <= 3; i++) {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
		auto projection = make_uniq<LogicalProjection>(TableIndex(i), std::move(expressions));
		projection->children.push_back(std::move(plan));
		plan = std::move(projection);
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	CostRelation rows;
	rows.global_rows = rows.local_rows = 1;
	rows.width_bytes = 8;
	auto unary = [&](GroupId group, idx_t id, CostOperation op) {
		auto item = FrameworkLeaf(memo.GetRepresentativeExpressionId(group), id, 0);
		item.children = memo.GetChildGroups(item.expression);
		item.cost.operation = op;
		item.cost.inputs = {rows};
		item.cost.output = rows;
		item.inputs =
		    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
		                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
		return item;
	};
	auto parent = unary(root, 5, CostOperation::PROJECTION);
	parent.cost.projection_memory_bytes = 64;
	auto streaming = unary(parent.children[0], 3, CostOperation::PASS_THROUGH);
	streaming.cost.fixed_memory_bytes = 8;
	auto blocked = unary(parent.children[0], 4, CostOperation::SORT);
	blocked.cost.extra_cpu_work = 10;
	auto producer = unary(streaming.children[0], 2, CostOperation::PROJECTION);
	producer.cost.projection_memory_bytes = 64;
	auto leaf = FrameworkLeaf(memo.GetRepresentativeExpressionId(producer.children[0]), 1, 0);
	leaf.cost.output = rows;
	provider.candidates = {leaf, producer, streaming, blocked, parent};
	provider.seeds = {1, 2, 3, 5};
	if (reverse) {
		std::reverse(provider.candidates.begin(), provider.candidates.end());
	}
	SearchEnvironment environment;
	environment.resources.memory_limit_bytes = 100;
	SearchEngine engine(memo, statistics, budget, provider, pruning);
	auto selected = engine.Optimize(root, FrameworkRequest(), environment);
	REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
	REQUIRE(selected.best);
	const auto &middle = *selected.best->children.at(0);
	CHECK(engine.GetOptimizationContext(middle.context).frontier.size() == 2);
	CHECK(middle.implementation == ImplementationId(4));
	CHECK(selected.best->cost.peak_memory_bytes == 72);
	con.Rollback();
}

TEST_CASE("CBO frontier retains a larger conditional estimate with a smaller required peak",
          "[cbo][cbo_search_engine][cbo_a54_cte_admission]") {
	const auto pruning = GENERATE(false, true);
	const auto reverse = GENERATE(false, true);
	CAPTURE(pruning, reverse);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
	auto plan = make_uniq<LogicalProjection>(TableIndex(2), std::move(expressions));
	plan->children.push_back(make_uniq<LogicalCrossProduct>(make_uniq<LogicalDummyScan>(TableIndex(0)),
	                                                        make_uniq<LogicalDummyScan>(TableIndex(1))));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto root_expression = memo.GetRepresentativeExpressionId(root);
	auto middle_group = memo.GetChildGroups(root_expression)[0];
	auto middle_expression = memo.GetRepresentativeExpressionId(middle_group);
	auto children = memo.GetChildGroups(middle_expression);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto left = FrameworkLeaf(memo.GetRepresentativeExpressionId(children[0]), 1, 0);
	auto right = FrameworkLeaf(memo.GetRepresentativeExpressionId(children[1]), 2, 0);
	auto small = FrameworkLeaf(middle_expression, 3, 0);
	small.children = children;
	small.cost.operation = CostOperation::CTE;
	CostRelation rows;
	rows.global_rows = rows.local_rows = 1;
	rows.width_bytes = 50;
	small.cost.inputs = {rows, rows};
	small.cost.output = rows;
	small.cost.fixed_memory_bytes = 50;
	small.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
	auto large = small;
	large.implementation = ImplementationId(4);
	large.physical_operator = PhysicalOperatorId(4);
	large.op = make_shared_ptr<TestPhysicalOperator>(large.physical_operator);
	large.cost.fixed_memory_bytes = 10;
	large.cost.inputs[0].width_bytes = 100;
	large.cost.extra_cpu_work = 1;
	auto parent = FrameworkLeaf(root_expression, 5, 0);
	parent.children = {middle_group};
	parent.cost.operation = CostOperation::PROJECTION;
	parent.cost.inputs = {rows};
	parent.cost.output = rows;
	parent.cost.fixed_memory_bytes = 60;
	parent.inputs = small.inputs;
	provider.candidates = {left, right, small, large, parent};
	if (reverse) {
		std::reverse(provider.candidates.begin(), provider.candidates.end());
	}
	provider.seeds = {1, 2, 3, 5};
	SearchEnvironment environment;
	environment.resources.memory_limit_bytes = 100;
	NativeCostModel model;
	auto small_cost = model.Estimate(small.cost, environment.resources, {CostEstimate(), CostEstimate()});
	auto large_cost = model.Estimate(large.cost, environment.resources, {CostEstimate(), CostEstimate()});
	REQUIRE(small_cost.feasible);
	REQUIRE(large_cost.feasible);
	REQUIRE(small_cost.total < large_cost.total);
	CHECK(small_cost.peak_memory_bytes == 100);
	CHECK(large_cost.peak_memory_bytes == 110);
	CHECK_FALSE(model.Estimate(parent.cost, environment.resources, {small_cost}).feasible);
	REQUIRE(model.Estimate(parent.cost, environment.resources, {large_cost}).feasible);
	SearchEngine engine(memo, statistics, budget, provider, pruning);
	auto result = engine.Optimize(root, FrameworkRequest(), environment);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	REQUIRE(result.best->children.size() == 1);
	CHECK(result.best->children[0]->implementation == ImplementationId(4));
	CHECK(result.best->cost.GetRequiredPeakMemory() == 70);
	CHECK(result.best->cost.peak_memory_bytes == 170);
	con.Rollback();
}

TEST_CASE("CBO reports only exploration rules admitted in each stage", "[cbo][cbo_stage_mask]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT 42");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	for (idx_t stage : {idx_t(10), idx_t(20)}) {
		NativeRuleDefinition rule;
		rule.name = "stage_projection_" + to_string(stage);
		rule.stages = set<idx_t> {stage};
		rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
		                                                  {MemoPattern::CreateGroupPattern()});
		rule.legal = [](const MemoBinding &, NativeRuleContext &) {
			return true;
		};
		rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
		};
		registry.RegisterRule(std::move(rule));
	}
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	SearchEngine engine(memo, statistics, budget, provider, true, 100000, &rules, true);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	vector<RuleId> selected {RuleId(0), RuleId(1)};
	auto result = engine.OptimizeStages(root, required, {{SearchStageId(10), selected}, {SearchStageId(20), selected}});
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(engine.GetStageResults().size() == 2);
	for (const auto &stage : engine.GetStageResults()) {
		vector<bool> dispatched(2, false);
		for (auto &event : engine.GetJobEvents()) {
			if (event.stage == stage.stage.index && event.type == SearchEventType::CREATED &&
			    event.key.type == SearchTaskType::TRANSFORM) {
				dispatched.at(event.key.request) = true;
			}
		}
		REQUIRE(dispatched.at(stage.stage.index == 10 ? 0 : 1));
		CHECK(stage.exploration_rules == dispatched);
	}
	con.Rollback();
}

TEST_CASE("CBO frozen stage rule sets defer native Join exploration while retaining complete implementations",
          "[cbo][cbo_stage_sequence][cbo_a55_stage_rules]") {
	const auto pruning = GENERATE(false, true);
	const auto disabled = GENERATE(false, true);
	CAPTURE(pruning, disabled);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE st_a(k INTEGER); INSERT INTO st_a VALUES(1),(2),(NULL); "
	                          "CREATE TABLE st_b(k INTEGER); INSERT INTO st_b VALUES(1),(1),(2); "
	                          "CREATE TABLE st_c(k INTEGER); INSERT INTO st_c VALUES(1),(2)"));
	if (disabled) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='join_order'"));
	}

	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT a.k,b.k,c.k FROM st_a a JOIN st_b b ON a.k=b.k JOIN st_c c ON b.k=c.k");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	SearchBudget budget(*con.context, 1000000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(registry.GetRuleCount() > 0);
	REQUIRE(registry.GetRuleName(RuleId(0)) == "native_join_graph_alternatives");
	REQUIRE(rules.GetEnabledExplorationRules().size() == registry.GetRuleCount());
	SearchEngine engine(memo, statistics, budget, provider, pruning, 100000, &rules, true);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	vector<SearchStage> stages {{SearchStageId(10), vector<RuleId> {}},
	                            {SearchStageId(20), vector<RuleId> {RuleId(0)}}};
	auto result = engine.OptimizeStages(root, required, stages);
	REQUIRE(result.best);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(engine.GetStageResults().size() == 2);
	REQUIRE(engine.GetStageResults()[0].result.best);
	CHECK(engine.GetStageResults()[0].result.best->IsExecutable());
	bool early_transform = false;
	bool late_transform = false;
	bool early_implementation = false;
	unordered_set<idx_t> resumed;
	bool completed_after_wait = false;
	for (auto &event : engine.GetJobEvents()) {
		// With no active rules, a parent can finish exploration as soon as its children are ready.
		if ((event.stage == 10 || disabled) && event.key.type == SearchTaskType::EXPLORE_EXPRESSION) {
			if (event.type == SearchEventType::RESUMED) {
				resumed.insert(event.task.index);
			} else if (event.type == SearchEventType::YIELDED) {
				CHECK_FALSE(resumed.count(event.task.index));
			} else if (event.type == SearchEventType::COMPLETED) {
				completed_after_wait |= resumed.erase(event.task.index) != 0;
			}
		}
		if (event.type != SearchEventType::CREATED) {
			continue;
		}
		early_transform |= event.stage == 10 && event.key.type == SearchTaskType::TRANSFORM;
		late_transform |= event.stage == 20 && event.key.type == SearchTaskType::TRANSFORM;
		early_implementation |= event.stage == 10 && event.key.type == SearchTaskType::IMPLEMENT_EXPRESSION;
	}
	CHECK_FALSE(early_transform);
	CHECK(completed_after_wait);
	CHECK(resumed.empty());
	CHECK(late_transform == !disabled);
	CHECK(early_implementation);
	CHECK(rules.GetCandidateRecords().empty() == disabled);
	vector<bool> expected(registry.GetRuleCount(), false);
	CHECK(engine.GetStageResults()[0].exploration_rules == expected);
	expected[0] = !disabled;
	CHECK(engine.GetStageResults()[1].exploration_rules == expected);
	CHECK(result.best->key->statistics == statistics.GetVersion());
	CHECK(budget.GetConsumedWork() > 0);
	CHECK_FALSE(budget.IsExhausted());
	con.Rollback();
}

namespace {
void CheckStagePlan(Connection &con, PreparedStatement &prepared, PhysicalOperator &fixed,
                    const std::function<void(QueryResult &)> &check, idx_t count = 3) {
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		CHECK(&data.physical_plan->Root() == &fixed);
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto result = prepared.Execute();
		REQUIRE_NO_FAIL(*result);
		CHECK(result->GetTypes() ==
		      vector<LogicalType> {LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER});
		REQUIRE(result->Collection().Count() == count);
		check(*result);
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 2);
}

set<string> JoinStageTrees(const Memo &memo, GroupId root) {
	auto projection = memo.GetRepresentativeExpressionId(root);
	vector<TableIndex> inputs;
	for (const auto &item : memo.GetOperatorSnapshot(projection).GetOperator().expressions) {
		inputs.push_back(item->Cast<BoundColumnRefExpression>().Binding().table_index);
	}
	REQUIRE(inputs.size() == 3);
	std::function<set<string>(GroupId, idx_t)> collect = [&](GroupId group, idx_t depth) {
		REQUIRE(depth <= 2);
		set<string> shapes;
		for (auto expression : memo.GetLogicalGroupExpressions(group)) {
			const auto &snapshot = memo.GetOperatorSnapshot(expression);
			const auto &children = memo.GetChildGroups(expression);
			if (children.empty()) {
				REQUIRE(snapshot.GetOperator().type == LogicalOperatorType::LOGICAL_GET);
				auto entry = std::find(inputs.begin(), inputs.end(), snapshot.GetOutputBindings().at(0).table_index);
				REQUIRE(entry != inputs.end());
				shapes.insert(string(1, "abc"[entry - inputs.begin()]));
				continue;
			}
			REQUIRE(snapshot.GetOperator().type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
			REQUIRE(children.size() == 2);
			auto left = collect(children[0], depth + 1);
			auto right = collect(children[1], depth + 1);
			for (auto &l : left) {
				for (auto &r : right) {
					shapes.insert("(" + l + r + ")");
				}
			}
		}
		return shapes;
	};
	return collect(memo.GetChildGroups(projection).at(0), 0);
}
} // namespace

TEST_CASE("CBO reprices previously optimized groups after two staged projection merges",
          "[cbo][cbo_stage_sequence][cbo_merge_competition]") {
	const bool reverse = GENERATE(false, true);
	const bool pruning = GENERATE(false, true);
	const idx_t slice = GENERATE(1, 7, 10000);
	enum class Switch { NONE, STAGED, PUBLISHED };
	const auto cut = slice == 1 ? GENERATE(Switch::NONE, Switch::STAGED, Switch::PUBLISHED) : Switch::NONE;
	CAPTURE(reverse, pruning, slice, cut);
	DuckDB db(nullptr);
	Connection con(db);
	auto prepared = con.Prepare("SELECT 7,9,11");
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	const vector<int32_t> values {7, 9, 11};
	// Three equivalent roots with different depths and cyclically shifted output layouts.
	auto make_plan = [&](idx_t variant) {
		unique_ptr<LogicalOperator> plan = make_uniq<LogicalDummyScan>(TableIndex(0));
		for (idx_t level = 0; level < 3 - variant; level++) {
			vector<unique_ptr<Expression>> expressions;
			for (idx_t slot = 0; slot < values.size(); slot++) {
				expressions.push_back(
				    make_uniq<BoundConstantExpression>(Value::INTEGER(values[(slot + variant) % values.size()])));
			}
			auto node = make_uniq<LogicalProjection>(TableIndex(10 * (variant + 1) + level), std::move(expressions));
			node->children.push_back(std::move(plan));
			plan = std::move(node);
		}
		plan->ResolveOperatorTypes();
		return plan;
	};
	vector<GroupId> groups(3);
	vector<GroupExpressionId> roots(3);
	for (idx_t i = 0; i < 3; i++) {
		auto variant = reverse ? 2 - i : i;
		groups[variant] = memo.InsertLogicalPlan(make_plan(variant));
		roots[variant] = memo.GetRepresentativeExpressionId(groups[variant]);
	}
	idx_t staged = 0;
	NativeRuleRegistry registry;
	for (idx_t variant = 1; variant < 3; variant++) {
		NativeRuleDefinition rule;
		rule.name = "merge_projection_" + to_string(variant);
		rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
		                                                  {MemoPattern::CreateGroupPattern()});
		rule.legal = [&, variant](const MemoBinding &binding, NativeRuleContext &ctx) {
			return binding.expression == roots[variant - 1] &&
			       ctx.memo.ResolveGroup(groups[variant]) != ctx.memo.ResolveGroup(groups[0]);
		};
		rule.generate = [&, variant](const MemoBinding &, NativeRuleContext &ctx, NativeCandidateEmitter &emit) {
			vector<idx_t> mapping;
			for (idx_t i = 0; i < values.size(); i++) {
				mapping.push_back((i + variant) % values.size());
			}
			if (emit.EmitCandidate(NativeOperatorSnapshot::CaptureOperator(make_plan(variant)).snapshot,
			                       ctx.memo.GetChildGroups(roots[variant]), std::move(mapping))) {
				staged = variant;
			}
		};
		registry.RegisterRule(std::move(rule));
	}
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	SearchEngine engine(memo, statistics, budget, provider, pruning, 10000, &rules, true);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(groups[0], budget);
	vector<shared_ptr<const CostContext>> isolated;
	for (idx_t i = 0; i < groups.size(); i++) {
		auto initial = engine.OptimizeStages(groups[i], required, {{SearchStageId(0), vector<RuleId> {}}});
		REQUIRE(initial.outcome == SearchOutcome::COMPLETED);
		REQUIRE(initial.best);
		REQUIRE(initial.best->expression == roots[i]);
		if (i) {
			REQUIRE(initial.best->cost.total < isolated.back()->cost.total);
		}
		isolated.push_back(initial.best);
	}
	auto winner = isolated[0];
	for (idx_t variant = 1; variant < 3; variant++) {
		CAPTURE(variant);
		auto old = winner;
		bool switched = false;
		SearchResult result;
		for (idx_t attempt = 0; attempt < 2048; attempt++) {
			const auto before = budget.GetConsumedWork();
			result = engine.OptimizeStages(groups[0], required,
			                               {{SearchStageId(variant), vector<RuleId> {RuleId(variant - 1)}, slice}});
			REQUIRE(budget.GetConsumedWork() - before <= slice);
			REQUIRE(result.best);
			REQUIRE(result.best->IsExecutable());
			REQUIRE(result.best->key->statistics == statistics.GetVersion());
			if (result.outcome == SearchOutcome::COMPLETED) {
				break;
			}
			REQUIRE(result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
			const auto published = rules.GetCandidateRecords().size();
			if (!switched && ((cut == Switch::STAGED && staged == variant && published < variant) ||
			                  (cut == Switch::PUBLISHED && published == variant))) {
				auto masked =
				    engine.OptimizeStages(groups[0], required, {{SearchStageId(10 + variant), vector<RuleId> {}}});
				REQUIRE(masked.outcome == SearchOutcome::COMPLETED);
				REQUIRE(masked.best);
				REQUIRE(masked.best->expression == roots[published]);
				CHECK(masked.best->cost.total == isolated[published]->cost.total);
				REQUIRE(rules.GetCandidateRecords().size() == published);
				CHECK(memo.GetLogicalGroupExpressions(groups[0]).size() == published + 1);
				switched = true;
			}
		}
		CAPTURE(budget.GetConsumedWork(), budget.GetConsumedWork(SearchWork::SCHEDULE),
		        budget.GetConsumedWork(SearchWork::GENERATE), budget.GetConsumedWork(SearchWork::CONTEXT),
		        budget.GetConsumedWork(SearchWork::INSERT));
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(switched == (cut != Switch::NONE));
		REQUIRE(rules.GetCandidateRecords().size() == variant);
		REQUIRE(memo.ResolveGroup(groups[variant]) == memo.ResolveGroup(groups[0]));
		REQUIRE(memo.GetLogicalGroupExpressions(groups[0]).size() == variant + 1);
		REQUIRE_FALSE(old->key->statistics == statistics.GetVersion());
		REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, groups[0], *old, provider, budget),
		                    Catch::Contains("provider"));
		winner = result.best;
		CHECK(winner->expression == roots[variant]);
		CHECK(winner->cost.total == isolated[variant]->cost.total);
		auto &context = engine.GetOptimizationContext(winner->context);
		REQUIRE(context.state == OptimizationContextState::OPTIMIZED);
		if (!pruning) {
			for (idx_t i = 0; i <= variant; i++) {
				bool found = false;
				for (auto &cost : context.cost_contexts) {
					if (cost->expression == roots[i] && cost->IsExecutable()) {
						found = true;
						CHECK(cost->cost.total == isolated[i]->cost.total);
					}
				}
				CHECK(found);
			}
		}
	}
	vector<unique_ptr<PhysicalPlan>> plans;
	for (auto group : groups) {
		auto selection = NativePlanSelection::ExtractPhysicalTree(memo, group, *winner, provider, budget, *binder);
		plans.push_back(SealAndTranslate(*con.context, std::move(selection)));
	}
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.properties.always_require_rebind = false;
	con.Commit();
	for (idx_t variant = 0; variant < groups.size(); variant++) {
		CAPTURE(variant);
		owner.physical_plan = std::move(plans[variant]);
		CheckStagePlan(
		    con, *prepared, owner.physical_plan->Root(),
		    [&](QueryResult &rows) {
			    for (idx_t i = 0; i < values.size(); i++) {
				    CHECK(rows.Collection().GetValue(i, 0) == Value::INTEGER(values[(i + variant) % values.size()]));
			    }
		    },
		    1);
	}
}

TEST_CASE("CBO stage switches preserve published joins after an exploration stop",
          "[cbo][cbo_stage_sequence][cbo_stage_partial_join]") {
	const bool pruning = GENERATE(false, true);
	const bool resume_join = GENERATE(false, true);
	const bool deadline = GENERATE(false, true);
	const bool prior_stage = GENERATE(false, true);
	enum class FirstStop { NONE, WORK, TIME };
	const auto first_mode = GENERATE(FirstStop::NONE, FirstStop::WORK, FirstStop::TIME);
	const bool repeat_stop = first_mode != FirstStop::NONE;
	const bool first_deadline = first_mode == FirstStop::TIME;
	const bool triangle = GENERATE(false, true);
	CAPTURE(pruning, resume_join, deadline, prior_stage, repeat_stop, first_deadline, triangle);
	const idx_t timeout_ms = 250;
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t(k INTEGER, prev INTEGER, ancestor INTEGER); "
	                          "INSERT INTO t VALUES (0,NULL,NULL),(1,0,NULL),(2,1,0),(3,2,1),(4,3,2)"));
	string sql = "SELECT a.k,b.k,c.k FROM t a JOIN t b ON a.k=b.prev JOIN t c ON b.k=c.prev";
	if (triangle) {
		// The extra path (3,4,5) must be rejected by the third edge.
		REQUIRE_NO_FAIL(con.Query("INSERT INTO t VALUES (5,4,0)"));
		sql += " AND a.k=c.ancestor";
	}
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto uninterrupted = memo.CopyRepresentativePlan(root);
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	auto initial = memo.GetVersion();
	optional<idx_t> first_stop;
	optional<idx_t> stopped;
	idx_t retries = 0;
	NativeRuleDefinition barrier;
	barrier.name = "stop_after_join_publication";
	barrier.pattern = MemoPattern::CreateJoinRegionPattern();
	barrier.promise = [&](GroupExpressionId, NativeRuleContext &context) {
		if (stopped) {
			retries++;
		} else if (context.memo.GetVersion() != first_stop.value_or(initial)) {
			if (repeat_stop && !first_stop) {
				first_stop = context.memo.GetVersion();
			} else {
				stopped = context.memo.GetVersion();
			}
			if (stopped ? deadline : first_deadline) {
				std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms + 10));
			} else {
				while (context.budget.TryConsumeWork(SearchWork::MATCH)) {
				}
			}
		}
		return false;
	};
	barrier.legal = [](const MemoBinding &, NativeRuleContext &) {
		return false;
	};
	barrier.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(barrier));
	SearchBudget budget(*con.context, 1000000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	ImplementationEpochProvider provider(*con.context, memo, statistics, false);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	SearchEngine engine(memo, statistics, budget, provider, pruning, 100000, &rules, true);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	vector<RuleId> next;
	if (resume_join) {
		next.emplace_back(0);
	}
	const idx_t limit = 20000;
	SearchStage interrupted {SearchStageId(10), nullopt, limit};
	interrupted.stop_on_completion = !resume_join;
	if (deadline) {
		interrupted.time_limit_ms = timeout_ms;
	}
	vector<SearchStage> sequence;
	if (prior_stage) {
		sequence.push_back({SearchStageId(0), vector<RuleId> {}});
	}
	if (repeat_stop) {
		SearchStage first {SearchStageId(5), nullopt, limit};
		if (first_deadline) {
			first.time_limit_ms = timeout_ms;
		}
		sequence.push_back(first);
	}
	sequence.push_back(interrupted);
	sequence.push_back({SearchStageId(20), next});
	auto result = engine.OptimizeStages(root, required, sequence);
	REQUIRE(stopped);
	CHECK(retries == 0);
	auto &stages = engine.GetStageResults();
	REQUIRE(stages.size() == sequence.size());
	const auto &partial = stages[stages.size() - 2];
	const auto &resumed = stages.back();
	idx_t prior_work = 0;
	if (prior_stage) {
		const auto &prior = stages.front();
		REQUIRE(prior.result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(prior.result.best);
		CHECK(prior.result.best->key->statistics.memo == initial);
		CHECK(prior.result.best->key->statistics.memo != *stopped);
		CHECK(prior.result.best != result.best);
		prior_work = prior.optional_work;
	}
	const auto &versions = provider.seed_versions.at(root.index);
	CHECK(std::count(versions.begin(), versions.end(), initial) ==
	      (prior_stage && (repeat_stop ? first_deadline : deadline) ? 2 : 1));
	if (repeat_stop) {
		REQUIRE(first_stop);
		REQUIRE(*first_stop > initial);
		REQUIRE(*first_stop < *stopped);
		const auto &first = stages[stages.size() - 3];
		REQUIRE(first.result.outcome ==
		        (first_deadline ? SearchOutcome::STAGE_TIMEOUT_WITH_PLAN : SearchOutcome::STAGE_LIMIT_WITH_PLAN));
		REQUIRE(first.result.best);
		CHECK(first.result.best->IsExecutable());
		CHECK(first.result.best->key->stage == SearchStageId(5));
		CHECK(first.result.best->key->statistics.memo == *first_stop);
		CHECK(first.result.best != result.best);
		CHECK(first.optional_work > 0);
		CHECK((first.optional_work == limit) == !first_deadline);
		prior_work += first.optional_work;
		CHECK(std::count(versions.begin(), versions.end(), *first_stop) == (deadline ? 2 : 1));
	}
	CHECK(std::find(versions.begin(), versions.end(), *stopped) != versions.end());
	const auto expected = deadline ? SearchOutcome::STAGE_TIMEOUT_WITH_PLAN : SearchOutcome::STAGE_LIMIT_WITH_PLAN;
	CHECK(partial.optional_work > 0);
	CHECK((partial.optional_work == limit) == !deadline);
	CHECK(prior_work + partial.optional_work + resumed.optional_work == budget.GetConsumedWork());
	CHECK(partial.result.outcome == expected);
	auto &seed = partial.result.best;
	REQUIRE(seed);
	CHECK(seed->IsExecutable());
	CHECK(seed->key->stage == SearchStageId(10));
	CHECK(seed->key->statistics.memo == *stopped);
	CHECK(resumed.result.outcome == SearchOutcome::COMPLETED);
	vector<bool> expected_rules(registry.GetRuleCount(), false);
	expected_rules[0] = resume_join;
	CHECK(resumed.exploration_rules == expected_rules);
	CHECK(result.outcome == (first_deadline ? SearchOutcome::STAGE_TIMEOUT_WITH_PLAN : expected));
	REQUIRE(result.best);
	CHECK(result.best->IsExecutable());
	auto &later = resumed.result.best;
	REQUIRE(later);
	CHECK(later->IsExecutable());
	CHECK(later->key->stage == SearchStageId(20));
	CHECK(later->key->statistics == statistics.GetVersion());
	CHECK(result.best->key->implementations == provider.GetVersion());
	if (seed->key->statistics == statistics.GetVersion() && seed->key->implementations == provider.GetVersion()) {
		CHECK((result.best == seed || result.best == later));
		CHECK(result.best->cost.total == MinValue(seed->cost.total, later->cost.total));
	} else {
		CHECK(result.best == later);
	}
	CHECK(result.best->key->statistics == statistics.GetVersion());
	CHECK_FALSE(budget.IsExhausted());
	REQUIRE_FALSE(rules.GetCandidateRecords().empty());
	auto &record = rules.GetCandidateRecords().front();
	REQUIRE(record.memo_version <= *stopped);
	auto members = memo.GetLogicalGroupExpressions(record.insertion.group);
	CHECK(std::find(members.begin(), members.end(), record.insertion.expression) != members.end());
	bool transformed = false;
	for (auto &event : engine.GetJobEvents()) {
		if (event.stage == 20 && event.key.type == SearchTaskType::TRANSFORM) {
			transformed = true;
		}
	}
	CHECK(transformed == resume_join);
	if (resume_join) {
		Memo reference_memo;
		auto reference_root = reference_memo.InsertLogicalPlan(std::move(uninterrupted));
		SearchBudget reference_budget(*con.context, 1000000);
		NativeStatisticsProvider reference_stats(*con.context, reference_memo, reference_budget);
		PhysicalSearchSession reference_provider(*con.context, reference_memo, reference_stats);
		NativeRuleRegistry reference_registry;
		RegisterNativeJoinRules(reference_registry);
		NativeRuleSearch reference_rules(optimizer, reference_memo, reference_budget, reference_registry);
		SearchEngine reference_engine(reference_memo, reference_stats, reference_budget, reference_provider, false,
		                              100000, &reference_rules);
		auto reference_result = reference_engine.Optimize(reference_root, required);
		REQUIRE(reference_result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(reference_result.best);
		CHECK(result.best->cost.total == reference_result.best->cost.total);

		// Each connected pair can be joined first in either order.
		set<string> trees {"((ab)c)", "((ba)c)", "(c(ab))", "(c(ba))", "((bc)a)", "((cb)a)", "(a(bc))", "(a(cb))"};
		if (triangle) {
			trees.insert({"((ac)b)", "((ca)b)", "(b(ac))", "(b(ca))"});
		}
		CHECK(JoinStageTrees(memo, root) == trees);
		CHECK(JoinStageTrees(reference_memo, reference_root) == trees);
	}
	auto selection =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = SealAndTranslate(*con.context, std::move(selection));
	owner.names = planner.names;
	owner.types = planner.types;
	owner.properties = planner.properties;
	auto &fixed = owner.physical_plan->Root();
	con.Commit();
	CheckStagePlan(con, *prepared, fixed, [](QueryResult &rows) {
		set<int32_t> starts;
		for (idx_t row = 0; row < 3; row++) {
			const auto first = rows.Collection().GetValue(0, row).GetValue<int32_t>();
			REQUIRE(first >= 0);
			REQUIRE(first <= 2);
			starts.insert(first);
			CHECK(rows.Collection().GetValue(1, row) == Value::INTEGER(first + 1));
			CHECK(rows.Collection().GetValue(2, row) == Value::INTEGER(first + 2));
		}
		CHECK(starts.size() == 3);
	});
}

TEST_CASE("CBO stage rule policies reject invalid IDs and changes to a frozen identity",
          "[cbo][cbo_stage_sequence][cbo_a55_stage_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	SearchEngine engine(memo, statistics, budget, provider, true, 100000, &rules, true);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SECTION("unknown rule") {
		CHECK_THROWS_MATCHES(
		    engine.OptimizeStages(root, required,
		                          {{SearchStageId(1), vector<RuleId> {}},
		                           {SearchStageId(2), vector<RuleId> {RuleId(registry.GetRuleCount())}}}),
		    std::exception, ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("rule")));
		CHECK(engine.GetJobEvents().empty());
		CHECK(budget.GetConsumedWork() == 0);
	}
	SECTION("invalid rule identity") {
		CHECK_THROWS_MATCHES(engine.OptimizeStages(root, required, {{SearchStageId(1), vector<RuleId> {RuleId()}}}),
		                     std::exception, ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("rule")));
		CHECK(engine.GetJobEvents().empty());
		CHECK(budget.GetConsumedWork() == 0);
	}

	SECTION("duplicate rule") {
		CHECK_THROWS_MATCHES(
		    engine.OptimizeStages(root, required, {{SearchStageId(1), vector<RuleId> {RuleId(0), RuleId(0)}}}),
		    std::exception, ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("rule")));
		CHECK(engine.GetJobEvents().empty());
		CHECK(budget.GetConsumedWork() == 0);
	}
	SECTION("same identity with a different policy") {
		REQUIRE(engine.OptimizeStages(root, required, {{SearchStageId(1), vector<RuleId> {}}}).best);
		const auto before = budget.GetMandatoryWorkCount();
		CHECK_THROWS_MATCHES(engine.OptimizeStages(root, required, {{SearchStageId(1), vector<RuleId> {RuleId(0)}}}),
		                     std::exception, ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("stage")));
		// Validate the stage and its one rule before rejecting the policy change.
		CHECK(budget.GetMandatoryWorkCount() - before == 2);
	}
	con.Rollback();
}

TEST_CASE("CBO stage work limits preserve native plans and keep one query budget across stages",
          "[cbo][cbo_stage_sequence][cbo_a55_stage_budget]") {
	const auto stage_limit = GENERATE(0, 1, 32, 256, 2048);
	const auto query_limit = GENERATE(0, 1, 64, 500000);
	CAPTURE(stage_limit, query_limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE sb_a(k INTEGER); INSERT INTO sb_a VALUES(1),(2),(NULL); "
	                          "CREATE TABLE sb_b(k INTEGER); INSERT INTO sb_b VALUES(1),(1),(2); "
	                          "CREATE TABLE sb_c(k INTEGER); INSERT INTO sb_c VALUES(1),(2)"));
	const string sql = "SELECT a.k,b.k,c.k FROM sb_a a JOIN sb_b b ON a.k=b.k JOIN sb_c c ON b.k=c.k "
	                   "ORDER BY a.k,b.k,c.k";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	optional_ptr<PhysicalOperator> fixed;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		Optimizer optimizer(*planner.binder, *con.context);
		NativeRuleRegistry registry;
		RegisterNativeJoinRules(registry);
		SearchBudget budget(*con.context, query_limit);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		SearchEngine engine(memo, statistics, budget, provider, true, 100000, &rules, true);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto result = engine.OptimizeStages(root, required,
		                                    {{SearchStageId(10), nullopt, idx_t(stage_limit)}, {SearchStageId(20)}});
		REQUIRE(result.best);
		const auto &stages = engine.GetStageResults();
		REQUIRE_FALSE(stages.empty());
		CHECK(stages[0].optional_work <= idx_t(stage_limit));
		CHECK(budget.GetConsumedWork() <= idx_t(query_limit));
		idx_t charged = 0;
		for (auto &stage : stages) {
			charged += stage.optional_work;
			REQUIRE(stage.result.best);
			CHECK(stage.result.best->IsExecutable());
		}
		CHECK(charged == budget.GetConsumedWork());
		if (query_limit <= stage_limit) {
			CHECK(stages.size() == 1);
			CHECK(stages[0].result.outcome == SearchOutcome::BUDGET_WITH_PLAN);
		} else {
			REQUIRE(stages.size() == 2);
			if (stage_limit <= 32) {
				CHECK(stages[0].result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
			}
			if (stages[0].result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN) {
				CHECK(stages[0].optional_work == idx_t(stage_limit));
			} else {
				CHECK(stages[0].result.outcome == SearchOutcome::COMPLETED);
			}
			CHECK(stages[1].optional_work > 0);
		}
		const auto expected_outcome = budget.IsExhausted() ? SearchOutcome::BUDGET_WITH_PLAN
		                              : stages[0].result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN
		                                  ? SearchOutcome::STAGE_LIMIT_WITH_PLAN
		                                  : SearchOutcome::COMPLETED;
		CHECK(result.outcome == expected_outcome);
		if (stage_limit == 2048 && query_limit == 500000) {
			bool transformed = false;
			for (auto &event : engine.GetJobEvents()) {
				transformed |= event.stage == 10 && event.type == SearchEventType::STARTED &&
				               event.key.type == SearchTaskType::TRANSFORM;
			}
			CHECK(transformed);
		}
		CHECK(result.best->key->statistics == statistics.GetVersion());
		auto selection =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(*con.context, std::move(selection));
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		fixed = owner.physical_plan->Root();
	}
	con.Commit();
	CheckStagePlan(con, *prepared, *fixed, [](QueryResult &rows) {
		for (idx_t row = 0; row < 3; row++) {
			for (idx_t col = 0; col < 3; col++) {
				CHECK(rows.Collection().GetValue(col, row) == Value::INTEGER(row < 2 ? 1 : 2));
			}
		}
	});
}

TEST_CASE("CBO a locally stopped stage can search again without resetting the query counter",
          "[cbo][cbo_stage_sequence][cbo_a55_stage_budget]") {
	const auto local_limit = GENERATE(0, 1, 16);
	CAPTURE(local_limit);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto first = engine.OptimizeStages(root, required, {{SearchStageId(10), nullopt, idx_t(local_limit)}});
	REQUIRE(first.best);
	CHECK(first.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
	CHECK(budget.GetConsumedWork() == idx_t(local_limit));
	CHECK_FALSE(budget.IsExhausted());
	auto second = engine.Optimize(root, required, {}, SearchStageId(10));
	REQUIRE(second.best);
	CHECK(second.outcome == SearchOutcome::COMPLETED);
	CHECK(budget.GetConsumedWork() > idx_t(local_limit));
	CHECK_FALSE(budget.IsExhausted());
	con.Rollback();
}

TEST_CASE("CBO a stage without an incumbent can stop locally and let a later stage find a plan",
          "[cbo][cbo_stage_sequence][cbo_a55_stage_budget]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 2)};
	SearchEngine engine(memo, statistics, budget, provider);
	auto result =
	    engine.OptimizeStages(root, FrameworkRequest(), {{SearchStageId(10), nullopt, idx_t(0)}, {SearchStageId(20)}});
	REQUIRE(result.best);
	CHECK(result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
	REQUIRE(engine.GetStageResults().size() == 2);
	CHECK_FALSE(engine.GetStageResults()[0].result.best);
	CHECK(engine.GetStageResults()[0].result.outcome == SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN);
	CHECK(engine.GetStageResults()[0].optional_work == 0);
	CHECK(engine.GetStageResults()[1].result.best);
	CHECK(engine.GetStageResults()[1].result.outcome == SearchOutcome::COMPLETED);
	CHECK(engine.GetStageResults()[1].optional_work == budget.GetConsumedWork());
	CHECK_FALSE(budget.IsExhausted());
	con.Rollback();
}

TEST_CASE("CBO stage work scopes release their limit after cancellation or reentry errors",
          "[cbo][cbo_stage_sequence][cbo_a55_stage_budget]") {
	const auto cancel = GENERATE(false, true);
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
	auto incumbent = engine.CreateIncumbent(root, FrameworkRequest(), {}, SearchStageId(10));
	REQUIRE(incumbent);
	bool called = false;
	provider.on_templates = [&]() {
		called = true;
		if (cancel) {
			con.Interrupt();
			con.context->InterruptCheck();
		} else {
			engine.Optimize(root, FrameworkRequest(), {}, SearchStageId(10));
		}
	};
	CHECK_THROWS_MATCHES(engine.OptimizeStages(root, FrameworkRequest(), {{SearchStageId(10), nullopt, idx_t(1000)}}),
	                     std::exception,
	                     ExceptionMatches(cancel ? ExceptionType::INTERRUPT : ExceptionType::INTERNAL,
	                                      Catch::Contains(cancel ? "Interrupted" : "reenter")));
	CHECK(called);
	CHECK_FALSE(budget.IsExhausted());
	CHECK(budget.GetConsumedWork() > 0);
	CHECK(budget.GetRemainingWork() == 10000 - budget.GetConsumedWork());
	CHECK(engine.GetOptimizationContext(incumbent->context).best == incumbent);
	con.Rollback();
}

TEST_CASE("CBO stage cost targets cannot stop without a current complete selection",
          "[cbo][cbo_stage_sequence][cbo_a55_cost_threshold]") {
	const auto seed = GENERATE(false, true);
	const auto quota = GENERATE(0, 10000);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(1)));
	SearchBudget budget(*con.context, quota);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 2)};
	if (seed) {
		provider.seeds = {1};
	}
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.OptimizeStages(
	    root, FrameworkRequest(),
	    {{SearchStageId(10), nullopt, idx_t(0), std::numeric_limits<double>::max()}, {SearchStageId(20)}});
	CHECK((result.best != nullptr) == (seed || quota));
	const auto &stages = engine.GetStageResults();
	REQUIRE(stages.size() == (seed || !quota ? 1 : 2));
	CHECK((stages[0].result.best != nullptr) == seed);
	CHECK(stages[0].optional_work == 0);
	if (!quota) {
		CHECK(result.outcome == (seed ? SearchOutcome::BUDGET_WITH_PLAN : SearchOutcome::BUDGET_WITHOUT_PLAN));
		CHECK(budget.GetConsumedWork() == 0);
	} else if (seed) {
		CHECK(result.outcome == SearchOutcome::COST_THRESHOLD_WITH_PLAN);
		CHECK(budget.GetConsumedWork() == 0);
	} else {
		CHECK(result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
		CHECK(stages[0].result.outcome == SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN);
		CHECK(stages[1].result.outcome == SearchOutcome::COMPLETED);
		CHECK(budget.GetConsumedWork() > 0);
	}
	con.Rollback();
}

TEST_CASE("CBO rejects nonfinite or negative cost targets before any stage callbacks",
          "[cbo][cbo_stage_sequence][cbo_a55_cost_threshold]") {
	const auto threshold =
	    GENERATE(-1.0, std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity());
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(1)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	idx_t callbacks = 0;
	provider.on_templates = [&]() {
		callbacks++;
	};
	SearchEngine engine(memo, statistics, budget, provider);
	CHECK_THROWS_MATCHES(engine.OptimizeStages(root, FrameworkRequest(),
	                                           {{SearchStageId(10)}, {SearchStageId(20), nullopt, nullopt, threshold}}),
	                     std::exception, ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("cost")));
	CHECK(callbacks == 0);
	CHECK(budget.GetConsumedWork() == 0);
	CHECK(engine.GetContextCount() == 0);
	con.Rollback();
}

TEST_CASE("CBO freezes cost targets before callbacks and accepts a cost equal to the target",
          "[cbo][cbo_stage_sequence][cbo_a55_cost_threshold]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(1)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 2)};
	vector<SearchStage> stages {{SearchStageId(10), nullopt, nullopt, 2.0}, {SearchStageId(20)}};
	bool called = false;
	provider.on_templates = [&]() {
		called = true;
		stages[0].cost_threshold = 0;
	};
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.OptimizeStages(root, FrameworkRequest(), stages);
	REQUIRE(called);
	REQUIRE(result.best);
	CHECK(result.best->cost.total == 2);
	CHECK(result.outcome == SearchOutcome::COST_THRESHOLD_WITH_PLAN);
	CHECK(engine.GetStageResults().size() == 1);
	CHECK(budget.GetConsumedWork() > 0);
	CHECK_FALSE(budget.IsExhausted());
	con.Rollback();
}

TEST_CASE("CBO deep equal costs resume at the differing leaf", "[cbo][cbo_stage_sequence][cbo_deep_resume]") {
	const bool prune = GENERATE(false, true);
	const bool optional_seed = GENERATE(false, true);
	CAPTURE(prune, optional_seed);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	const idx_t depth = 20;
	struct RunResult {
		double cost;
		idx_t comparisons;
		idx_t requests;
		vector<idx_t> records;
	};
	auto run = [&](idx_t slice) {
		Memo memo;
		unique_ptr<LogicalOperator> plan = make_uniq<LogicalDummyScan>(TableIndex(0));
		for (idx_t i = 1; i <= depth; i++) {
			vector<unique_ptr<Expression>> expressions;
			expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(i)));
			auto projection = make_uniq<LogicalProjection>(TableIndex(i), std::move(expressions));
			projection->children.push_back(std::move(plan));
			plan = std::move(projection);
		}
		auto root = memo.InsertLogicalPlan(std::move(plan));
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		idx_t requests = 0;
		auto group = root;
		for (idx_t i = 0; i < depth; i++) {
			auto source = memo.GetRepresentativeExpressionId(group);
			group = memo.GetChildGroups(source)[0];
			auto parent = FrameworkLeaf(source, optional_seed && i == 0 ? 5 : 4, 1);
			parent.children = {group};
			parent.cost.operation = CostOperation::PROJECTION;
			parent.cost.inputs = {CostRelation()};
			parent.inputs = cbo::MakeFixtureInputs(
			    [&requests](idx_t, const OptimizationContextKey &, const vector<shared_ptr<const CostContext>> &) {
				    requests++;
				    return FrameworkRequest();
			    });
			if (optional_seed && i == 1) {
				auto alternate = parent;
				alternate.implementation = ImplementationId(6);
				alternate.physical_operator = PhysicalOperatorId(6);
				alternate.op = make_shared_ptr<TestPhysicalOperator>(alternate.physical_operator);
				provider.candidates.push_back(std::move(alternate));
			}
			provider.candidates.push_back(std::move(parent));
		}
		auto leaf = memo.GetRepresentativeExpressionId(group);
		provider.candidates.push_back(FrameworkLeaf(leaf, 1, 1));
		provider.candidates.push_back(FrameworkLeaf(leaf, 2, 1));
		provider.seeds = {4, 2, 6};
		provider.multiple_seed_alternatives = optional_seed;
		SearchEngine engine(memo, statistics, budget, provider, prune);
		idx_t stops = 0;
		for (;;) {
			auto before = budget.GetConsumedWork();
			auto result = engine.OptimizeStages(root, FrameworkRequest(), {{SearchStageId(9), nullopt, slice}});
			CHECK(budget.GetConsumedWork() - before <= slice);
			if (!optional_seed) {
				REQUIRE(result.best);
			}
			if (result.outcome == SearchOutcome::COMPLETED) {
				REQUIRE(result.best);
				auto winner = result.best;
				for (idx_t i = 0; i < depth; i++) {
					REQUIRE(winner->children.size() == 1);
					winner = winner->children.front();
				}
				CHECK(winner->implementation == ImplementationId(1));
				RunResult metrics {result.best->cost.total, engine.GetFrontierComparisonCount(), requests, {}};
				for (idx_t idx = 0; idx < engine.GetContextCount(); idx++) {
					metrics.records.push_back(
					    engine.GetOptimizationContext(OptimizationContextId(idx)).cost_contexts.size());
				}
				return metrics;
			}
			REQUIRE(result.outcome ==
			        (result.best ? SearchOutcome::STAGE_LIMIT_WITH_PLAN : SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN));

			CAPTURE(budget.GetConsumedWork(SearchWork::GENERATE), budget.GetConsumedWork(SearchWork::CONTEXT),
			        budget.GetConsumedWork(SearchWork::INSERT), budget.GetConsumedWork(SearchWork::DEPENDENCY));
			REQUIRE(++stops < (slice == 2 ? 6000 : 500));
		}
	};
	auto continuous = run(100000);
	for (idx_t slice : {2, 12}) {
		CAPTURE(slice);
		auto resumed = run(slice);
		CHECK(resumed.cost == continuous.cost);
		CHECK(resumed.comparisons == continuous.comparisons);
		CHECK(resumed.requests == continuous.requests);
		CHECK(resumed.records == continuous.records);
	}
	con.Rollback();
}

TEST_CASE("CBO late high priority enforcers remain eligible after damping",
          "[cbo][cbo_optimization_jobs][cbo_member_cursor]") {
	const idx_t slice = GENERATE(2, 11, 10000);
	const bool prune = GENERATE(false, true);
	CAPTURE(slice, prune);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(1)));
	auto source = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(source, 1, 1), FrameworkLeaf(source, 2, 1000, true),
	                       FrameworkSort(source, root)};
	idx_t requests = 0;
	provider.candidates.back().inputs = cbo::MakeFixtureInputs(
	    [&](idx_t, const OptimizationContextKey &, const vector<shared_ptr<const CostContext>> &) {
		    requests++;
		    return FrameworkRequest();
	    });
	provider.SetLevel(2, OptimizationLevel::HIGH);
	provider.SetLevel(3, OptimizationLevel::HIGH);
	SearchEngine engine(memo, statistics, budget, provider, prune, 100000, nullptr, true);

	idx_t stops = 0;
	for (;;) {
		auto before = budget.GetConsumedWork();
		auto result = engine.OptimizeStages(root, FrameworkRequest(true), {{SearchStageId(7), nullopt, slice}});
		CHECK(budget.GetConsumedWork() - before <= slice);
		if (result.outcome == SearchOutcome::COMPLETED) {
			REQUIRE(result.best);
			REQUIRE(result.best->enforcer);
			CHECK(memo.GetPhysicalExpression(result.best->physical_expression).optimization_level ==
			      OptimizationLevel::HIGH);
			CHECK(result.best->cost.total < 1000);
			REQUIRE(result.best->children.size() == 1);
			CHECK(result.best->children[0]->implementation == ImplementationId(1));
			auto &owner = engine.GetOptimizationContext(result.best->context);
			REQUIRE(owner.cost_contexts.size() == 3);
			CHECK(owner.cost_contexts[0]->implementation == ImplementationId(2));
			for (idx_t i = 1; i <= 2; i++) {
				auto &sort = owner.cost_contexts[i];
				CHECK(sort->implementation == ImplementationId(3));
				REQUIRE(sort->children.size() == 1);
				CHECK(sort->children[0]->implementation == ImplementationId(3 - i));
			}
			idx_t dispatched = 0;
			for (auto &event : engine.GetJobEvents()) {
				if (event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::ENFORCE) {
					dispatched++;
				}
			}
			CHECK(dispatched == 1);
			CHECK(requests == 1);
			// Two leaf descriptors and one sort with a single input and order key.
			CHECK(budget.GetConsumedWork(SearchWork::INSERT) == 8);
			break;
		}
		REQUIRE(slice < 10000);

		CAPTURE(budget.GetConsumedWork(SearchWork::GENERATE), budget.GetConsumedWork(SearchWork::CONTEXT),
		        budget.GetConsumedWork(SearchWork::INSERT), budget.GetConsumedWork(SearchWork::DEPENDENCY));
		REQUIRE(++stops < (slice == 2 ? 1100 : 100));
	}
	con.Rollback();
}

TEST_CASE("CBO pricing resumes across selected child costs and the pruning frontier",
          "[cbo][cbo_stage_sequence][cbo_price_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	constexpr idx_t width = 24;
	constexpr idx_t alternatives = 9;
	auto run = [&](idx_t slice, bool prune) {
		CAPTURE(slice, prune);
		Memo memo;
		vector<unique_ptr<LogicalOperator>> inputs;
		for (idx_t i = 0; i < width; i++) {
			inputs.push_back(FilterInputProjection(i + 1));
		}
		auto plan = make_uniq<LogicalSetOperation>(TableIndex(100), 1, std::move(inputs),
		                                           LogicalOperatorType::LOGICAL_UNION, true);
		plan->ResolveOperatorTypes();
		auto root = memo.InsertLogicalPlan(std::move(plan));
		auto expression = memo.GetRepresentativeExpressionId(root);
		auto children = memo.GetChildGroups(expression);
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		for (idx_t i = 0; i < width; i++) {
			provider.candidates.push_back(FrameworkLeaf(memo.GetRepresentativeExpressionId(children[i]), i + 1, 1));
		}
		idx_t finalized = 0;
		OptimizationContextId owner;
		for (idx_t i = 1; i <= alternatives; i++) {
			auto candidate = FrameworkLeaf(expression, width + i, double(i));
			candidate.children = children;
			candidate.inputs = cbo::MakeFixtureInputs(
			    [](idx_t, const OptimizationContextKey &, const vector<shared_ptr<const CostContext>> &) {
				    return FrameworkRequest();
			    });
			candidate.pricing = cbo::MakeFixturePrice([&, i](const CostContext &context, SearchBudget &, bool) {
				owner = context.context;
				finalized++;
				REQUIRE(finalized == i);
				FinalizedCandidate result;
				result.implementation = context.implementation;
				static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
				result.cost.operation = CostOperation::UNION_ALL;
				result.cost.inputs.resize(width);
				result.cost.extra_cpu_work = double(i);
				// Only the last two can dominate one another.
				result.cost.output.batch_rows = MinValue<idx_t>(i, alternatives - 1);
				return optional<FinalizedCandidate>(std::move(result));
			});
			provider.candidates.push_back(std::move(candidate));
		}
		SearchEngine engine(memo, statistics, budget, provider, prune);
		SearchResult result;
		vector<idx_t> pending(alternatives, 0);
		for (idx_t step = 0; step < 10000; step++) {
			const auto start = budget.GetConsumedWork();
			result = engine.OptimizeStages(root, FrameworkRequest(), {{SearchStageId(9), nullopt, slice}});
			REQUIRE(budget.GetConsumedWork() - start <= slice);
			if (result.outcome == SearchOutcome::COMPLETED) {
				break;
			}
			REQUIRE(result.outcome ==
			        (result.best ? SearchOutcome::STAGE_LIMIT_WITH_PLAN : SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN));
			if (slice == 1 && finalized) {
				// Each candidate can start collecting child costs before the next one is finalized.
				auto published = engine.GetOptimizationContext(owner).cost_contexts.size();
				REQUIRE(published <= finalized);
				for (idx_t i = published; i < finalized; i++) {
					pending[i]++;
				}
			}
		}
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		CHECK(result.best->implementation == ImplementationId(width + 1));
		CHECK(finalized == alternatives);
		const auto &context = engine.GetOptimizationContext(owner);
		REQUIRE(context.cost_contexts.size() == alternatives);
		CHECK(context.frontier.size() == alternatives - 1);
		for (idx_t i = 0; i < alternatives; i++) {
			if (slice == 1) {
				CHECK(pending[i] >= width);
			}
			auto &record = *context.cost_contexts[i];
			CHECK(record.implementation == ImplementationId(width + i + 1));
			CHECK(record.cost.child_cost == double(width));
			CHECK(record.cost.total == double(2 * width + i + 1));
			CHECK(record.pruned == (prune && i + 1 == alternatives));
		}
		return make_pair(budget.GetConsumedWork(SearchWork::GENERATE), engine.GetFrontierComparisonCount());
	};
	const auto full = run(100000, false);
	const auto pruned = run(100000, true);
	CHECK(full.second == 1);
	CHECK(pruned.second == full.second);
	CHECK(pruned.first == full.first + alternatives - 1);
	for (idx_t slice : {1, 7}) {
		CHECK(run(slice, false) == full);
		CHECK(run(slice, true) == pruned);
	}
	con.Rollback();
}

TEST_CASE("CBO frontier resumes across interleaved property groups and representative replacement",
          "[cbo][cbo_stage_sequence][cbo_price_resume]") {
	const bool prune = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto run = [&](idx_t slice) {
		CAPTURE(prune, slice);
		Memo memo;
		auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(1)));
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		auto add = [&](idx_t id, double work, double memory) {
			auto candidate = FrameworkLeaf(memo.GetRepresentativeExpressionId(root), id, work);
			candidate.cost.fixed_memory_bytes = memory;
			candidate.properties = cbo::MakeFixtureProperties(
			    [id](const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
				    DerivedProperties result;
				    static_cast<PlanProperties &>(result) = FrameworkRequest();
				    result.rewindability.rescan = id % 2 == 0;
				    return result;
			    });
			provider.candidates.push_back(std::move(candidate));
		};
		add(1, 6, 1);
		add(2, 2, 4);
		add(3, 4, 5);
		add(4, 1, 6);
		add(5, 3, 1); // Replaces 1 and 3 while both rescan plans survive.
		add(6, 4, 7);
		add(7, 5, 2);
		add(9, 3, 0);  // Ties 5 on cost. Less memory but a later implementation keeps both.
		add(11, 3, 0); // Ties 9 on cost and memory and loses the tie-break.
		SearchEngine engine(memo, statistics, budget, provider, prune);
		SearchResult result;
		for (idx_t step = 0; step < 10000; step++) {
			auto before = budget.GetConsumedWork();
			result = engine.OptimizeStages(root, FrameworkRequest(), {{SearchStageId(1), nullopt, slice}});
			REQUIRE(budget.GetConsumedWork() - before <= slice);
			if (result.outcome == SearchOutcome::COMPLETED) {
				break;
			}
			REQUIRE(result.outcome ==
			        (result.best ? SearchOutcome::STAGE_LIMIT_WITH_PLAN : SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN));
		}
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		CHECK(result.best->implementation == ImplementationId(4));
		const auto &owner = engine.GetOptimizationContext(result.best->context);
		CHECK(owner.cost_contexts.size() == provider.candidates.size());
		vector<idx_t> ids;
		for (auto &entry : owner.frontier) {
			ids.push_back(entry->implementation.index);
		}
		const vector<idx_t> expected {2, 4, 5, 9};
		CHECK(ids == expected);
		return make_pair(budget.GetConsumedWork(), engine.GetFrontierComparisonCount());
	};
	const auto full = run(100000);
	CHECK(run(1) == full);
	CHECK(run(7) == full);
	con.Rollback();
}

TEST_CASE("CBO same-stage retries retain progress through pricing", "[cbo][cbo_stage_sequence][cbo_stage_retry]") {
	const bool prune = GENERATE(false, true);
	const bool seed = GENERATE(false, true);
	const bool mixed = GENERATE(false, true);
	CAPTURE(prune, seed, mixed);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto run = [&](idx_t slice, bool finish_after_preparation) {
		Memo memo;
		auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(1)));
		auto source = memo.GetRepresentativeExpressionId(root);
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		const idx_t width = 48;
		for (idx_t id = 1; id <= width; id++) {
			provider.candidates.push_back(FrameworkLeaf(source, id, double(width + 1 - id)));
			if (mixed && id % 2 == 1) {
				provider.SetLevel(id, OptimizationLevel::HIGH);
			}
		}
		if (seed) {
			provider.seeds = {1};
		}
		SearchEngine engine(memo, statistics, budget, provider, prune, 100000, nullptr, true);
		const SearchStageId stage(11);
		auto result = engine.OptimizeStages(root, FrameworkRequest(), {{stage, nullopt, slice}});
		CHECK(budget.GetConsumedWork() <= slice);
		idx_t stops = 0;
		while (result.outcome != SearchOutcome::COMPLETED) {
			REQUIRE(result.outcome ==
			        (result.best ? SearchOutcome::STAGE_LIMIT_WITH_PLAN : SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN));
			REQUIRE(++stops < 100);
			if (finish_after_preparation && provider.enumerations) {
				CHECK(provider.enumerations < width);
				CHECK(engine.GetMemoState(root) >= MemoState::IMPLEMENTED);
				result = engine.Optimize(root, FrameworkRequest(), {}, stage);
				break;
			}
			auto before = budget.GetConsumedWork();
			result = engine.OptimizeStages(root, FrameworkRequest(), {{stage, nullopt, slice}});
			CHECK(budget.GetConsumedWork() - before <= slice);
		}
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		CHECK(result.best->implementation == ImplementationId(width));
		idx_t starts = 0;
		idx_t candidates = 0;
		for (auto &event : engine.GetJobEvents()) {
			if (event.type == SearchEventType::CREATED) {
				starts += event.key.type == SearchTaskType::MAIN;
				candidates += event.key.type == SearchTaskType::OPTIMIZE_EXPRESSION;
			}
		}
		CHECK(starts == 1);
		CHECK(candidates == width);
		auto &context = engine.GetOptimizationContext(result.best->context);
		REQUIRE(context.frontier.size() == 1);
		CHECK(context.frontier.front() == result.best);
		vector<pair<idx_t, double>> prices;
		for (auto &cost : context.cost_contexts) {
			prices.emplace_back(cost->implementation.index, cost->cost.total);
		}
		return make_pair(prices, budget.GetConsumedWork(SearchWork::GENERATE));
	};
	auto continuous = run(100000, false);
	auto prepared = run(32, true);
	CHECK(prepared.first == continuous.first);
	CHECK(prepared.second == continuous.second);
	for (idx_t slice : {17, 32, 49}) {
		CAPTURE(slice);
		auto resumed = run(slice, false);
		CHECK(resumed.first == continuous.first);
	}
	con.Rollback();
}

namespace {
template <idx_t SLOT, bool CHARGE>
class RefiningOperator final : public cbo::TypedPhysicalOperator<RefiningOperator<SLOT, CHARGE>> {
	class Task final : public cbo::InputRefinementTask {
	public:
		optional<RequiredProperties> Next(const CostContext &, SearchBudget &budget) override {
			if (CHARGE && !budget.TryConsumeWork(SearchWork::GENERATE)) {
				return nullopt;
			}
			return FrameworkRequest(true);
		}
	};

public:
	explicit RefiningOperator(PhysicalOperatorId family)
	    : cbo::TypedPhysicalOperator<RefiningOperator<SLOT, CHARGE>>(family) {
	}
	bool ReusesSeed() const override {
		return true;
	}
	optional<cbo::InputRefinement> Refinement() const override {
		return cbo::InputRefinement {SLOT, [](const Memo &, NativeStatisticsProvider &) {
			                             return make_uniq<Task>();
		                             }};
	}
	hash_t HashParameters() const override {
		return 0;
	}
	bool Equals(const RefiningOperator &) const {
		return true;
	}
};
} // namespace

TEST_CASE("CBO a physical operator can refine its second input alone", "[cbo][cbo_stage_retry][cbo_input_refinement]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(make_uniq<LogicalDummyScan>(TableIndex(0)),
	                                                                  make_uniq<LogicalDummyScan>(TableIndex(1))));
	auto source = memo.GetRepresentativeExpressionId(root);
	auto groups = memo.GetChildGroups(source);
	auto left = memo.GetRepresentativeExpressionId(groups[0]);
	auto right = memo.GetRepresentativeExpressionId(groups[1]);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto parent = FrameworkLeaf(source, 4, 1);
	parent.op = make_shared_ptr<RefiningOperator<1, true>>(parent.physical_operator);
	parent.children = groups;
	parent.cost.operation = CostOperation::NESTED_LOOP_JOIN;
	parent.cost.inputs = {CostRelation(), CostRelation()};
	parent.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
	const auto seed = GENERATE(false, true);
	if (seed) {
		provider.seeds = {1, 2, 4};
		parent.complete_for_template = true;
	}
	idx_t unordered_prices = 0;
	parent.pricing =
	    cbo::MakeFixturePrice([cost = parent.cost, &unordered_prices](const CostContext &plan, SearchBudget &, bool) {
		    FinalizedCandidate result;
		    result.implementation = ImplementationId(4);
		    static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
		    result.cost = cost;
		    const bool ordered = !plan.children.at(1)->properties.order.keys.empty();
		    unordered_prices += !ordered;
		    result.cost.extra_cpu_work = ordered ? 0 : 100;
		    return result;
	    });
	provider.candidates = {FrameworkLeaf(left, 1, 2), FrameworkLeaf(right, 2, 3), FrameworkSort(right, groups[1]),
	                       parent};
	SearchEngine engine(memo, statistics, budget, provider, false);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.best);
	CHECK(unordered_prices == 1);
	REQUIRE(result.best->children.size() == 2);
	CHECK(result.best->children[0]->key->required.order.keys.empty());
	CHECK(result.best->children[1]->enforcer);
	CHECK(result.best->children[1]->key->required.order == FrameworkRequest(true).order);
	con.Rollback();
}

TEST_CASE("CBO pruning preserves a producer request from a dominated materialization", "[cbo][cbo_pruning_prices]") {
	const auto pruning = GENERATE(false, true);
	const auto unordered_work = GENERATE(15, 25);
	CAPTURE(pruning, unordered_work);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto ref = make_uniq<LogicalCTERef>(TableIndex(1), TableIndex(77), vector<LogicalType> {LogicalType::INTEGER},
	                                    vector<Identifier> {"k"});
	auto root = memo.InsertLogicalPlan(
	    make_uniq<LogicalMaterializedCTE>("ct", TableIndex(77), 1, make_uniq<LogicalDummyScan>(TableIndex(0)),
	                                      std::move(ref), CTEMaterialize::CTE_MATERIALIZE_ALWAYS));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto groups = memo.GetChildGroups(expression);
	auto producer = memo.GetRepresentativeExpressionId(groups[0]);
	auto consumer = memo.GetRepresentativeExpressionId(groups[1]);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto parent = FrameworkLeaf(expression, 5, 12);
	parent.children = groups;
	parent.cost.operation = CostOperation::CTE;
	parent.cost.cte_policy = CTEExecutionPolicy::MATERIALIZE;
	parent.cost.cte_materialization_rows = 0;
	parent.cost.inputs = {CostRelation(), CostRelation()};
	parent.inputs = cbo::MakeFixtureInputs(
	    [](idx_t index, const OptimizationContextKey &key, const vector<shared_ptr<const CostContext>> &previous) {
		    ChildOptimizationRequest request(FrameworkRequest(false));
		    if (index == 1) {
			    auto inputs = key.inputs;
			    auto &producer = previous.at(0);
			    REQUIRE(producer);
			    inputs.cte_statistics.push_back({TableIndex(77), producer->statistics, producer->baseline_statistics});
			    inputs.cte_plans.push_back({TableIndex(77), producer, CTEExecutionPolicy::MATERIALIZE});
			    request.inputs = std::move(inputs);
		    }
		    return request;
	    });
	auto alternative = parent;
	alternative.implementation = ImplementationId(4);
	alternative.physical_operator = PhysicalOperatorId(4);
	alternative.op = make_shared_ptr<RefiningOperator<0, false>>(alternative.physical_operator);
	alternative.pricing =
	    cbo::MakeFixturePrice([cost = parent.cost, unordered_work](const CostContext &plan, SearchBudget &, bool) {
		    FinalizedCandidate result;
		    result.implementation = ImplementationId(4);
		    static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
		    result.cost = cost;
		    // Only the larger local cost exceeds the incumbent without the two children.
		    result.cost.extra_cpu_work = plan.children[0]->properties.order.keys.empty() ? unordered_work : 0;
		    return optional<FinalizedCandidate>(std::move(result));
	    });
	provider.candidates = {FrameworkLeaf(producer, 1, 2), FrameworkLeaf(consumer, 2, 2),
	                       FrameworkSort(producer, groups[0]), parent, alternative};
	provider.seeds = {1, 2, 5};
	SearchEngine engine(memo, statistics, budget, provider, pruning);
	auto result = engine.Optimize(root, FrameworkRequest());
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	CHECK(result.best->implementation == ImplementationId(4));
	// The sorted producer and consumer cost 12 and 2. The empty CTE still starts its pipeline.
	CHECK(result.best->cost.child_cost == 14);
	CHECK(result.best->cost.total == 15);
	CHECK(result.best->children[0]->enforcer);
	con.Rollback();
}

TEST_CASE("CBO every stage cut preserves child, enforcer and producer pricing",
          "[cbo][cbo_stage_sequence][cbo_stage_retry][cbo_pricing_recovery]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto run = [&](idx_t limit, bool recover = false) {
		Memo memo;
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
		auto plan = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
		plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		auto root = memo.InsertLogicalPlan(std::move(plan));
		auto source = memo.GetRepresentativeExpressionId(root);
		auto child = memo.GetChildGroups(source)[0];
		auto scan = memo.GetRepresentativeExpressionId(child);
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		FrameworkProvider provider(memo);
		auto parent = FrameworkLeaf(source, 4, 1);
		parent.op = make_shared_ptr<RefiningOperator<0, true>>(parent.physical_operator);
		parent.children = {child};
		parent.cost.operation = CostOperation::PROJECTION;
		parent.cost.inputs = {CostRelation()};
		parent.inputs =
		    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
		                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
		provider.candidates = {FrameworkLeaf(scan, 1, 2), FrameworkLeaf(scan, 2, 3), FrameworkSort(scan, child),
		                       parent};
		SearchEngine engine(memo, statistics, budget, provider, true, 100000, nullptr, true);
		const SearchStageId stage(7);
		vector<SearchStage> stages {{stage, nullopt, limit}};
		if (recover) {
			stages.front().stop_on_completion = true;
			stages.push_back({SearchStageId(8), vector<RuleId> {}});
			stages.back().resume_pricing = true;
		}
		auto result = engine.OptimizeStages(root, FrameworkRequest(), stages);
		if (recover) {
			auto &results = engine.GetStageResults();
			REQUIRE(results.size() == 2);
			CHECK(results.front().optional_work == limit);
			CHECK(result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
			CHECK(results.back().stage == SearchStageId(8));
			CHECK(results.back().optional_work + limit == budget.GetConsumedWork());
			CHECK(results.back().result.outcome == SearchOutcome::COMPLETED);
		} else if (limit < 10000) {
			REQUIRE(budget.GetConsumedWork() == limit);
			REQUIRE(result.outcome ==
			        (result.best ? SearchOutcome::STAGE_LIMIT_WITH_PLAN : SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN));
			result = engine.Optimize(root, FrameworkRequest(), {}, stage);
		}
		if (!recover) {
			REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		}
		REQUIRE(result.best);
		CHECK(result.best->key->stage == (limit ? stage : SearchStageId(8)));
		REQUIRE(result.best->children.size() == 1);
		REQUIRE(result.best->children[0]->implementation == ImplementationId(1));
		idx_t main_jobs = 0;
		idx_t completed = 0;
		idx_t producer = 0;
		idx_t enforcer = 0;
		for (auto &event : engine.GetJobEvents()) {
			if (event.type == SearchEventType::CREATED) {
				main_jobs += event.key.type == SearchTaskType::MAIN;
				producer += event.key.type == SearchTaskType::REFINE_INPUT;
				enforcer += event.key.type == SearchTaskType::ENFORCE;
			} else if (event.type == SearchEventType::COMPLETED && event.key.type == SearchTaskType::MAIN) {
				completed++;
			}
		}
		REQUIRE(main_jobs == (limit ? 1 : 2));
		REQUIRE(completed == 1);
		REQUIRE(producer == 1);
		REQUIRE(enforcer == 1);
		vector<pair<idx_t, double>> prices;
		for (idx_t i = 0; i < engine.GetContextCount(); i++) {
			auto &context = engine.GetOptimizationContext(OptimizationContextId(i));
			if (!limit && context.key->stage == stage) {
				// The empty first slice bound its root but did not implement it.
				CHECK(context.key->group == root);
				CHECK(context.state == OptimizationContextState::UNOPTIMIZED);
				CHECK(context.cost_contexts.empty());
				CHECK_FALSE(context.best);
				continue;
			}
			CHECK(context.key->stage == result.best->key->stage);
			REQUIRE(context.state == OptimizationContextState::OPTIMIZED);
			for (auto &cost : context.cost_contexts) {
				prices.emplace_back(cost->implementation.index, cost->cost.total);
			}
			REQUIRE(context.best);
			prices.emplace_back(context.best->implementation.index, context.best->cost.total);
		}
		return make_pair(budget.GetConsumedWork(), prices);
	};
	auto continuous = run(10000);
	CHECK(run(continuous.first - 1, true) == continuous);
	CHECK(run(0, true).second == continuous.second);
	for (idx_t limit = 1; limit < continuous.first; limit++) {
		CAPTURE(limit);
		auto resumed = run(limit);
		REQUIRE(resumed.second == continuous.second);
	}
	con.Rollback();
}

TEST_CASE("CBO suspended root preparation requires the same request and Memo revision",
          "[cbo][cbo_stage_sequence][cbo_stage_retry]") {
	const string scenario = GENERATE("same", "stage", "provider", "environment", "memo");
	CAPTURE(scenario);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(1)));
	auto source = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(source, 1, 1), FrameworkLeaf(source, 2, 2), FrameworkLeaf(source, 3, 3)};
	provider.on_enumerate = [&]() {
		if (provider.enumerations == 2) {
			while (budget.TryConsumeWork(SearchWork::CONTEXT)) {
			}
		}
	};
	SearchEngine engine(memo, statistics, budget, provider, false, 100000, nullptr, true);
	auto interrupted = engine.OptimizeStages(root, FrameworkRequest(), {{SearchStageId(11), nullopt, 256}});
	REQUIRE(interrupted.outcome == SearchOutcome::STAGE_LIMIT_WITHOUT_PLAN);
	REQUIRE(provider.enumerations == 2);
	SearchEnvironment environment;
	if (scenario == "provider") {
		provider.version++;
	} else if (scenario == "environment") {
		environment.resources.memory_limit_bytes = 1048576;
	} else if (scenario == "memo") {
		auto revision = memo.GetRevision();
		memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(2)));
		REQUIRE(memo.GetRevision() != revision);
	}
	auto result = engine.Optimize(root, FrameworkRequest(), environment, SearchStageId(scenario == "stage" ? 12 : 11));
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	CHECK(result.best->implementation == ImplementationId(1));
	CHECK(provider.enumerations == (scenario == "same" ? 4 : 5));
	con.Rollback();
}

TEST_CASE("CBO resumes optional child seed pricing without publishing after the deadline",
          "[cbo][cbo_stage_sequence][cbo_seed_price]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(1)));
	auto projection = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
	projection->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto root = memo.InsertLogicalPlan(std::move(projection));
	auto source = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(source)[0];
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto parent = FrameworkLeaf(source, 2, 1);
	parent.children = {child};
	parent.cost.operation = CostOperation::PROJECTION;
	parent.cost.inputs = {CostRelation()};
	parent.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
	auto leaf = FrameworkLeaf(memo.GetRepresentativeExpressionId(child), 1, 7);
	const idx_t timeout_ms = 250;
	idx_t calls = 0;
	OptimizationContextId owner;
	CostContextId seed;
	leaf.pricing = cbo::MakeFixturePrice([&](const CostContext &context, SearchBudget &, bool initial) {
		if (initial) {
			calls++;
			owner = context.context;
			seed = context.id;
			std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms + 10));
		}
		FinalizedCandidate result;
		result.implementation = context.implementation;
		static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
		result.cost.extra_cpu_work = 7;
		return optional<FinalizedCandidate>(std::move(result));
	});
	provider.candidates = {parent, leaf};
	provider.seeds = {1};
	SearchEngine engine(memo, statistics, budget, provider);
	const SearchStageId stage(11);
	auto result = engine.OptimizeStages(root, FrameworkRequest(), {{stage, nullopt, nullopt, nullopt, timeout_ms}});
	REQUIRE(result.outcome == SearchOutcome::STAGE_TIMEOUT_WITHOUT_PLAN);
	REQUIRE(calls == 1);
	auto &context = engine.GetOptimizationContext(owner);
	CHECK(context.cost_contexts.empty());
	CHECK_FALSE(context.seed_plan);
	CHECK_FALSE(context.best);
	CHECK(context.frontier.empty());
	auto resumed = engine.Optimize(root, FrameworkRequest(), {}, stage);
	REQUIRE(resumed.outcome == SearchOutcome::COMPLETED);
	REQUIRE(resumed.best);
	REQUIRE(resumed.best->children.size() == 1);
	CHECK(resumed.best->children[0]->cost.total == 7);
	REQUIRE(context.seed_plan);
	CHECK(context.seed_plan->id == seed);
	CHECK(calls == 1);
	con.Rollback();
}

TEST_CASE("CBO stops before publishing a cost when the stage expires after finalization",
          "[cbo][cbo_stage_sequence][cbo_cost_poll]") {
	class Provider : public FrameworkProvider {
	public:
		using FrameworkProvider::FrameworkProvider;
		idx_t GetVersion() const override {
			// The first check validates finalize, the next one starts pricing the selected plan.
			if (after_finalize && ++checks == 2) {
				after_finalize();
			}
			return FrameworkProvider::GetVersion();
		}
		mutable idx_t checks = 0;
		std::function<void()> after_finalize;
	};
	const auto cancel = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	Provider provider(memo);
	auto leaf = FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 7);
	const idx_t timeout_ms = 250;
	idx_t calls = 0;
	OptimizationContextId owner;
	leaf.pricing = cbo::MakeFixturePrice([&](const CostContext &context, SearchBudget &, bool) {
		calls++;
		owner = context.context;
		provider.after_finalize = [&]() {
			if (cancel) {
				con.Interrupt();
			} else {
				std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms + 10));
			}
		};
		FinalizedCandidate result;
		result.implementation = context.implementation;
		static_cast<PlanProperties &>(result.properties) = FrameworkRequest();
		result.cost.extra_cpu_work = 7;
		return optional<FinalizedCandidate>(std::move(result));
	});
	provider.candidates.push_back(std::move(leaf));
	SearchEngine engine(memo, statistics, budget, provider);
	const SearchStageId stage(10);
	auto run = [&]() {
		return engine.OptimizeStages(root, FrameworkRequest(), {{stage, nullopt, nullopt, nullopt, timeout_ms}});
	};
	if (cancel) {
		REQUIRE_THROWS_MATCHES(run(), std::exception,
		                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
	} else {
		const auto result = run();
		CHECK(result.outcome == SearchOutcome::STAGE_TIMEOUT_WITHOUT_PLAN);
		CHECK_FALSE(result.best);
	}
	REQUIRE(provider.checks >= 2);
	CHECK(engine.GetOptimizationContext(owner).cost_contexts.empty());
	CHECK_FALSE(budget.IsExhausted());
	if (!cancel) {
		auto resumed = engine.Optimize(root, FrameworkRequest(), {}, stage);
		REQUIRE(resumed.outcome == SearchOutcome::COMPLETED);
		REQUIRE(resumed.best);
		CHECK(resumed.best->cost.total == 7);
		CHECK(engine.GetOptimizationContext(owner).cost_contexts.size() == 1);
	}
	CHECK(calls == 1);
	con.Rollback();
}

TEST_CASE("CBO timed stages stop without exhausting the query and can resume the same identity",
          "[cbo][cbo_stage_sequence][cbo_a55_stage_time]") {
	const auto seed = GENERATE(false, true);
	const auto quota = GENERATE(0, 10000);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(1)));
	SearchBudget budget(*con.context, quota);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 2)};
	if (seed) {
		provider.seeds = {1};
	}
	SearchEngine engine(memo, statistics, budget, provider);
	auto result =
	    engine.OptimizeStages(root, FrameworkRequest(), {{SearchStageId(10), nullopt, nullopt, nullopt, idx_t(0)}});
	CHECK((result.best != nullptr) == seed);
	CHECK(budget.GetConsumedWork() == 0);
	if (!quota) {
		CHECK(result.outcome == (seed ? SearchOutcome::BUDGET_WITH_PLAN : SearchOutcome::BUDGET_WITHOUT_PLAN));
		CHECK(budget.IsExhausted());
	} else {
		CHECK(result.outcome ==
		      (seed ? SearchOutcome::STAGE_TIMEOUT_WITH_PLAN : SearchOutcome::STAGE_TIMEOUT_WITHOUT_PLAN));
		CHECK_FALSE(budget.IsExhausted());
		CHECK(budget.GetRemainingWork() == idx_t(quota));
		auto resumed = engine.Optimize(root, FrameworkRequest(), {}, SearchStageId(10));
		REQUIRE(resumed.best);
		CHECK(resumed.outcome == SearchOutcome::COMPLETED);
		CHECK(resumed.best->cost.total == 2);
		CHECK(budget.GetConsumedWork() > 0);
	}
	con.Rollback();
}

TEST_CASE("CBO a real finite stage deadline preserves a frozen later policy and never publishes a half plan",
          "[cbo][cbo_stage_sequence][cbo_a55_stage_time]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(1)));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	provider.candidates = {FrameworkLeaf(memo.GetRepresentativeExpressionId(root), 1, 2)};
	vector<SearchStage> stages {{SearchStageId(10), nullopt, nullopt, nullopt, idx_t(100)}, {SearchStageId(20)}};
	bool called = false;
	provider.on_templates = [&]() {
		if (!called) {
			called = true;
			stages[1].time_limit_ms = 0;
			std::this_thread::sleep_for(std::chrono::milliseconds(110));
		}
	};
	SearchEngine engine(memo, statistics, budget, provider, true, 100000, nullptr, true);
	auto result = engine.OptimizeStages(root, FrameworkRequest(), stages);
	REQUIRE(called);
	REQUIRE(result.best);
	const auto &finished = engine.GetStageResults();
	REQUIRE(finished.size() == 2);
	CHECK(finished[0].result.outcome == SearchOutcome::STAGE_TIMEOUT_WITHOUT_PLAN);
	CHECK_FALSE(finished[0].result.best);
	CHECK(finished[0].optional_work > 0);
	CHECK(finished[1].result.outcome == SearchOutcome::COMPLETED);
	CHECK(finished[1].result.best == result.best);
	CHECK(result.outcome == SearchOutcome::STAGE_TIMEOUT_WITH_PLAN);
	CHECK(result.best->cost.total == 2);
	CHECK_FALSE(budget.IsExhausted());
	CHECK(finished[0].optional_work + finished[1].optional_work == budget.GetConsumedWork());
	for (auto &event : engine.GetJobEvents()) {
		if (event.stage == 10 && event.key.type == SearchTaskType::OPTIMIZE && event.type == SearchEventType::STATE) {
			CHECK(event.state != idx_t(GroupOptimizationState::COMPLETED));
		}
	}
	con.Rollback();
}

TEST_CASE("CBO stage timers release after cancellation or reentry errors",
          "[cbo][cbo_stage_sequence][cbo_a55_stage_time]") {
	const auto cancel = GENERATE(false, true);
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
	auto incumbent = engine.CreateIncumbent(root, FrameworkRequest(), {}, SearchStageId(10));
	REQUIRE(incumbent);
	bool called = false;
	provider.on_templates = [&]() {
		called = true;
		if (cancel) {
			con.Interrupt();
			con.context->InterruptCheck();
		} else {
			engine.Optimize(root, FrameworkRequest(), {}, SearchStageId(10));
		}
	};
	CHECK_THROWS_MATCHES(engine.OptimizeStages(root, FrameworkRequest(),
	                                           {{SearchStageId(10), nullopt, nullopt, nullopt, idx_t(100000)}}),
	                     std::exception,
	                     ExceptionMatches(cancel ? ExceptionType::INTERRUPT : ExceptionType::INTERNAL,
	                                      Catch::Contains(cancel ? "Interrupted" : "reenter")));
	CHECK(called);
	CHECK_FALSE(budget.IsExhausted());
	CHECK(budget.GetConsumedWork() > 0);
	CHECK(budget.GetRemainingWork() == 10000 - budget.GetConsumedWork());
	CHECK(engine.GetOptimizationContext(incumbent->context).best == incumbent);
	con.Rollback();
}

TEST_CASE("Conditional CTE estimates inside the budget compete on cost without hiding deferred children",
          "[cbo][cbo_conditional_admission]") {
	const auto pruning = GENERATE(false, true);
	const auto strict = GENERATE(false, true);
	const auto source_deferred = GENERATE(false, true);
	const auto memory = GENERATE(67.0, 68.0, std::numeric_limits<double>::max());
	const auto saturated = memory == std::numeric_limits<double>::max();
	CAPTURE(pruning, strict, source_deferred, memory, saturated);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto plan = make_uniq<LogicalCrossProduct>(make_uniq<LogicalDummyScan>(TableIndex(0)),
	                                           make_uniq<LogicalDummyScan>(TableIndex(1)));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto children = memo.GetChildGroups(expression);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	FrameworkProvider provider(memo);
	auto producer = FrameworkLeaf(memo.GetRepresentativeExpressionId(children[0]), 1, 0);
	producer.cost.output = saturated ? CostRelation {1, 1, std::numeric_limits<double>::max()} : CostRelation {8, 8, 8};
	producer.cost.fixed_memory_bytes = 4;
	producer.cost.memory_check_deferred = source_deferred;
	auto admitted = producer;
	admitted.implementation = ImplementationId(2);
	admitted.physical_operator = PhysicalOperatorId(2);
	admitted.op = make_shared_ptr<TestPhysicalOperator>(admitted.physical_operator);
	admitted.cost.extra_cpu_work = 100;
	admitted.cost.memory_check_deferred = false;
	auto query = FrameworkLeaf(memo.GetRepresentativeExpressionId(children[1]), 3, 0);
	query.cost.output = {1, 1, 4};
	auto conditional = FrameworkLeaf(expression, 10, 0);
	conditional.children = children;
	conditional.cost.operation = CostOperation::CTE;
	conditional.cost.inputs = {producer.cost.output, query.cost.output};
	conditional.cost.output = {1, 1, 8};
	conditional.cost.memory_check_deferred = true;
	conditional.inputs =
	    cbo::MakeFixtureInputs([](idx_t, const OptimizationContextKey &,
	                              const vector<shared_ptr<const CostContext>> &) { return FrameworkRequest(); });
	auto normal = conditional;
	normal.implementation = ImplementationId(20);
	normal.physical_operator = PhysicalOperatorId(20);
	normal.op = make_shared_ptr<TestPhysicalOperator>(normal.physical_operator);
	normal.cost.operation = CostOperation::NESTED_LOOP_JOIN;
	normal.cost.extra_cpu_work = 1000;
	normal.cost.memory_check_deferred = false;
	provider.candidates = {producer, admitted, query, conditional, normal};
	provider.seeds = {1, 3, 10};
	SearchEngine engine(memo, statistics, budget, provider, pruning);
	SearchEnvironment environment;
	environment.resources.memory_limit_bytes = saturated ? std::numeric_limits<double>::max() : memory;
	environment.resources.require_known_memory = strict;
	auto result = engine.Optimize(root, FrameworkRequest(), environment);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	CHECK(result.best->implementation == ImplementationId(!saturated && !strict && memory == 68 ? 10 : 20));
	CHECK(result.best->children[0]->implementation == ImplementationId(source_deferred ? 2 : 1));
	if (!saturated && !strict && memory == 68) {
		CHECK(result.best->cost.memory_check_deferred);
		CHECK(result.best->cost.memory_is_estimate);
		CHECK(result.best->cost.peak_memory_bytes == 68);
	}
	con.Rollback();
}
