#include "cbo_test_helpers.hpp"
#include "duckdb/optimizer/cbo/engine/physical_search_session.hpp"
#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/execution/operator/join/physical_cross_product.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/optimizer/cbo/operators/physical_multi.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/optimizer/cbo/xforms/exploration_publication.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "duckdb/optimizer/cbo/search/search_scheduler.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/planner.hpp"

using namespace duckdb;

namespace {
class ProductDefinition final : public cbo::PublishedOperator {
public:
	using PublishedOperator::PublishedOperator;

	static vector<InputConsumption> InputModes() {
		return {InputConsumption::STREAM, InputConsumption::DRAIN};
	}

	vector<idx_t> ChildOptimizationOrder() const override {
		return {1, 0};
	}

	cbo::InputRole Role(idx_t slot) const override {
		return slot == 0 ? cbo::InputRole::PROBE : cbo::InputRole::BUILD;
	}

	cbo::SourceBehavior Sources() const override {
		return cbo::SourceBehavior::PROBE;
	}

	void RequireInput(idx_t slot, const RequiredProperties &parent, RequiredProperties &input) const override {
		if (!slot) {
			input.single_source = parent.single_source;
		} else if (version.version == 2) {
			input.order.keys = {{0, OrderType::DESCENDING, OrderByNullType::NULLS_LAST, ""}};
			input.order.scope = PropertyScope::GLOBAL;
		}
	}

	void DeriveProperties(const vector<reference<const DerivedProperties>> &inputs,
	                      DerivedProperties &output) const override {
		auto &probe = inputs.at(0).get();
		output.single_source = probe.single_source;
		output.native_single_source = probe.native_single_source;
		output.source_batch_index = probe.source_batch_index;
		output.native_source_batch_index = probe.native_source_batch_index;
		output.native_source_order = probe.native_source_order;
		output.preserve_source_order = probe.preserve_source_order;
	}
};

class ProductQuote final : public cbo::LocalCostModel {
public:
	explicit ProductQuote(double price_p) : price(price_p) {
	}

	cbo::LocalCost Estimate(const cbo::LocalCostInput &input) const override {
		const auto &probe = input.inputs.at(0);
		const auto &build = input.inputs.at(1);
		const auto bytes = build.local_rows * build.width_bytes;
		return {probe.local_rows * build.local_rows * price, bytes, 0, 0, bytes, bytes};
	}

private:
	double price;
};

class BoundProduct final : public cbo::SnapshotOperator<BoundProduct, LogicalCrossProduct> {
public:
	BoundProduct(PhysicalOperatorId family, const Memo &memo, const MemoBinding &binding, bool discounted)
	    : SnapshotOperator(family, memo.GetLogicalExpressionIdentity(binding.expression),
	                       memo.GetOperatorSnapshotOwner(binding.expression)),
	      lhs(binding.children.at(0).expression), rhs(binding.children.at(1).expression), discounted(discounted),
	      model(discounted ? 0.01 : 1e6) {
	}
	const GroupExpressionId lhs, rhs;
	const bool discounted;
	const ProductQuote model;
	bool Equals(const BoundProduct &other) const {
		return lhs == other.lhs && rhs == other.rhs && discounted == other.discounted &&
		       SnapshotOperator::Equals(other);
	}
	hash_t HashParameters() const override {
		auto hash = CombineHash(SnapshotOperator::HashParameters(), Hash(lhs.index));
		return CombineHash(CombineHash(hash, Hash(rhs.index)), Hash(discounted));
	}
	bool AcceptsArity(idx_t arity) const override {
		return arity == 2;
	}
	bool RequiresOriginalInputs() const override {
		return true;
	}
	cbo::OutputLayout Layout() const override {
		return cbo::OutputLayout::Concatenate();
	}
	cbo::InputRole Role(idx_t slot) const override {
		return slot ? cbo::InputRole::BUILD : cbo::InputRole::PROBE;
	}
	cbo::SourceBehavior Sources() const override {
		return cbo::SourceBehavior::PROBE;
	}
	cbo::SourceContract SourceProperties() const override {
		return cbo::SourceContract::Forward(cbo::SourceRouting::PROBE);
	}
	void ConfigureCost(CostInput &input) const override {
		input.operation = CostOperation::NESTED_LOOP_JOIN;
		input.variable_state = true;
	}
	shared_ptr<const cbo::CostProgram> PrepareCost(const NativeScalarProperties &scalar) const override {
		return cbo::CrossProductCost(scalar);
	}
	optional_ptr<const cbo::LocalCostModel> CostModel() const override {
		return model;
	}
	optional_ptr<const cbo::ExecutionMapping> Mapping() const override {
		return cbo::CrossProductMapping();
	}
};

struct ProductCatalog {
	idx_t generation = 2;
	idx_t revoked = 0;
	idx_t binds = 0;
	idx_t bound = 0;
	bool fail_bind = false;
	bool fail_build = false;
	weak_ptr<idx_t> lease;
};

class LeasedProduct final : public PhysicalCrossProduct {
public:
	LeasedProduct(PhysicalPlan &plan, vector<LogicalType> types, PhysicalOperator &probe, PhysicalOperator &build,
	              idx_t rows, shared_ptr<idx_t> lease_p)
	    : PhysicalCrossProduct(plan, std::move(types), probe, build, rows), lease(std::move(lease_p)) {
	}
	string GetName() const override {
		return "LEASED_PRODUCT_" + to_string(*lease);
	}

private:
	shared_ptr<idx_t> lease;
};

cbo::PhysicalPublication ProductSnapshot(const shared_ptr<ProductCatalog> &catalog, idx_t discounted, bool quoted) {
	cbo::PhysicalPublication snapshot;
	snapshot.Define<ProductDefinition>();
	snapshot.name = "product";
	snapshot.provider = "binary_test";
	snapshot.family = PhysicalOperatorId(1200);
	snapshot.generation = catalog->generation;
	snapshot.abi = 7;
	snapshot.pattern = {LogicalCrossProduct::TYPE};
	snapshot.supports = [](const vector<reference<const LogicalOperator>> &ops) {
		return ops.size() == 1 &&
		       ops.front().get().types == vector<LogicalType> {LogicalType::BIGINT, LogicalType::BIGINT};
	};
	for (idx_t id = 1; id <= snapshot.generation; id++) {
		cbo::PublishedVersion entry;
		entry.abi = snapshot.abi;
		entry.version = id;
		entry.evidence = id + snapshot.generation * 10;
		if (quoted) {
			entry.model = make_shared_ptr<ProductQuote>(id == discounted ? 0.01 : 1e6);
		}
		entry.bind = [id, catalog](ClientContext &, LogicalOperator &logical,
		                           vector<unique_ptr<LogicalOperator>> &covered) -> cbo::PublishedFactory {
			catalog->binds++;
			if (catalog->revoked == id) {
				return {};
			}
			REQUIRE(covered.empty());
			auto lease = make_shared_ptr<idx_t>(id);
			catalog->lease = lease;
			if (catalog->fail_bind) {
				throw InvalidInputException("Product binding failed");
			}
			catalog->bound = id;
			return [types = logical.types, rows = logical.estimated_cardinality, lease,
			        catalog](PhysicalPlanGenerator &generator,
			                 const cbo::ExecutionMapping::Inputs &inputs) -> PhysicalOperator & {
				REQUIRE(inputs.size() == 2);
				auto &product = generator.Make<LeasedProduct>(types, inputs[0].get(), inputs[1].get(), rows, lease);
				if (catalog->fail_build) {
					throw InvalidInputException("Product construction failed");
				}
				return product;
			};
		};
		snapshot.versions.push_back(std::move(entry));
	}
	return snapshot;
}
} // namespace

TEST_CASE("CBO executes the second output of a concrete multi-binding transform",
          "[cbo][cbo_shared_family][cbo_binary_publication][cbo_binding_execution]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	const string sql =
	    "SELECT a.i,b.j FROM (SELECT i FROM range(100) t(i)) a CROSS JOIN (SELECT j FROM range(2) t(j)) b";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto group = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root)).at(0);
	auto source = memo.GetRepresentativeExpressionId(group);
	REQUIRE(memo.GetOperatorSnapshot(source).GetOperator().type == LogicalCrossProduct::TYPE);
	auto inputs = memo.GetChildGroups(source);
	auto append = [&](idx_t slot, idx_t table) {
		auto input = memo.GetRepresentativeExpressionId(inputs[slot]);
		auto plan = memo.CopyRepresentativePlan(input);
		REQUIRE(plan->type == LogicalProjection::TYPE);
		plan->Cast<LogicalProjection>().table_index = TableIndex(table);
		auto snapshot = NativeOperatorSnapshot::CaptureOperator(std::move(plan)).snapshot;
		return memo.InsertEquivalentExpression(inputs[slot], std::move(snapshot), memo.GetChildGroups(input))
		    .expression;
	};
	append(0, 1001);
	append(1, 1002);
	append(1, 1003);
	NativeRuleRegistry registry;
	idx_t emitted = 0;
	for (auto rule : DefaultImplementationRules().Implementations()) {
		if (rule.name == "CrossToProduct") {
			auto child =
			    MemoPattern::CreateOperatorPattern(LogicalProjection::TYPE, {MemoPattern::CreateGroupPattern()});
			rule.pattern = MemoPattern::CreateOperatorPattern(LogicalCrossProduct::TYPE, {child, child});
			rule.generate = [family = rule.family, &emitted](const Memo &memo, const MemoBinding &binding,
			                                                 idx_t position) -> cbo::ImplementationResult {
				++emitted;
				ImplementationTemplate entry;
				entry.children = memo.GetChildGroups(binding.expression);
				entry.physical.op = make_shared_ptr<BoundProduct>(family, memo, binding, position == 1);
				return {std::move(entry), position < 2};
			};
		}
		registry.RegisterImplementation(std::move(rule));
	}
	registry.Freeze();
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics, registry);
	auto batch = CollectTemplatesForTest(provider, source, budget);
	REQUIRE(batch.complete);
	CHECK(emitted == 18);
	REQUIRE(batch.expressions.size() == 18);
	for (const auto &entry : batch.expressions) {
		REQUIRE(memo.InsertPhysicalExpression(entry.physical, entry.children));
	}
	CHECK(memo.GetGroupExpressions(group).size() == 13);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider, false);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	const auto &product = *result.best->children.at(0);
	const auto &winner = memo.GetPhysicalExpression(product.physical_expression);
	auto selected = winner.op->TryCast<BoundProduct>();
	REQUIRE(selected);
	REQUIRE(selected->discounted);
	CHECK(product.cost.total == Approx(product.cost.child_cost + 2.0 + 16.0 / 4096));
	auto wrong = product;
	wrong.physical_expression = *memo.NextImplementation(source);
	REQUIRE(wrong.physical_expression != product.physical_expression);
	REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, group, wrong, provider, budget, *planner.binder),
	                    Catch::Contains("different physical operator parameters"));
	auto tree = NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
	auto sealed = NativePlanSelection::Seal(*con.context, {std::move(tree)});
	owner.physical_plan = CBOPlanTranslator::Translate(*con.context, std::move(sealed));
	owner.properties.always_require_rebind = false;
	con.Commit();
	auto rows = prepared->Execute();
	REQUIRE_NO_FAIL(*rows);
	REQUIRE(rows->Collection().Count() == 200);
	vector<bool> seen(200);
	for (idx_t row = 0; row < 200; ++row) {
		auto lhs = rows->Collection().GetValue(0, row).GetValue<int64_t>();
		auto rhs = rows->Collection().GetValue(1, row).GetValue<int64_t>();
		REQUIRE((lhs >= 0 && lhs < 100 && rhs >= 0 && rhs < 2));
		REQUIRE_FALSE(seen[2 * lhs + rhs]);
		seen[2 * lhs + rhs] = true;
	}
}

TEST_CASE("CBO published candidates honor the stage during generation and reuse",
          "[cbo][cbo_transform_publication][cbo_binary_publication]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	NativeRuleRegistry registry;
	RegisterNativeImplementationRules(registry);
	auto snapshot = ProductSnapshot(make_shared_ptr<ProductCatalog>(), 1, true);
	snapshot.stages = set<idx_t> {5};
	registry.RegisterPublication(std::move(snapshot));
	registry.Freeze();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT a.i,b.j FROM range(100) a(i) CROSS JOIN range(2) b(j)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto group = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root)).at(0);
	auto expression = memo.GetRepresentativeExpressionId(group);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics, registry);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	CollectedTemplates disabled;
	REQUIRE(AppendTemplatesForTest(provider, expression, budget, disabled));
	REQUIRE(disabled.expressions.size() == 1);
	CollectedTemplates enabled;
	enabled.batch.stage = 5;
	REQUIRE(AppendTemplatesForTest(provider, expression, budget, enabled));
	REQUIRE(enabled.expressions.size() == 3);
	auto &entry = enabled.expressions.at(1);
	REQUIRE(entry.physical.op->TryCast<cbo::PublishedOperator>());
	auto inserted = memo.InsertPhysicalExpression(std::move(entry.physical), std::move(entry.children));
	REQUIRE(inserted);
	RequestCursor request;
	request.stage = 5;
	REQUIRE(provider.PrepareCandidate(inserted->expression, required, {}, budget, request).candidates.size() == 1);
	request.stage = 6;
	REQUIRE(provider.PrepareCandidate(inserted->expression, required, {}, budget, request).candidates.empty());
	con.Rollback();
}

TEST_CASE("CBO published transforms share one family and retain the first successful provenance",
          "[cbo][cbo_shared_family][cbo_binary_publication]") {
	const bool reject = GENERATE(false, true);
	CAPTURE(reject);
	DuckDB db(nullptr);
	Connection con(db);
	auto catalog = make_shared_ptr<ProductCatalog>();
	auto snapshot = ProductSnapshot(catalog, 1, true);
	auto visited = make_shared_ptr<vector<string>>();
	auto supported = snapshot.supports;
	snapshot.supports = [supported, visited, reject](const vector<reference<const LogicalOperator>> &ops) {
		visited->push_back("product");
		return !reject && supported(ops);
	};
	snapshot.implementations.push_back(
	    {"second", snapshot.pattern, [supported, visited](const vector<reference<const LogicalOperator>> &ops) {
		     visited->push_back("second");
		     return supported(ops);
	     }});
	cbo::PublicationSnapshot::Replace(*con.context, {snapshot});
	auto captured = cbo::PublicationSnapshot::Capture(*con.context);
	REQUIRE(captured);
	auto conflict = snapshot;
	conflict.name = "conflicting";
	conflict.implementations.clear();
	REQUIRE_THROWS_WITH(cbo::PublicationSnapshot::Replace(*con.context, {snapshot, conflict}),
	                    Catch::Contains("Conflicting physical family"));
	REQUIRE(cbo::PublicationSnapshot::Capture(*con.context) == captured);
	cbo::PublicationSnapshot::Replace(*con.context, {});
	con.BeginTransaction();
	NativeRuleRegistry registry;
	RegisterNativeImplementationRules(registry);
	captured->Register(registry);
	registry.Freeze();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT a.i,b.j FROM range(100) a(i) CROSS JOIN range(2) b(j)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto group = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root)).at(0);
	auto expression = memo.GetRepresentativeExpressionId(group);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics, registry);
	CollectedTemplates cursor;
	bool done = false;
	for (idx_t i = 0; i < 128 && !done; ++i) {
		SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		done = AppendTemplatesForTest(provider, expression, budget, cursor);
		CHECK(scope.IsSearchStopped() == !done);
	}
	REQUIRE(done);
	CHECK(*visited == vector<string> {"product", "second"});
	REQUIRE(cursor.expressions.size() == (reject ? 3 : 5));
	const auto first = cursor.expressions.at(1).physical.source_transform;
	REQUIRE(first);
	vector<GroupExpressionId> members;
	for (idx_t i = 1; i < cursor.expressions.size(); ++i) {
		auto &entry = cursor.expressions[i];
		REQUIRE(entry.physical.source_transform);
		CHECK((entry.physical.source_transform == first) == (i <= 2));
		auto inserted = memo.InsertPhysicalExpression(entry.physical, entry.children);
		REQUIRE(inserted);
		if (i <= 2) {
			members.push_back(inserted->expression);
		} else {
			CHECK(inserted->expression == members.at(i - 3));
		}
		CHECK(memo.GetPhysicalExpression(inserted->expression).source_transform == first);
	}
	REQUIRE(members[0] != members[1]);
	REQUIRE(memo.NextImplementation(expression) == members[0]);
	REQUIRE(memo.NextImplementation(expression, members[0]) == members[1]);
	CHECK_FALSE(memo.NextImplementation(expression, members[1]));
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	for (auto id : members) {
		CHECK(provider.PrepareCandidate(id, required, {}, budget).candidates.size() == 1);
	}
	CHECK(visited->size() == 2);
	con.Rollback();
}

TEST_CASE("CBO SQL exploration and implementation releases have independent lifetimes",
          "[cbo][cbo_transform_publication][cbo_binary_publication]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true"));
	auto catalog = make_shared_ptr<ProductCatalog>();
	const string sql = "SELECT a.i,b.j FROM range(100) a(i) CROSS JOIN range(2) b(j)";
	auto visits = make_shared_ptr<idx_t>(0);
	NativeRuleDefinition rule;
	rule.name = "product";
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalCrossProduct::TYPE,
	                                                  vector<MemoPattern>(2, MemoPattern::CreateGroupPattern()));
	rule.legal = [](const MemoBinding &, NativeRuleContext &) {
		return true;
	};
	rule.generate = [visits](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
		++*visits;
	};
	auto review = [](const cbo::ExplorationPublication &entry) {
		return entry.evidence == 99;
	};
	auto snapshot = ProductSnapshot(catalog, 1, true);
	snapshot.implementations.push_back({"second", snapshot.pattern, snapshot.supports});
	snapshot.supports = [](const vector<reference<const LogicalOperator>> &) {
		return false;
	};
	cbo::PublicationSnapshot::Replace(*con.context, {snapshot});
	cbo::ExplorationPublication::Replace(*con.context, {{"binary_test", 1, 99, rule}}, review);
	REQUIRE_NO_FAIL(con.Query(sql));
	REQUIRE(*visits > 0);
	REQUIRE(catalog->bound == 1);
	auto count = *visits;
	cbo::PublicationSnapshot::Replace(*con.context, {});
	REQUIRE_NO_FAIL(con.Query(sql));
	REQUIRE(*visits > count);
	REQUIRE(catalog->binds == 1);
	count = *visits;
	cbo::PublicationSnapshot::Replace(*con.context, {ProductSnapshot(catalog, 2, true)});
	cbo::ExplorationPublication::Replace(*con.context, {}, review);
	REQUIRE_NO_FAIL(con.Query(sql));
	REQUIRE(*visits == count);
	REQUIRE(catalog->bound == 2);
}

TEST_CASE("CBO SQL uses connection publications and preserves a prepared version after replacement",
          "[cbo][cbo_binary_publication][cbo_sql_publication]") {
	DuckDB db(nullptr);
	Connection con(db);
	Connection isolated(db);
	for (auto &connection : vector<reference<Connection>> {con, isolated}) {
		REQUIRE_NO_FAIL(connection.get().Query("SET threads=1; SET debug_enable_cbo=true"));
	}
	auto first = make_shared_ptr<ProductCatalog>();
	auto second = make_shared_ptr<ProductCatalog>();
	const string sql = "SELECT a.i,b.j FROM range(100) a(i) CROSS JOIN range(2) b(j)";
	cbo::PublicationSnapshot::Replace(*con.context, {ProductSnapshot(first, 1, true)});
	auto invalid = ProductSnapshot(second, 2, true);
	invalid.versions.back().abi++;
	REQUIRE_THROWS_WITH(cbo::PublicationSnapshot::Replace(*con.context, {invalid}), Catch::Contains("ABI"));
	REQUIRE_NO_FAIL(isolated.Query(sql));
	REQUIRE(first->binds == 0);
	{
		auto prepared = con.Prepare(sql);
		if (prepared->HasError()) {
			FAIL(prepared->GetError());
		}
		REQUIRE(first->bound == 1);
		REQUIRE(first->binds == 1);
		cbo::PublicationSnapshot::Replace(*con.context, {ProductSnapshot(second, 2, true)});
		auto result = con.Query(sql);
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->RowCount() == 200);
		REQUIRE(second->bound == 2);
		REQUIRE(second->binds == 1);
		cbo::PublicationSnapshot::Replace(*con.context, {});
		REQUIRE_FALSE(cbo::PublicationSnapshot::Capture(*con.context));
		REQUIRE_NO_FAIL(con.Query(sql));
		REQUIRE(second->binds == 1);
		REQUIRE_FALSE(first->lease.expired());
		auto previous = prepared->Execute();
		REQUIRE_NO_FAIL(*previous);
		REQUIRE(previous->Collection().Count() == 200);
		REQUIRE(first->binds == 1);
	}
	REQUIRE(first->lease.expired());
}

TEST_CASE("CBO published binary operators compete with native plans and retain the selected version",
          "[cbo][cbo_publication][cbo_binary_publication]") {
	enum class Scenario : uint8_t { NO_QUOTE, EXPENSIVE, FIRST, ORDERED, REVOKED, BIND_FAIL, BUILD_FAIL };
	auto scenario = GENERATE(Scenario::NO_QUOTE, Scenario::EXPENSIVE, Scenario::FIRST, Scenario::ORDERED,
	                         Scenario::REVOKED, Scenario::BIND_FAIL, Scenario::BUILD_FAIL);
	CAPTURE(scenario);
	auto catalog = make_shared_ptr<ProductCatalog>();
	const idx_t discounted = scenario == Scenario::FIRST                                         ? 1
	                         : scenario == Scenario::EXPENSIVE || scenario == Scenario::NO_QUOTE ? 0
	                                                                                             : 2;
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	const string sql = "SELECT a.i,b.j FROM range(100) a(i) CROSS JOIN range(2) b(j)";
	{
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		auto extract = [&]() {
			NativeRuleRegistry registry;
			RegisterNativeImplementationRules(registry);
			auto snapshot = ProductSnapshot(catalog, discounted, scenario != Scenario::NO_QUOTE);
			auto invalid = snapshot;
			invalid.pattern.push_back(LogicalCrossProduct::TYPE);
			REQUIRE_THROWS_WITH(registry.RegisterPublication(invalid), Catch::Contains("input contract"));
			registry.RegisterPublication(std::move(snapshot));
			registry.Freeze();
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			SearchBudget budget(*con.context, 100000);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics, registry);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEngine engine(memo, statistics, budget, provider, true);
			auto paused = engine.OptimizeStages(root, required, {{SearchStageId(0), nullopt, 1}});
			REQUIRE(paused.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
			catalog->generation++;
			auto result = engine.Optimize(root, required);
			REQUIRE(result.outcome == SearchOutcome::COMPLETED);
			REQUIRE(result.best);
			auto product = result.best->children.at(0);
			REQUIRE(product->children.size() == 2);
			CHECK(product->children[0]->statistics->estimated_rows == 100);
			CHECK(product->children[1]->statistics->estimated_rows == 2);
			const auto &expression = memo.GetPhysicalExpression(product->physical_expression);
			auto selected = expression.op->TryCast<cbo::PublishedOperator>();
			unordered_set<idx_t> versions;
			for (const auto &choice : engine.GetOptimizationContext(product->context).cost_contexts) {
				const auto &definition = memo.GetPhysicalExpression(choice->physical_expression).op;
				if (auto published = definition->TryCast<cbo::PublishedOperator>()) {
					versions.insert(published->version.version);
					CHECK(published->snapshot->generation == 2);
					CHECK(published->version.evidence == 20 + published->version.version);
				}
			}
			if (scenario == Scenario::NO_QUOTE) {
				CHECK(versions.empty());
			} else {
				CHECK(versions.size() == 2);
				CHECK(versions.count(1) == 1);
				CHECK(versions.count(2) == 1);
			}
			if (discounted) {
				REQUIRE(selected);
				CHECK(selected->version.version == discounted);
				CHECK(selected->snapshot->generation == 2);
				CHECK(product->cost.child_cost == product->children[0]->cost.total + product->children[1]->cost.total);
				CHECK(product->cost.total == Approx(product->cost.child_cost + 2.0 + 16.0 / 4096));
				CHECK(product->children[1]->key->required.order.keys.empty() == (discounted == 1));
				CHECK(product->children[0]->key->required.order.keys.empty());
				if (discounted == 2) {
					CHECK(product->children[1]->enforcer);
					CHECK(product->children[1]->properties.order.keys.at(0).direction == OrderType::DESCENDING);
				}
				auto wrong = memo.GetChildGroups(product->physical_expression);
				std::swap(wrong[0], wrong[1]);
				REQUIRE_THROWS_WITH(memo.InsertPhysicalExpression(expression, wrong),
				                    Catch::Contains("original input slots"));
			} else {
				REQUIRE_FALSE(selected);
			}
			return NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget,
			                                                *planner.binder);
		};
		auto tree = extract();
		CHECK(catalog->binds == 0);
		if (scenario == Scenario::REVOKED) {
			catalog->revoked = discounted;
		}
		catalog->fail_bind = scenario == Scenario::BIND_FAIL;
		catalog->fail_build = scenario == Scenario::BUILD_FAIL;
		auto seal = [&]() {
			return NativePlanSelection::Seal(*con.context, {std::move(tree)});
		};
		if (catalog->revoked || catalog->fail_bind) {
			REQUIRE_THROWS_WITH(seal(),
			                    Catch::Contains(catalog->revoked ? "version unavailable" : "Product binding failed"));
			CHECK(catalog->binds == 1);
			CHECK(catalog->lease.expired());
			con.Rollback();
			return;
		}
		auto sealed = seal();
		CHECK(catalog->binds == idx_t(discounted != 0));
		CHECK(catalog->bound == discounted);
		catalog->generation++;
		if (catalog->fail_build) {
			REQUIRE_THROWS_WITH(CBOPlanTranslator::Translate(*con.context, std::move(sealed)),
			                    Catch::Contains("Product construction failed"));
			CHECK(catalog->lease.expired());
			con.Rollback();
			return;
		}
		owner.physical_plan = CBOPlanTranslator::Translate(*con.context, std::move(sealed));
		CHECK(catalog->binds == idx_t(discounted != 0));
		owner.properties.always_require_rebind = false;
		con.Commit();
		for (idx_t run = 0; run < 2; run++) {
			auto rows = prepared->Execute();
			REQUIRE_NO_FAIL(*rows);
			CHECK(catalog->lease.expired() == (discounted == 0));
			REQUIRE(rows->Collection().Count() == 200);
			vector<bool> seen(200);
			for (idx_t row = 0; row < 200; row++) {
				const auto a = rows->Collection().GetValue(0, row).GetValue<int64_t>();
				const auto b = rows->Collection().GetValue(1, row).GetValue<int64_t>();
				REQUIRE((a >= 0 && a < 100 && b >= 0 && b < 2));
				REQUIRE_FALSE(seen[2 * a + b]);
				seen[2 * a + b] = true;
			}
		}
	}
	CHECK(catalog->lease.expired());
}
